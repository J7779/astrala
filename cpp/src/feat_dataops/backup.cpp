// Create / list / delete / rotate backups and validate / extract / stage archives: port of astrala/dataops.py
// (backups_dir, _walk_files, _data_entries, _snapshot_db, create_backup, list_backups, backup_path, delete_backup,
// rotate, _check_member_name, _fold, _never_restored, validate_zip, extract, stage, load_staged, clear_staging).
#include <format>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <string>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/export_envelope.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/backup.hpp"
#include "astrala/db/database.hpp"
#include "astrala/docs/zip.hpp"
#include "astrala/textlib/regex.hpp"
#include "dataops.hpp"
#include "osfile.hpp"

namespace astrala::feat_dataops {

namespace {

constexpr std::string_view kNeverDirs[] = {"backups", "runtime", "logs"};
constexpr std::string_view kNeverFiles[] = {"astrala.db", "astrala.db-wal", "astrala.db-shm", "astrala.db-journal", "orrery.db",
                                            "orrery.db-wal", "orrery.db-shm", "config.json", "models.ini", "server.log", "astrala.toml"};
constexpr std::uint32_t kFileAttr = (0100000u | 0600u) << 16;   // (stat.S_IFREG | 0o600) << 16, S_IFREG = 0100000
constexpr std::uint32_t kWritestrAttr = 0600u << 16;           // zipfile.writestr default
constexpr double kMinZipTime = 315532800;                      // 1980-01-01

bool in(std::span<const std::string_view> set, std::string_view x) { return std::ranges::find(set, x) != set.end(); }

const textlib::Regex* regex(int which) {
    static const auto make = [](std::string_view p) -> std::optional<textlib::Regex> {
        auto r = textlib::Regex::compile(p, textlib::RegexOptions{.flags = textlib::kIgnoreCase});
        if (!r) return std::nullopt;
        return std::move(*r);
    };
    static const std::optional<textlib::Regex> secret_file = make(R"((key|secret|token|passw|credential)|\.(pem|p12|pfx)$)");
    static const std::optional<textlib::Regex> sub_secret_file = make(
        R"((?:^|[._\-])(?:secrets?|token|credentials?|passwords?|passwd|api[_\-]?key|private[_\-]?key)"
        R"(|id_rsa|id_ed25519)(?:[._\-]|$)|\.(?:key|pem|p12|pfx|jks|keystore)$)");
    const auto& r = which == 0 ? secret_file : sub_secret_file;
    return r ? &*r : nullptr;
}

// SECRET_FILE_RE / SUB_SECRET_FILE_RE .search(name); an unusable pattern counts as a match (left out: fail closed).
bool secret_file(std::string_view name, bool sub) {
    const textlib::Regex* r = regex(sub ? 1 : 0);
    if (r == nullptr) return true;
    auto m = r->contains(name);
    return !m || *m;
}

bool name_ok(std::string_view name) {   // NAME_RE
    if (name.empty() || name.size() > 151) return false;
    auto alnum = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (!alnum(name[0])) return false;
    return std::ranges::all_of(name.substr(1), [&](char c) { return alnum(c) || c == '.' || c == '_' || c == '-'; });
}

// A symlink (on Windows any reparse point: symlink, junction, mount point).
bool is_link(const stdfs::path& p) {
    const auto s = osf::lstat(p);
    return s && s->kind == osf::Kind::link;
}
bool is_regular_nofollow(const stdfs::path& p) {
    const auto s = osf::lstat(p);
    return s && s->kind == osf::Kind::file;
}

std::vector<std::string> sorted_names(const stdfs::path& dir) {
    std::vector<std::string> out;
    std::error_code ec;
    for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) out.push_back(it->path().filename().string());
    std::ranges::sort(out);
    return out;
}

// _walk_files: regular files under root, sorted as os.walk(followlinks=False) yields them.
void walk_files(const stdfs::path& dir, std::vector<stdfs::path>& out) {
    std::vector<std::string> dirs, files;
    for (const std::string& n : sorted_names(dir)) {
        const stdfs::path p = dir / n;
        std::error_code ec;
        if (stdfs::is_directory(p, ec)) {
            if (!is_link(p)) dirs.push_back(n);
        } else {
            files.push_back(n);
        }
    }
    for (const std::string& f : files) {
        if (is_regular_nofollow(dir / f)) out.push_back(dir / f);
    }
    for (const std::string& d : dirs) walk_files(dir / d, out);
}

std::vector<std::pair<stdfs::path, std::string>> data_entries(const stdfs::path& data, const Options& o) {
    std::set<std::string> skip;
    if (!o.knowledge) skip.insert("kb");
    if (!o.uploads) skip.insert("uploads");
    if (!o.images) skip.insert("media");
    if (!o.lora) skip.insert("lora");
    std::vector<std::pair<stdfs::path, std::string>> out;
    std::error_code ec;
    if (!stdfs::is_directory(data, ec)) return out;
    for (const std::string& name : sorted_names(data)) {
        const stdfs::path entry = data / name;
        if (name.starts_with('.') || is_link(entry)) continue;
        if (stdfs::is_directory(entry, ec)) {
            if (in(kNeverDirs, name) || skip.contains(name)) continue;
            std::vector<stdfs::path> files;
            walk_files(entry, files);
            for (const auto& f : files) {
                if (secret_file(f.filename().string(), true) && !o.include_secrets) continue;
                out.emplace_back(f, "files/" + f.lexically_relative(data).generic_string());
            }
        } else if (stdfs::is_regular_file(entry, ec)) {
            if (in(kNeverFiles, name) || name.ends_with(".tmp") || name.ends_with(".part") || name.ends_with(".log") || name.ends_with(".toml")) continue;
            if (secret_file(name, false) && !o.include_secrets) continue;
            out.emplace_back(entry, "files/" + name);
        }
    }
    return out;
}

void set_private(const stdfs::path& p) noexcept { osf::set_mode(p, 0600); }

Error io_error(const Error& e) { return Error{e.code.empty() ? "io" : e.code, e.message, e.status != 0 ? e.status : 500}; }

// _snapshot_db
Result<std::int64_t> snapshot_db(const stdfs::path& src, const stdfs::path& dst, bool include_secrets) {
    std::error_code ec;
    if (stdfs::exists(src, ec)) {
        auto live = db::Database::open(src, db::OpenOptions{.read_only = true, .create = false, .app_pragmas = false, .busy_timeout_ms = 30000});
        if (!live) return std::unexpected(live.error());
        if (auto s = db::backup_to(*live, dst); !s) return std::unexpected(s.error());
    }
    auto out = db::Database::open(dst, db::OpenOptions{.read_only = false, .create = true, .app_pragmas = false});
    if (!out) return std::unexpected(out.error());
    if (auto r = out->query("PRAGMA journal_mode=DELETE"); !r) return std::unexpected(r.error());
    if (auto r = out->query("PRAGMA secure_delete=ON"); !r) return std::unexpected(r.error());
    std::int64_t removed = 0;
    {
        auto tx = out->transaction();
        if (!tx) return std::unexpected(tx.error());
        auto n = strip_db_secrets(*out, include_secrets);
        if (!n) return std::unexpected(n.error());
        removed = *n;
        if (auto s = tx->commit(); !s) return std::unexpected(s.error());
    }
    if (auto r = out->execute("VACUUM"); !r) return std::unexpected(r.error());
    out->close();
    set_private(dst);
    return removed;
}

docs::DosTime dos_time(double t) {
    const auto tt = static_cast<std::time_t>(std::max(t, kMinZipTime));
    const std::tm tm = osf::local_tm(tt);
    return docs::DosTime{tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec};
}

double mtime_of(const stdfs::path& p) {
    const auto s = osf::stat(p);
    return s ? s->mtime : 0;
}

std::uint64_t size_of(const stdfs::path& p) {
    std::error_code ec;
    const auto n = stdfs::file_size(p, ec);
    return ec ? 0 : n;
}

std::optional<Json> read_json_file(const stdfs::path& p, std::size_t max) {
    auto text = fs::read_file(p, max);
    if (!text) return std::nullopt;
    auto j = Json::parse(*text, Json::ParseOptions{.max_depth = 512, .max_bytes = max});
    if (!j) return std::nullopt;
    return std::move(*j);
}

std::string hex(const crypto::Sha256Digest& d) { return crypto::codec::hex_encode(d); }

const std::set<std::string>& never_folded() {
    static const std::set<std::string> s = [] {
        std::set<std::string> out;
        for (auto n : kNeverDirs) out.insert(py::fold(n));
        for (auto n : kNeverFiles) out.insert(py::fold(n));
        return out;
    }();
    return s;
}

bool never_restored(std::string_view top, bool single) {
    const std::string f = py::fold(top);
    return f.empty() || never_folded().contains(f) || top.starts_with('.') || f.starts_with('.') || (single && f.ends_with(".toml"));
}

std::size_t code_points(std::string_view s) {
    std::size_t n = 0;
    for (const char c : s) {
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
    }
    return n;
}

std::vector<std::string> split(std::string_view s, char sep) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (true) {
        const std::size_t p = s.find(sep, start);
        out.emplace_back(s.substr(start, p == std::string_view::npos ? std::string_view::npos : p - start));
        if (p == std::string_view::npos) break;
        start = p + 1;
    }
    return out;
}

