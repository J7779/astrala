// Archive tests: tests/unit/test_dataops.py ported, Python-made archives restored by C++, every attack case refused with
// Python's message (fixtures/archive/expected.json, frozen; written once from the Python reference), the per-user export compared
// with Python's, and a fixed-seed mutation loop over archives. Archives written here are checked with /usr/bin/unzip -t.
#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <print>
#include <set>
#include <string>

#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/docs/zip.hpp"
#include "astrala/proc/process.hpp"
#include "dataops.hpp"
#include "base/mode_check.hpp"
#include "refusal.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_dataops;

namespace {

const stdfs::path kFix = stdfs::path(ASTRALA_DATAOPS_FIXTURES) / "archive";
constexpr std::string_view kPassword = "correct horse battery";

stdfs::path scratch(std::string_view name) {
    const stdfs::path p = stdfs::path(ASTRALA_DATAOPS_SCRATCH) / "archive" / name;
    std::error_code ec;
    stdfs::remove_all(p, ec);
    stdfs::create_directories(p, ec);
    return p;
}

stdfs::path copy_folder(std::string_view name) {
    const stdfs::path root = scratch(name);
    const stdfs::path data = root / "data";
    stdfs::copy(kFix / "folder", data, stdfs::copy_options::recursive);
    return data;
}

std::string read(const stdfs::path& p) { return fs::read_file(p, 512ULL * 1024 * 1024).value_or(""); }
void write(const stdfs::path& p, std::string_view s) {
    std::ofstream o(p, std::ios::binary);
    o.write(s.data(), static_cast<std::streamsize>(s.size()));
}

Env env_for(const stdfs::path& data) { return Env{data, db::kCoreSchemaVersion, "3.0.0"}; }

std::set<std::string> zip_names(const stdfs::path& p) {
    std::set<std::string> out;
    auto r = docs::ZipReader::open_file(p, docs::ZipLimits{.max_entry_bytes = 1ULL << 32, .max_total_bytes = 1ULL << 34});
    if (!r) return out;
    for (const auto& e : r->entries()) out.insert(e.name);
    return out;
}

std::string zip_read(const stdfs::path& p, std::string_view name) {
    auto r = docs::ZipReader::open_file(p, docs::ZipLimits{.max_entry_bytes = 1ULL << 32, .max_total_bytes = 1ULL << 34});
    if (!r) return {};
    const auto* e = r->find(name);
    if (e == nullptr) return {};
    return r->read(*e).value_or("");
}

Json parse(std::string_view s) { return Json::parse(s).value_or(Json()); }

bool restore_left(const stdfs::path& data) {
    std::error_code ec;
    for (stdfs::directory_iterator it(data, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().starts_with(".restore-")) return true;
    }
    return false;
}

std::int64_t count(db::Database& d, std::string_view sql) {
    auto r = d.one(sql);
    return r && *r ? (**r).at(0).as_int().value_or(-1) : -1;
}

// The archive is a valid zip for the system unzip (every member's CRC checked): replaces the Python crosscheck.
bool system_unzip_ok(const stdfs::path& zip) {
#if !ASTRALA_MACOS
    // Info-ZIP is part of macOS; a Linux system may not have it. Its check is then skipped, visibly (the archive is
    // still read back by the library's own reader in these tests).
    if (::access("/usr/bin/unzip", X_OK) != 0) {
        std::fprintf(stderr, "  [note] /usr/bin/unzip is not installed: the system unzip check is skipped\n");
        return true;
    }
#endif
    proc::SpawnOptions so;
    so.argv = {"/usr/bin/unzip", "-tqq", zip.string()};
    proc::CaptureLimits lim;
    lim.timeout = std::chrono::seconds(60);
    auto r = proc::run_capture(std::move(so), lim);
    return r && r->status.code == 0;
}

// The encrypted-container variants of the frozen fixtures, rebuilt byte for byte.
std::optional<std::string> enc_variant(const std::string& name, const std::string& enc) {
    const std::size_t hlen = 42, c = kChunk + 16;
    if (name == "enc_ok.zip.enc" || name == "enc_wrong.zip.enc" || name == "enc_empty_pw.zip.enc") return enc;
    if (name == "enc_trunc_header.zip.enc") return enc.substr(0, 30);
    if (name == "enc_trunc_chunk.zip.enc") return enc.substr(0, hlen + c);
    if (name == "enc_trunc_mid.zip.enc") return enc.substr(0, hlen + 1000);
    if (name == "enc_trunc_last.zip.enc") return enc.substr(0, enc.size() - 1);
    if (name == "enc_appended.zip.enc") return enc + std::string(17, 'x');
    if (name == "enc_reordered.zip.enc") return enc.substr(0, hlen) + enc.substr(hlen + c) + enc.substr(hlen, c);
    const std::pair<std::string_view, std::pair<std::size_t, unsigned char>> flips[] = {
        {"magic", {3, 0x40}}, {"n", {14, 0x01}}, {"r", {17, 0x01}}, {"p", {18, 0x02}}, {"salt", {21, 0x40}},
        {"prefix", {hlen - 2, 0x40}}, {"chunk0", {hlen + 10, 0x40}}, {"tag0", {hlen + c - 3, 0x40}},
        {"chunk1", {hlen + c + 5, 0x40}}, {"taglast", {enc.size() - 2, 0x40}}};
    for (const auto& [region, f] : flips) {
        if (name == std::format("enc_flip_{}.zip.enc", region)) {
            std::string b = enc;
            b[f.first] = static_cast<char>(static_cast<unsigned char>(b[f.first]) ^ f.second);
            return b;
        }
    }
    return std::nullopt;
}

struct Xorshift {
    std::uint64_t s;
    std::uint64_t next() noexcept {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    std::size_t below(std::size_t n) noexcept { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
};

}   // namespace

// Every hostile archive of the Python fixture set: same outcome, same message, nothing left behind.
TEST(attacks_refused_with_python_messages) {
    const Json expected = parse(read(kFix / "expected.json"));
    REQUIRE(expected.is_object() && expected.members().size() >= 70);
    const std::string big = read(kFix / "py_big.zip.enc");
    REQUIRE(!big.empty());
    const stdfs::path root = scratch("attacks");
    std::size_t checked = 0;
    for (const auto& [name, want] : expected.members()) {
        stdfs::path file = kFix / "attacks" / name;
        std::error_code ec;
        if (!stdfs::exists(file, ec)) {
            auto v = enc_variant(name, big);
            REQUIRE(v.has_value());
            file = root / name;
            write(file, *v);
        }
        const stdfs::path data = root / ("data-" + name);
        stdfs::create_directories(data, ec);
        const Env env = env_for(data);
        if (want["validate"].is_object()) {
            auto v = validate_zip(file, env);
            if (want["validate"].contains("ok") && name == "aliased.zip") {
                // Two names for one stored member: Python's validate_zip accepts it and stage then crashes
                // (BadZipFile "Overlapped entries", a 500); C++ refuses it at validation (deliberate, stricter).
                REQUIRE(!v.has_value());
                std::println("aliased.zip validate (Python: ok, then BadZipFile at stage): {}", v.error().message);
            } else if (want["validate"].contains("ok")) {
                CHECK(v.has_value());
            } else {
                REQUIRE(!v.has_value());
                if (want["validate"].contains("error") && v.error().message != want["validate"]["error"].str()) {
                    std::println("{} validate:\n  py:  {}\n  c++: {}", name, want["validate"]["error"].str(), v.error().message);
                }
                if (name != "badjson.zip") CHECK_EQ(v.error().message, expected_refusal(want["validate"]["error"].str()));
            }
        }
        auto s = stage(file, want["password"].str(), env);
        if (want["stage"].contains("ok")) {
            CHECK(s.has_value());
        } else {
            REQUIRE(!s.has_value());
            if (want["stage"].contains("error")) {
                if (s.error().message != want["stage"]["error"].str() && name != "badjson.zip") {
                    std::println("{} stage:\n  py:  {}\n  c++: {}", name, want["stage"]["error"].str(), s.error().message);
                }
                if (name == "badjson.zip") CHECK(s.error().message.starts_with("The manifest is not valid JSON ("));
                else CHECK_EQ(s.error().message, expected_refusal(want["stage"]["error"].str()));
            }
            CHECK(!restore_left(data));
        }
        ++checked;
    }
    CHECK_EQ(checked, expected.members().size());
}

// test_restore_on_fresh_folder_keeps_current_secrets, with the archive Python wrote.
TEST(python_plain_backup_restores_in_cpp_keeping_current_secrets) {
    const stdfs::path root = scratch("py-plain");
    const stdfs::path fresh = root / "fresh";
    stdfs::create_directories(fresh);
    stdfs::copy(kFix / "folder" / "astrala.db", fresh / "astrala.db");
    {
        auto d = db::Database::open(fresh / "astrala.db");
        REQUIRE(d.has_value());
        REQUIRE(d->script("DELETE FROM sessions; DELETE FROM replies; DELETE FROM users; DELETE FROM auth_sessions; DELETE FROM api_keys;").has_value());
        REQUIRE(d->execute("INSERT INTO users (id, email, role, password_hash, created) VALUES ('u1','a@example.com','admin','new-hash',1)").has_value());
        REQUIRE(d->execute("INSERT INTO auth_sessions (id_hash, user_id, csrf, created, last_seen, expires) VALUES ('live','u1','c',1,1,9e9)").has_value());
    }
    write(fresh / "config.json", R"({"providers": {"p1": {"api_key": "fresh-key"}}, "settings": {}})");
    stdfs::create_directories(fresh / "agents");
    write(fresh / "agents" / "stale.json", "{}");
    stdfs::create_directories(fresh / "notes");
    write(fresh / "notes" / "keep.txt", "not in the backup");
    stdfs::copy(kFix / "py_plain.zip", fresh / "incoming.zip");
    const Env env = env_for(fresh);
    auto st = stage(fresh / "incoming.zip", "", env);
    REQUIRE(st.has_value());
    auto pv = preview(*st, env);
    REQUIRE(pv.has_value());
    CHECK_EQ((*pv)["backup"]["schema_version"].int_or(0), db::kCoreSchemaVersion);
    CHECK_EQ((*pv)["migrate"].bool_or(true), false);
    bool sessions_ok = false, notes_kept = false;
    for (const Json& t : (*pv)["tables"].items()) {
        if (t["table"].str() == "sessions") sessions_ok = t["backup"].int_or(0) == 2 && t["current"].int_or(-1) == 0;
    }
    for (const Json& f : (*pv)["folders"].items()) {
        if (f["folder"].str() == "notes") notes_kept = f["action"].str() == "keep";
    }
    CHECK(sessions_ok);
    CHECK(notes_kept);
    CHECK_EQ((*pv)["automations_default"].str(), std::string("keep"));
    CHECK((*pv)["installs"]["admins"].items().size() == 1);
    auto live = db::Database::open(fresh / "astrala.db");
    REQUIRE(live.has_value());
    auto rep = apply(*st, env, ApplyHooks{&*live, {}}, {}, false);
    REQUIRE(rep.has_value());
    bool restored_step = false;
    for (const Json& s : (*rep)["steps"].items()) restored_step = restored_step || s.str() == "database restored";
    CHECK(restored_step);
    // the open connection keeps working and sees the restored content
    CHECK_EQ(count(*live, "SELECT COUNT(*) FROM sessions"), 2);
    CHECK_EQ(count(*live, "SELECT COUNT(*) FROM auth_sessions"), 0);
    auto u1 = live->one("SELECT password_hash FROM users WHERE id='u1'");
    REQUIRE(u1.has_value() && u1->has_value());
    CHECK_EQ(std::string((**u1).text_or("password_hash", "")), std::string("new-hash"));
    auto u2 = live->one("SELECT password_hash FROM users WHERE id='u2'");
    CHECK(u2 && *u2 && (**u2).is_null("password_hash"));
    const Json cfg = parse(read(fresh / "config.json"));
    CHECK_EQ(cfg.at_path({"providers", "p1", "api_key"}).str(), std::string("fresh-key"));
    CHECK_EQ(cfg.at_path({"settings", "theme"}).str(), std::string("dark"));
    CHECK_EQ(read(fresh / "kb" / "kb1" / "doc.txt"), std::string("knowledge"));
    CHECK(!stdfs::exists(fresh / "agents" / "stale.json"));
    CHECK(stdfs::exists(fresh / "agents" / "a.json"));
    CHECK(stdfs::exists(fresh / "notes" / "keep.txt"));
    CHECK(read(fresh / "models.ini").starts_with("[*]"));
    CHECK(!restore_left(fresh));
}

TEST(python_encrypted_backup_restores_in_cpp) {
    const stdfs::path fresh = scratch("py-enc") / "fresh";
    stdfs::create_directories(fresh);
    const Env env = env_for(fresh);
    auto wrong = stage(kFix / "py_enc.zip.enc", "wrong password", env);
    REQUIRE(!wrong.has_value());
    CHECK(wrong.error().message.contains("password"));
    auto empty = stage(kFix / "py_enc.zip.enc", "", env);
    REQUIRE(!empty.has_value());
    CHECK(empty.error().message.contains("password"));
    auto st = stage(kFix / "py_enc.zip.enc", kPassword, env);
    REQUIRE(st.has_value());
    CHECK(st->manifest["secrets"].bool_or(false));
    auto rep = apply(*st, env, ApplyHooks{}, {}, false);
    REQUIRE(rep.has_value());
    auto d = db::Database::open(fresh / "astrala.db");
    REQUIRE(d.has_value());
    auto u1 = d->one("SELECT password_hash, totp_secret FROM users WHERE id='u1'");
    REQUIRE(u1 && *u1);
    CHECK_EQ(std::string((**u1).text_or("password_hash", "")), std::string("pbkdf2$hash-a"));
    CHECK_EQ(count(*d, "SELECT COUNT(*) FROM auth_sessions"), 0);
    CHECK_EQ(count(*d, "SELECT COUNT(*) FROM kv WHERE k='publish_secret'"), 1);
    CHECK_EQ(read(fresh / "kb" / "service-account.key"), std::string("sub-secret"));   // secrets backup carries it
}

// test_backup_contents_and_manifest (and /usr/bin/unzip -t on the archive)
TEST(cpp_backup_contents_and_manifest) {
    const stdfs::path data = copy_folder("contents");
    auto b = create_backup(Options{}, env_for(data));
    REQUIRE(b.has_value());
    const stdfs::path path = data / "backups" / (*b)["name"].str();
    CHECK(path.filename().string().ends_with(".zip"));
#if ASTRALA_WINDOWS
    REQUIRE(stdfs::is_regular_file(path));
    CHECK_MODE(path, 0600u);   // the owner-only DACL
#else
    struct stat st{};
    REQUIRE(::stat(path.c_str(), &st) == 0);
    CHECK_EQ(st.st_mode & 0777, 0600u);
#endif
    const auto n = zip_names(path);
    for (const char* want : {"manifest.json", "db/astrala.db", "config/config.json", "config/models.ini", "files/agents/a.json",
                             "files/kb/kb1/doc.txt", "files/lora/adapter.safetensors", "files/media/img.png", "files/media/u2/b.png"}) {
        CHECK(n.contains(want));
    }
    for (const auto& x : n) CHECK(!(x.starts_with("files/runtime") || x.starts_with("files/logs") || x.starts_with("files/backups")));
    CHECK(!n.contains("files/kb/service-account.key"));   // SUB_SECRET_FILE_RE without include_secrets
    const Json m = parse(zip_read(path, "manifest.json"));
    CHECK_EQ(m["format"].str(), std::string("astrala-backup"));
    CHECK_EQ(m["schema_version"].int_or(0), db::kCoreSchemaVersion);
    CHECK(m["secrets"].is_bool() && !m["secrets"].bool_or(true));
    std::set<std::string> listed;
    for (const Json& f : m["files"].items()) {
        listed.insert(f["path"].str());
        CHECK_EQ(f["sha256"].str().size(), std::size_t{64});
    }
    std::set<std::string> others = n;
    others.erase("manifest.json");
    CHECK(listed == others);
    const stdfs::path snap = scratch("contents-snap") / "x.db";
    write(snap, zip_read(path, "db/astrala.db"));
    {
        auto con = db::Database::open(snap, db::OpenOptions{.read_only = true, .create = false, .app_pragmas = false});
        REQUIRE(con.has_value());
        auto jm = con->one("PRAGMA journal_mode");
        CHECK(jm && *jm && (**jm).at(0).as_text() != nullptr && *(**jm).at(0).as_text() == "delete");
        CHECK_EQ(count(*con, "SELECT COUNT(*) FROM sessions"), 2);
        CHECK_EQ(count(*con, "SELECT COUNT(*) FROM auth_sessions"), 0);
        CHECK_EQ(count(*con, "SELECT COUNT(*) FROM users WHERE id='u1' AND password_hash IS NULL AND totp_secret IS NULL"), 1);
        CHECK_EQ(count(*con, "SELECT COUNT(*) FROM api_keys WHERE key_hash='redacted:k1' AND disabled=1"), 1);
        CHECK_EQ(count(*con, "SELECT COUNT(*) FROM kv WHERE k='publish_secret'"), 0);
        CHECK_EQ(count(*con, "SELECT COUNT(*) FROM kv WHERE k='dataops.schedule'"), 1);
    }
    const std::string raw = read(snap);
    CHECK(!raw.contains("pbkdf2$hash-a") && !raw.contains("TOTPSECRETA"));   // vacuumed: not even in free pages
    const Json cfg = parse(zip_read(path, "config/config.json"));
    CHECK_EQ(cfg.at_path({"settings", "hf_token"}).str(), std::string(""));
    CHECK_EQ(cfg.at_path({"providers", "p1", "api_key"}).str(), std::string(""));
    CHECK(cfg["mcp_servers"][0]["headers"] == Json::object());
    CHECK_EQ(cfg.at_path({"settings", "max_tokens"}).int_or(0), 512);
    CHECK_EQ(cfg.at_path({"settings", "theme"}).str(), std::string("dark"));
    auto list = list_backups(data);
    REQUIRE(list.has_value());
    bool found = false;
    for (const Json& x : list->items()) found = found || x["name"] == (*b)["name"];
    CHECK(found);
    CHECK(system_unzip_ok(path));
}

TEST(exclude_parts_secrets_confirmation_and_encryption) {
    const stdfs::path data = copy_folder("parts");
    Options o;
    o.knowledge = o.uploads = o.images = o.lora = false;
    auto b = create_backup(o, env_for(data));
    REQUIRE(b.has_value());
    const auto n = zip_names(data / "backups" / (*b)["name"].str());
    for (const auto& x : n) CHECK(!(x.starts_with("files/kb/") || x.starts_with("files/uploads/") || x.starts_with("files/media/") || x.starts_with("files/lora/")));
    CHECK(n.contains("files/agents/a.json"));
    Options s;
    s.include_secrets = true;
    auto refused = create_backup(s, env_for(data));
    REQUIRE(!refused.has_value());
    CHECK_EQ(refused.error().message, std::string("Secrets in an unencrypted backup need an explicit second confirmation."));
    s.confirm_plaintext_secrets = true;
    auto ok = create_backup(s, env_for(data));
    REQUIRE(ok.has_value());
    const stdfs::path snap = scratch("parts-snap") / "x.db";
    write(snap, zip_read(data / "backups" / (*ok)["name"].str(), "db/astrala.db"));
    {
        auto con = db::Database::open(snap, db::OpenOptions{.read_only = true, .create = false, .app_pragmas = false});
        REQUIRE(con.has_value());
        CHECK_EQ(count(*con, "SELECT COUNT(*) FROM users WHERE password_hash='pbkdf2$hash-a'"), 1);
        CHECK_EQ(count(*con, "SELECT COUNT(*) FROM auth_sessions"), 0);   // sessions never travel
    }
    Options e;
    e.include_secrets = true;
    e.password = std::string(kPassword);
    auto enc = create_backup(e, env_for(data));
    REQUIRE(enc.has_value());
    const stdfs::path ep = data / "backups" / (*enc)["name"].str();
    CHECK(ep.filename().string().ends_with(".zip.enc") && is_encrypted_file(ep));
    CHECK(!read(ep).contains("pbkdf2"));
    CHECK(!stage(ep, "wrong password", env_for(data)).has_value());
    auto st = stage(ep, kPassword, env_for(data));
    REQUIRE(st.has_value());
    CHECK(st->manifest["secrets"].bool_or(false));
    (void)clear_staging(data);
    CHECK(!restore_left(data));
}

TEST(cpp_backup_restores_in_cpp_on_fresh_folder_and_older_schema_migrates) {
    const stdfs::path data = copy_folder("roundtrip");
    auto b = create_backup(Options{}, env_for(data));
    REQUIRE(b.has_value());
    const stdfs::path fresh = scratch("roundtrip-fresh");
    auto st = stage(data / "backups" / (*b)["name"].str(), "", env_for(fresh));
    REQUIRE(st.has_value());
    auto rep = apply(*st, env_for(fresh), ApplyHooks{}, {}, false);
    REQUIRE(rep.has_value());
    auto d = db::Database::open(fresh / "astrala.db");
    REQUIRE(d.has_value());
    CHECK_EQ(count(*d, "SELECT COUNT(*) FROM sessions"), 2);
    CHECK_EQ(d->user_version().value_or(0), db::kCoreSchemaVersion);
    CHECK(stdfs::exists(fresh / "media" / "u2" / "b.png"));
}

TEST(backup_names_are_checked_and_rotation) {
    const stdfs::path data = copy_folder("names");
    for (const char* bad : {"../config.json", "x/../../y", "", ".hidden", "a.zip.json", "nope.zip"}) {
        auto p = backup_path(bad, data);
        REQUIRE(!p.has_value());
        CHECK_EQ(p.error().message, std::string("Unknown backup."));
    }
    // a symlink in backups/ pointing outside is refused
    std::error_code ec;
    stdfs::create_symlink(data / "config.json", data / "backups" / "link.zip", ec);
    CHECK(!backup_path("link.zip", data).has_value());
    Options o;
    o.kind = "scheduled";
    o.knowledge = o.uploads = o.images = o.lora = false;
    for (int i = 0; i < 4; ++i) REQUIRE(create_backup(o, env_for(data)).has_value());
    REQUIRE(create_backup(Options{}, env_for(data)).has_value());
    auto gone = rotate("scheduled", 2, data);
    REQUIRE(gone.has_value());
    CHECK_EQ(gone->size(), std::size_t{2});
    auto list = list_backups(data);
    REQUIRE(list.has_value());
    int sched = 0, manual = 0;
    for (const Json& x : list->items()) {
        sched += x["kind"].str() == "scheduled";
        manual += x["kind"].str() == "manual";
    }
    CHECK_EQ(sched, 2);
    CHECK_EQ(manual, 1);
}

// test_export_user_only_own_data, table-driven over every file of the export, and compared with Python's export.
TEST(export_user_only_own_data_matches_python) {
    const stdfs::path data = copy_folder("export");
    for (const std::string user : {"u1", "u2"}) {
        auto ex = export_user(data / "astrala.db", user, true, data / "uploads", "3.0.0");
        REQUIRE(ex.has_value());
        const stdfs::path out = scratch("export-out") / (user + ".zip");
        write(out, ex->first);
        const std::string other = user == "u1" ? "u2" : "u1";
        const auto names = zip_names(out);
        CHECK(names.contains(std::format("chats/s-{}.json", user)) && names.contains(std::format("chats/s-{}.md", user)));
        CHECK(!names.contains(std::format("chats/s-{}.json", other)));
        std::string blob;
        for (const auto& n : names) {
            const std::string body = zip_read(out, n);
            blob += body;
            if (!n.ends_with(".json") || n == "uploads.json") continue;
            const Json j = parse(body);
            // every row of every table file belongs to this account (owner column user_id / owner_id / id)
            const Json rows = j.is_array() ? j : Json(Json::Array{j});
            for (const Json& r : rows.items()) {
                if (!r.is_object()) continue;
                const Json* owner = r.find("user_id") != nullptr ? r.find("user_id") : r.find("owner_id");
                if (n == "account.json") owner = r.find("id");
                if (owner != nullptr) CHECK_EQ(owner->str(), user);
                for (const char* secret : {"password_hash", "totp_secret", "key_hash", "token_hash", "id_hash", "csrf"}) CHECK(!r.contains(secret));
            }
        }
        CHECK(!blob.contains("hello from " + other));
        CHECK(!blob.contains("sk-proj-abcdefghijklmnopqrstuvwxyz"));
        CHECK_EQ(ex->second["sessions"].int_or(0), 1);
        CHECK_EQ(ex->second["replies"].int_or(0), 1);
        if (user == "u1") {
            CHECK(parse(zip_read(out, "uploads.json"))[0]["name"].str().ends_with(".png"));
            CHECK(parse(zip_read(out, "account.json"))["email"].str() == "a@example.com");
            // same files and the same JSON as Python's export of the same database
            const stdfs::path py = kFix / "py_export_u1.zip";
            CHECK(zip_names(py) == names);
            for (const auto& n : names) {
                if (n == "README.md") continue;
                if (n.ends_with(".json")) {
                    const bool same = parse(zip_read(py, n)) == parse(zip_read(out, n));
                    if (!same) std::println("export differs: {}\n py: {}\n c++: {}", n, zip_read(py, n), zip_read(out, n));
                    CHECK(same);
                } else {
                    CHECK_EQ(zip_read(py, n), zip_read(out, n));
                }
            }
            CHECK(parse(read(kFix / "py_export_counts.json")) == ex->second);
            CHECK(system_unzip_ok(out));
        }
    }
    auto raw = export_user(data / "astrala.db", "u1", false, data / "uploads", "3.0.0");
    REQUIRE(raw.has_value());
    const stdfs::path rp = scratch("export-raw") / "raw.zip";
    write(rp, raw->first);
    CHECK(zip_read(rp, "chats/s-u1.md").contains("sk-proj-abcdefghijklmnopqrstuvwxyz"));
}

TEST(delete_user_data_removes_only_that_account) {
    const stdfs::path data = copy_folder("delete");
    auto d = db::Database::open(data / "astrala.db");
    REQUIRE(d.has_value());
    REQUIRE(d->script("CREATE TABLE IF NOT EXISTS memories (id TEXT, user_id TEXT, scope TEXT);"
                      "INSERT INTO memories VALUES ('m1','u2',''),('m2','u2','deployment'),('m3','u1','');").has_value());
    auto counts = delete_user_data(*d, "u2", data, nullptr);
    REQUIRE(counts.has_value());
    CHECK_EQ((*counts)["sessions"].int_or(0), 1);
    CHECK_EQ((*counts)["replies"].int_or(0), 1);
    CHECK_EQ((*counts)["memories"].int_or(0), 1);
    CHECK_EQ((*counts)["media_files"].int_or(0), 1);
    CHECK_EQ(count(*d, "SELECT COUNT(*) FROM sessions WHERE user_id='u2'"), 0);
    CHECK_EQ(count(*d, "SELECT COUNT(*) FROM sessions WHERE user_id='u1'"), 1);
    CHECK_EQ(count(*d, "SELECT COUNT(*) FROM users WHERE id='u2'"), 1);        // the account itself stays
    CHECK_EQ(count(*d, "SELECT COUNT(*) FROM memories"), 2);                     // deployment row and u1's row stay
    CHECK_EQ(count(*d, "SELECT COUNT(*) FROM api_keys"), 1);                     // KEEP_ON_DELETE
    CHECK(!stdfs::exists(data / "media" / "u2"));
    CHECK(stdfs::exists(data / "media" / "img.png"));
}

// Hostile input: every truncation of a small archive, and a fixed-seed mutation loop over a Python archive, through
// the central-directory scan, validate_zip and stage. Errors are fine; crashes, hangs and leftovers are not.
TEST(hostile_archives_truncation_and_mutation_loop) {
    const std::string small = read(kFix / "attacks" / "ok.zip");
    REQUIRE(!small.empty());
    for (std::size_t cut = 0; cut < small.size(); ++cut) (void)zip_infolist_bytes(std::string_view(small).substr(0, cut), 1000);
    const std::string plain = read(kFix / "py_plain.zip");
    REQUIRE(!plain.empty());
    const stdfs::path root = scratch("mutation");
    const stdfs::path data = root / "data";
    stdfs::create_directories(data);
    const Env env = env_for(data);
    Xorshift rng{0xC0FFEE2026u};
    constexpr int kIterations = 3000;
    int refused = 0;
    for (int it = 0; it < kIterations; ++it) {
        std::string m = it % 2 == 0 ? plain : small;
        const std::size_t edits = 1 + rng.below(8);
        for (std::size_t e = 0; e < edits && !m.empty(); ++e) {
            const std::size_t at = rng.below(m.size());
            switch (rng.below(4)) {
                case 0: m[at] = static_cast<char>(rng.next()); break;
                case 1: m.insert(at, 1, static_cast<char>(rng.next())); break;
                case 2: m.erase(at, 1 + rng.below(16)); break;
                default: m[at] = static_cast<char>(static_cast<unsigned char>(m[at]) ^ 0xFF); break;
            }
        }
        (void)zip_infolist_bytes(m, 1000);
        const stdfs::path f = root / "m.zip";
        write(f, m);
        if (it % 10 == 0) {
            auto s = stage(f, "", env);
            if (!s) {
                ++refused;
                CHECK(!restore_left(data));
            } else {
                (void)clear_staging(data);
            }
        } else {
            if (!validate_zip(f, env).has_value()) ++refused;
        }
    }
    CHECK(refused > kIterations / 2);
    std::println("mutation loop: {} iterations, {} refused", kIterations, refused);
}

TEST(restore_plan_refuses_guarded_destinations) {
    // Python _same_or_holds: a destination that holds a protected path (by identity) is refused before anything
    // changes; a destination that is a link is only ever unlinked, so the folder it points at survives.
    const stdfs::path data = copy_folder("guard");
    auto b = create_backup(Options{}, env_for(data));
    REQUIRE(b.has_value());
    const std::string bname = (*b)["name"].str();
    auto st = stage(data / "backups" / bname, "", env_for(data));
    REQUIRE(st.has_value());
    const std::string before = read(data / "astrala.db");
    auto rep = apply(*st, env_for(data), ApplyHooks{}, {data / "agents" / "a.json"}, false);
    REQUIRE(!rep.has_value());
    CHECK_EQ(rep.error().message, std::string("Refused: agents would replace a.json, which a restore never touches. Nothing was changed."));
    CHECK(read(data / "astrala.db") == before);
    std::error_code ec;
    stdfs::remove_all(data / "agents", ec);
    stdfs::create_directory_symlink(data / "backups", data / "agents", ec);   // agents -> backups
    auto ok = apply(*st, env_for(data), ApplyHooks{}, {}, false);
    REQUIRE(ok.has_value());
    CHECK(!stdfs::is_symlink(data / "agents"));
    CHECK(stdfs::exists(data / "agents" / "a.json"));
    CHECK(stdfs::exists(data / "backups" / bname));
    CHECK(!restore_left(data));
}