std::string_view rstrip_slash(std::string_view s) {
    while (s.ends_with('/')) s.remove_suffix(1);
    return s;
}

std::string folded_path(std::string_view name) {
    std::string out;
    bool first = true;
    for (const auto& part : split(rstrip_slash(name), '/')) {
        if (!first) out += "/";
        first = false;
        out += py::fold(part);
    }
    return out;
}

std::string py_list(const std::vector<std::string>& v) {
    std::string out = "[";
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i != 0) out += ", ";
        out += py::repr(v[i]);
    }
    return out + "]";
}

docs::ZipLimits zip_limits(const Limits& l) {
    return docs::ZipLimits{.max_entries = static_cast<std::size_t>(std::min<std::uint64_t>(l.max_members, SIZE_MAX)),
                           .max_entry_bytes = l.max_member_bytes,
                           .max_total_bytes = l.max_total_bytes,
                           .max_ratio = static_cast<std::uint64_t>(l.max_ratio),
                           .ratio_floor = l.ratio_floor,
                           .max_name_bytes = 4 * kMaxNameChars};
}

// Writes all bytes to fd (retrying short writes and EINTR).
Status write_bytes(const fs::Fd& fd, std::span<const std::byte> data) {
    while (!data.empty()) {
        const long w = osf::write(fd.get(), data.data(), data.size());
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return std::unexpected(Error{"io", std::format("write failed: {}", std::strerror(errno)), 500});
        data = data.subspan(static_cast<std::size_t>(w));
    }
    return {};
}

bool app_major(std::string_view av, std::int64_t& out) {
    const std::size_t dot = av.find('.');
    auto n = py::to_int(Json(std::string(av.substr(0, dot))));
    if (!n) return false;
    out = *n;
    return true;
}

}   // namespace

bool is_symlink_path(const stdfs::path& p) { return is_link(p); }
void walk_regular_files(const stdfs::path& dir, std::vector<stdfs::path>& out) { walk_files(dir, out); }
bool never_restored_name(std::string_view top, bool single) { return never_restored(top, single); }
bool sub_secret_file_name(std::string_view name) { return secret_file(name, true); }

Result<stdfs::path> backups_dir(const stdfs::path& data) {
    const stdfs::path d = data / "backups";
    if (auto s = fs::create_directories(d, 0700); !s) return std::unexpected(io_error(s.error()));
    osf::set_mode(d, 0700);
    return d;
}

bool is_encrypted_file(const stdfs::path& path) noexcept {
    fs::Fd fd = osf::open_read(path, false);
    if (!fd.valid()) return false;
    std::array<char, 13> head{};
    std::size_t got = 0;
    while (got < head.size()) {
        const long r = osf::read(fd.get(), head.data() + got, head.size() - got);
        if (r <= 0) break;
        got += static_cast<std::size_t>(r);
    }
    return std::string_view(head.data(), got) == kEncMagic;
}

Result<Json> create_backup(const Options& opts, const Env& env, Progress* progress, std::optional<std::string> name) {
    if (opts.include_secrets && opts.password.empty() && !opts.confirm_plaintext_secrets) {
        return std::unexpected(backup_error("Secrets in an unencrypted backup need an explicit second confirmation."));
    }
    auto bdir = backups_dir(env.data);
    if (!bdir) return std::unexpected(bdir.error());
    std::string base;
    if (name) {
        base = *name;
    } else {
        auto tok = crypto::token_hex(2);
        if (!tok) return std::unexpected(tok.error());
        base = std::format("astrala-{}-{}-{}", opts.kind, py::strftime_local("%Y%m%d-%H%M%S", py::now()), *tok);
    }
    if (!name_ok(base)) return std::unexpected(backup_error("Invalid backup name."));
    const stdfs::path final_path = *bdir / (base + (opts.password.empty() ? ".zip" : ".zip.enc"));
    fs::TempDir work(*bdir, ".work-");
    if (!work.ok()) return std::unexpected(Error{"io", "could not create a work folder", 500});
    Progress local;
    Progress& pg = progress != nullptr ? *progress : local;

    const auto entries = data_entries(env.data, opts);
    const stdfs::path live_db = env.data / "astrala.db";
    std::uint64_t total = size_of(live_db);
    for (const auto& [p, a] : entries) total += size_of(p);
    pg.total = total;
    pg.step(0, "Copying the database");
    const stdfs::path snap = work.path() / "astrala.db";
    auto removed = snapshot_db(live_db, snap, opts.include_secrets);
    if (!removed) return std::unexpected(removed.error());
    std::int64_t removed_n = *removed;
    Json cfg = read_json_file(env.data / "config.json", kMaxConfigBytes).value_or(Json::object());
    if (!opts.include_secrets) {
        auto [clean, n] = scrub(cfg);
        cfg = std::move(clean);
        removed_n += n;
    }
    const stdfs::path cfg_file = work.path() / "config.json";
    if (auto s = fs::write_file_atomic(cfg_file, py::dumps_utf8(cfg, 1)); !s) return std::unexpected(io_error(s.error()));
    std::vector<std::pair<stdfs::path, std::string>> members = {{snap, "db/astrala.db"}, {cfg_file, "config/config.json"}};
    if (is_regular_nofollow(env.data / "models.ini") || (!is_link(env.data / "models.ini") && stdfs::is_regular_file(env.data / "models.ini"))) {
        members.emplace_back(env.data / "models.ini", "config/models.ini");
    }
    members.insert(members.end(), entries.begin(), entries.end());

    const stdfs::path zpath = work.path() / "archive.zip";
    Json listing = Json::array();
    pg.step(0, "Writing the archive");
    auto zw = docs::ZipWriter::to_file(zpath);
    if (!zw) return std::unexpected(io_error(zw.error()));
    std::uint64_t content_bytes = 0;
    std::string buf(kChunk, '\0');
    for (const auto& [src, arc] : members) {
        fs::Fd fd = osf::open_read(src, false);
        if (!fd.valid()) {
            if (errno == ENOENT) continue;   // removed while we were writing: leave it out
            return std::unexpected(Error{"io", std::format("cannot read {}: {}", src.string(), std::strerror(errno)), 500});
        }
        crypto::Sha256 h;
        std::uint64_t size = 0;
        if (auto s = zw->begin(arc, docs::ZipEntryOptions{.method = docs::ZipMethod::deflated, .level = 6, .mtime = dos_time(mtime_of(src)),
                                                         .external_attr = kFileAttr, .force_zip64 = true}); !s) {
            return std::unexpected(io_error(s.error()));
        }
        while (true) {
            const long r = osf::read(fd.get(), buf.data(), buf.size());
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) return std::unexpected(Error{"io", std::format("read error on {}", src.string()), 500});
            if (r == 0) break;
            const std::string_view chunk(buf.data(), static_cast<std::size_t>(r));
            h.update(chunk);
            size += chunk.size();
            if (auto s = zw->write(docs::as_bytes(chunk)); !s) return std::unexpected(io_error(s.error()));
            pg.step(chunk.size());
        }
        if (auto s = zw->end(); !s) return std::unexpected(io_error(s.error()));
        content_bytes += size;
        listing.push_back(Json::object({{"path", arc}, {"size", static_cast<std::int64_t>(size)}, {"sha256", hex(h.finish())}}));
    }
    const double created = py::now();
    const std::string note = py::head(opts.note, kMaxNoteChars);
    Json manifest = Json::object({
        {"format", kFormat}, {"format_version", kFormatVersion}, {"app_version", env.app_version},
        {"schema_version", env.schema_version}, {"created_at", created},
        {"created_at_iso", py::strftime_local("%Y-%m-%dT%H:%M:%S%z", created)}, {"kind", opts.kind}, {"note", note},
        {"options", opts.parts()}, {"secrets", opts.include_secrets}, {"secrets_removed", removed_n},
        {"encrypted", !opts.password.empty()}, {"files", listing},
    });
    if (auto s = zw->add("manifest.json", py::dumps_utf8(manifest, 1),
                         docs::ZipEntryOptions{.method = docs::ZipMethod::deflated, .level = 6, .mtime = dos_time(created),
                                               .external_attr = kWritestrAttr});
        !s) return std::unexpected(io_error(s.error()));
    if (auto s = zw->finish(); !s) return std::unexpected(io_error(s.error()));
    std::error_code ec;
    if (!opts.password.empty()) {
        pg.total = size_of(zpath);
        pg.done = 0;
        pg.step(0, "Encrypting");
        const stdfs::path enc = work.path() / "archive.enc";
        if (auto s = crypto::encrypt_export_file(zpath, enc, opts.password); !s) return std::unexpected(backup_error(s.error().message));
        pg.step(pg.total);
        stdfs::rename(enc, final_path, ec);
    } else {
        stdfs::rename(zpath, final_path, ec);
    }
    if (ec) return std::unexpected(Error{"io", "could not move the archive into place: " + ec.message(), 500});
    set_private(final_path);
    Json meta = Json::object({
        {"name", final_path.filename().string()}, {"kind", opts.kind}, {"created_at", created}, {"app_version", env.app_version},
        {"schema_version", env.schema_version}, {"encrypted", !opts.password.empty()}, {"secrets", opts.include_secrets},
        {"options", opts.parts()}, {"files", static_cast<std::int64_t>(listing.size())},
        {"content_bytes", static_cast<std::int64_t>(content_bytes)}, {"note", note},
    });
    const stdfs::path side = *bdir / (final_path.filename().string() + ".json");
    if (auto s = fs::write_file_atomic(side, py::dumps(meta)); !s) return std::unexpected(io_error(s.error()));
    pg.step(0, "Done");
    meta.set("size", static_cast<std::int64_t>(size_of(final_path)));
    return meta;
}

Result<Json> list_backups(const stdfs::path& data) {
    auto bdir = backups_dir(data);
    if (!bdir) return std::unexpected(bdir.error());
    std::vector<Json> out;
    for (const std::string& name : sorted_names(*bdir)) {
        const stdfs::path p = *bdir / name;
        if (name.starts_with('.') || is_link(p) || !is_regular_nofollow(p) || name.ends_with(".json")) continue;
        const auto st = osf::stat(p);
        if (!st) continue;
        Json meta = Json::object();
        const stdfs::path side = *bdir / (name + ".json");
        std::error_code ec;
        if (stdfs::is_regular_file(side, ec)) {
            if (auto m = read_json_file(side, kMaxConfigBytes); m && m->is_object()) meta = std::move(*m);
        }
        const bool restorable = name.ends_with(".zip") || name.ends_with(".zip.enc");
        std::string kind = meta["kind"].truthy() ? py::str(meta["kind"])
                         : name.starts_with("uploaded-") ? "uploaded" : name.ends_with(".tgz") ? "migration" : "other";
        const double mtime = st->mtime;
        Json created = meta["created_at"].truthy() ? meta["created_at"] : Json(mtime);
        meta.set("name", name);
        meta.set("size", static_cast<std::int64_t>(st->size));
        meta.set("created_at", std::move(created));
        meta.set("kind", kind);
        meta.set("restorable", restorable);
        meta.set("encrypted", name.ends_with(".enc"));
        out.push_back(std::move(meta));
    }
    std::ranges::stable_sort(out, [](const Json& a, const Json& b) { return a["created_at"].double_or(0) > b["created_at"].double_or(0); });
    return Json(Json::Array(std::move(out)));
}

Result<stdfs::path> backup_path(std::string_view name, const stdfs::path& data) {
    if (!name_ok(name) || name.ends_with(".json")) return std::unexpected(Error{"backup", "Unknown backup.", 404});
    auto bdir = backups_dir(data);
    if (!bdir) return std::unexpected(bdir.error());
    const stdfs::path p = *bdir / std::string(name);
    std::error_code ec;
    if (is_link(p) || !is_regular_nofollow(p) || stdfs::canonical(p, ec).parent_path() != stdfs::canonical(*bdir, ec)) {
        return std::unexpected(Error{"backup", "Unknown backup.", 404});
    }
    return p;
}

Status delete_backup(std::string_view name, const stdfs::path& data) {
    auto p = backup_path(name, data);
    if (!p) return std::unexpected(p.error());
    std::error_code ec;
    stdfs::remove(*p, ec);
    if (ec) return std::unexpected(Error{"io", ec.message(), 500});
    const stdfs::path side = p->parent_path() / (p->filename().string() + ".json");
    if (is_regular_nofollow(side)) stdfs::remove(side, ec);
    return {};
}

Result<std::vector<std::string>> rotate(std::string_view kind, std::int64_t keep, const stdfs::path& data) {
    auto all = list_backups(data);
    if (!all) return std::unexpected(all.error());
    std::vector<std::string> gone;
    std::int64_t seen = 0;
    for (const Json& b : all->items()) {
        if (b["kind"].str() != kind) continue;
        if (seen++ < std::max<std::int64_t>(0, keep)) continue;
        if (auto s = delete_backup(b["name"].str(), data); !s) return std::unexpected(s.error());
        gone.push_back(b["name"].str());
    }
    return gone;
}

// ---------------------------------------------------------------- validate / extract / stage

Status check_member_name(std::string_view name) {
    const std::string h = py::head(name, 80);
    if (name.empty() || name.contains('\0') || name.contains('\\') || code_points(name) > kMaxNameChars) {
        return std::unexpected(backup_error(std::format("Refused: invalid member name {}.", py::repr(h))));
    }
    const bool drive = name.size() >= 2 && ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z')) && name[1] == ':';
    if (name.starts_with('/') || drive) return std::unexpected(backup_error(std::format("Refused: absolute path in the archive ({}).", h)));
    const auto parts = split(rstrip_slash(name), '/');
    if (std::ranges::any_of(parts, [](const std::string& p) { return p == ".." || p == "." || p.empty(); })) {
        return std::unexpected(backup_error(std::format("Refused: path traversal in the archive ({}).", h)));
    }
#if ASTRALA_WINDOWS
    // Windows would open a device ("nul", "com1.txt"), an alternate data stream ("a:b"), or drop a trailing dot or
    // space and so write a different file than the member names.
    if (!std::ranges::all_of(parts, [](const std::string& p) { return fs::is_windows_file_name(p); })) {
        return std::unexpected(backup_error(std::format("Refused: invalid member name {}.", py::repr(h))));
    }
#endif
    const bool files = name.starts_with("files/");
    if (!(name == "manifest.json" || name == "db/astrala.db" || name == "config/config.json" || name == "config/models.ini" ||
          (files && parts.size() >= 2))) {
        return std::unexpected(backup_error(std::format("Refused: unexpected member {}.", h)));
    }
    if (files && never_restored(parts[1], parts.size() == 2)) {
        return std::unexpected(backup_error(std::format("Refused: {} is never restored from files/.", py::head(parts[1], 80))));
    }
    return {};
}

Result<Json> validate_zip(const stdfs::path& path, const Env& env, const Limits& limits) {
    auto infos = zip_infolist(path, limits.max_members);
    if (!infos) return std::unexpected(backup_error(std::format("Not a valid backup archive ({}).", infos.error().message)));
    if (infos->size() > limits.max_members) return std::unexpected(backup_error("Refused: the archive has too many members."));
    std::map<std::string, const ZipInfo*> seen;
    std::map<std::string, bool> folded;   // name as the volume compares it -> is a folder
    std::uint64_t total = 0;
    for (const ZipInfo& i : *infos) {
        if (auto s = check_member_name(i.filename); !s) return std::unexpected(s.error());
        const std::string fname = folded_path(i.filename);
        const std::string h = py::head(i.filename, 80);
        if (seen.contains(i.filename) || folded.contains(fname)) {
            return std::unexpected(backup_error(std::format("Refused: duplicate member {} (names that differ only in case or "
                                                            "Unicode form are one file on this volume).", h)));
        }
        folded[fname] = i.is_dir();
        const std::uint32_t mode = (i.external_attr >> 16) & 0xFFFF;
        const std::uint32_t type = mode & 0170000U;   // S_IFMT: link 0120000, char 0020000, block 0060000, fifo 0010000, socket 0140000
        if (mode != 0 && (type == 0120000U || type == 0020000U || type == 0060000U || type == 0010000U || type == 0140000U)) {
            return std::unexpected(backup_error(std::format("Refused: {} is a link or device file.", h)));
        }
        if ((i.flag_bits & 0x1) != 0) return std::unexpected(backup_error("Refused: encrypted ZIP members are not supported."));
        if (i.compress_type != 0 && i.compress_type != 8) return std::unexpected(backup_error("Refused: unsupported compression."));
        if (i.is_dir()) {
            seen[i.filename] = &i;
            continue;
        }
        if (i.file_size > limits.max_member_bytes) return std::unexpected(backup_error(std::format("Refused: {} is larger than allowed.", h)));
        if (i.file_size > limits.ratio_floor &&
            static_cast<double>(i.file_size) / static_cast<double>(std::max<std::uint64_t>(i.compress_size, 1)) > limits.max_ratio) {
            return std::unexpected(backup_error(std::format("Refused: {} is compressed suspiciously well (zip bomb?).", h)));
        }
        if (__builtin_add_overflow(total, i.file_size, &total) || total > limits.max_total_bytes) {
            return std::unexpected(backup_error("Refused: the archive expands to more than allowed."));
        }
        seen[i.filename] = &i;
    }
    for (const auto& [fname, is_dir] : folded) {
        std::string_view parent = fname;
        while (true) {
            const std::size_t slash = parent.rfind('/');
            if (slash == std::string_view::npos) break;
            parent = parent.substr(0, slash);
            if (parent.empty()) break;
            if (auto it = folded.find(std::string(parent)); it != folded.end() && !it->second) {
                return std::unexpected(backup_error(std::format("Refused: {} is both a file and a folder in the archive.", py::head(parent, 80))));
            }
        }
    }
    auto mi = seen.find("manifest.json");
    if (mi == seen.end()) return std::unexpected(backup_error("Not an Astrala backup: manifest.json is missing."));
    if (mi->second->file_size > limits.max_manifest_bytes) return std::unexpected(backup_error("Refused: the manifest is too large."));
    auto reader = docs::ZipReader::open_file(path, zip_limits(limits));
    if (!reader) return std::unexpected(backup_error(std::format("Not a valid backup archive ({}).", reader.error().message)));
    const docs::ZipEntry* me = reader->find("manifest.json");
    if (me == nullptr) return std::unexpected(backup_error("Not an Astrala backup: manifest.json is missing."));
    auto text = reader->read(*me);
    if (!text) return std::unexpected(backup_error(std::format("The manifest is not valid JSON ({}).", text.error().message)));
    auto parsed = Json::parse(*text, Json::ParseOptions{.max_depth = 512, .max_bytes = static_cast<std::size_t>(limits.max_manifest_bytes)});
    if (!parsed) return std::unexpected(backup_error(std::format("The manifest is not valid JSON ({}).", parsed.error().message)));
    Json manifest = std::move(*parsed);
    if (!manifest.is_object() || !(manifest["format"].is_string() && manifest["format"].str() == kFormat)) {
        return std::unexpected(backup_error("Not an Astrala backup (unknown format)."));
    }
    const Json& fv = manifest["format_version"];
    if (!py::is_int(fv) || py::to_int(fv).value_or(0) > kFormatVersion) {
        return std::unexpected(backup_error("This backup was written by a newer Astrala: update Astrala first."));
    }
    const Json& sv = manifest["schema_version"];
    if (!py::is_int(sv) || py::to_int(sv).value_or(-1) < 0) return std::unexpected(backup_error("The manifest has no valid schema version."));
    if (*py::to_int(sv) > env.schema_version) {
        return std::unexpected(backup_error(std::format("This backup's database (schema {}) is newer than this Astrala understands "
                                                        "(schema {}): update Astrala first.", *py::to_int(sv), env.schema_version)));
    }
    const std::string av = manifest["app_version"].truthy() ? py::str(manifest["app_version"]) : "0";
    std::int64_t theirs = 0, ours = 0;
    if (!app_major(av, theirs) || !app_major(env.app_version, ours)) return std::unexpected(backup_error("The manifest has no valid app version."));
    if (theirs > ours) return std::unexpected(backup_error(std::format("This backup is from Astrala {}, newer than {}.", av, env.app_version)));
    const Json& files = manifest["files"];
    if (!files.is_array()) return std::unexpected(backup_error("The manifest has no file list."));
    std::map<std::string, const Json*> listed;
    for (const Json& f : files.items()) {
        const Json& sha = f["sha256"];
        bool ok = f.is_object() && f["path"].is_string() && py::is_int(f["size"]) && sha.is_string() && sha.str().size() == 64 &&
                  std::ranges::all_of(sha.str(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        if (!ok) return std::unexpected(backup_error("The manifest's file list is malformed."));
        if (auto s = check_member_name(f["path"].str()); !s) return std::unexpected(s.error());
        listed[f["path"].str()] = &f;
    }
    std::set<std::string> present;
    for (const auto& [n, i] : seen) {
        if (!i->is_dir() && n != "manifest.json") present.insert(n);
    }
    std::vector<std::string> extra, missing;
    for (const auto& n : present) {
        if (!listed.contains(n)) extra.push_back(n);
    }
    for (const auto& [n, f] : listed) {
        if (!present.contains(n)) missing.push_back(n);
    }
    if (!extra.empty() || !missing.empty()) {
        if (extra.size() > 3) extra.resize(3);
        if (missing.size() > 3) missing.resize(3);
        return std::unexpected(backup_error(std::format("The archive does not match its manifest (unlisted: {}, missing: {}).", py_list(extra), py_list(missing))));
    }
    for (const auto& [n, f] : listed) {
        const auto want = py::to_int((*f)["size"]).value_or(-1);
        if (want < 0 || seen[n]->file_size != static_cast<std::uint64_t>(want)) {
            return std::unexpected(backup_error(std::format("Size mismatch for {}.", py::head(n, 80))));
        }
    }
    if (!listed.contains("db/astrala.db")) return std::unexpected(backup_error("The backup has no database."));
    return manifest;
}

Status extract(const stdfs::path& path, const stdfs::path& dest_in, const Json& manifest, const Limits& limits) {
    std::error_code ec;
    const stdfs::path dest = stdfs::weakly_canonical(dest_in, ec);
    if (auto s = fs::create_directories(dest, 0700); !s) return std::unexpected(io_error(s.error()));
    std::vector<std::string> order;
    std::map<std::string, const Json*> want;
    for (const Json& f : manifest["files"].items()) {
        if (!want.contains(f["path"].str())) order.push_back(f["path"].str());
        want[f["path"].str()] = &f;
    }
    auto reader = docs::ZipReader::open_file(path, zip_limits(limits));
    if (!reader) return std::unexpected(backup_error(std::format("Not a valid backup archive ({}).", reader.error().message)));
    for (const std::string& n : order) {
        const Json& f = *want[n];
        const std::string h = py::head(n, 80);
        const stdfs::path target = (dest / n).lexically_normal();
        auto rel = target.lexically_relative(dest);
        if (rel.empty() || rel.generic_string().starts_with("..") || target == dest) {
            return std::unexpected(backup_error(std::format("Refused: {} leaves the restore folder.", h)));
        }
        if (auto s = fs::create_directories(target.parent_path(), 0700); !s) return std::unexpected(io_error(s.error()));
        if (!fs::is_within(dest, target.parent_path())) return std::unexpected(backup_error(std::format("Refused: {} leaves the restore folder.", h)));
        fs::Fd out = osf::create_private(target);
        if (!out.valid()) return std::unexpected(Error{"io", std::format("cannot create {}: {}", target.string(), std::strerror(errno)), 500});
        const docs::ZipEntry* e = reader->find(n);
        const std::uint64_t declared = static_cast<std::uint64_t>(py::to_int(f["size"]).value_or(0));
        if (e == nullptr) return std::unexpected(backup_error(std::format("Checksum mismatch for {}: the backup is damaged or was changed.", h)));
        crypto::Sha256 sha;
        std::uint64_t size = 0;
        std::optional<Error> ours;
        auto st = reader->stream(*e, [&](std::span<const std::byte> chunk) -> Status {
            size += chunk.size();
            if (size > declared || size > limits.max_member_bytes) {
                ours = backup_error(std::format("Refused: {} is larger than its manifest says.", h));
                return std::unexpected(*ours);
            }
            sha.update(chunk);
            return write_bytes(out, chunk);
        });
        if (!st) {
            if (ours) return std::unexpected(*ours);
            return std::unexpected(backup_error(std::format("Checksum mismatch for {}: the backup is damaged or was changed.", h)));
        }
        if (size != declared || hex(sha.finish()) != f["sha256"].str()) {
            return std::unexpected(backup_error(std::format("Checksum mismatch for {}: the backup is damaged or was changed.", h)));
        }
    }
    return {};
}

Result<Staged> stage(const stdfs::path& path, std::string_view password, const Env& env, const Limits& limits) {
    (void)clear_staging(env.data);
    auto token = crypto::token_hex(12);
    if (!token) return std::unexpected(token.error());
    const stdfs::path sdir = env.data / (".restore-" + *token);
    if (!osf::make_private_dir(sdir)) return std::unexpected(Error{"io", std::format("cannot create {}", sdir.string()), 500});
    auto cleanup = [&] { (void)fs::remove_tree(sdir); };
    stdfs::path archive = path;
    if (is_encrypted_file(path)) {
        archive = sdir / "archive.zip";
        if (auto s = crypto::decrypt_export_file(path, archive, password, limits.max_total_bytes); !s) {
            cleanup();
            return std::unexpected(backup_error(s.error().message));
        }
    }
    auto manifest = validate_zip(archive, env, limits);
    if (!manifest) {
        cleanup();
        return std::unexpected(manifest.error());
    }
    if (auto s = extract(archive, sdir / "content", *manifest, limits); !s) {
        cleanup();
        return std::unexpected(s.error());
    }
    std::error_code ec;
    if (archive != path) stdfs::remove(archive, ec);
    Json saved = *manifest;
    saved.set("_source", path.filename().string());
    if (auto s = fs::write_file_atomic(sdir / "manifest.json", py::dumps(saved)); !s) {
        cleanup();
        return std::unexpected(io_error(s.error()));
    }
    return Staged{*token, sdir, std::move(*manifest), path.filename().string()};
}

Result<Staged> load_staged(std::string_view token, const stdfs::path& data) {
    const bool ok = token.size() == 24 && std::ranges::all_of(token, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    const auto expired = [] { return backup_error("Unknown or expired restore preview: inspect the backup again."); };
    if (!ok) return std::unexpected(expired());
    const stdfs::path sdir = data / (".restore-" + std::string(token));
    if (is_link(sdir)) return std::unexpected(expired());
    auto m = read_json_file(sdir / "manifest.json", 256ULL * 1024 * 1024);
    if (!m || !m->is_object()) return std::unexpected(expired());
    std::string source(m->find("_source") != nullptr ? py::str((*m)["_source"]) : "");
    return Staged{std::string(token), sdir, std::move(*m), std::move(source)};
}

std::int64_t clear_staging(const stdfs::path& data, double older_than) noexcept {
    try {
        std::int64_t n = 0;
        const double t = py::now();
        for (const std::string& name : sorted_names(data)) {
            if (!name.starts_with(".restore-")) continue;
            const stdfs::path d = data / name;
            std::error_code ec;
            if (stdfs::is_directory(d, ec) && !is_link(d) && t - mtime_of(d) >= older_than) {
                (void)fs::remove_tree(d);
                ++n;
            }
        }
        if (auto bdir = backups_dir(data)) {
            for (const std::string& name : sorted_names(*bdir)) {
                if (!name.starts_with(".work-")) continue;
                const stdfs::path d = *bdir / name;
                std::error_code ec;
                if (stdfs::is_directory(d, ec) && !is_link(d) && t - mtime_of(d) >= std::max(older_than, kWorkDirAge)) (void)fs::remove_tree(d);
            }
        }
        return n;
    } catch (...) {
        return 0;
    }
}

}   // namespace astrala::feat_dataops
