// Secrets vault. Python reference: astrala/vault.py (whole module).
#include "astrala/feat_actions/vault.hpp"

#if ASTRALA_WINDOWS
#include "private_file_windows.hpp"
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <format>
#include <span>
#include <utility>

#include "astrala/base/encoding.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/clock.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/aead.hpp"
#include "astrala/db/database.hpp"
#include "common.hpp"

namespace astrala::feat_actions {

namespace {

constexpr std::string_view kScopes[] = {"user", "deployment"};
constexpr int kKeyCreateAttempts = 3;   // vault._load_or_create_key: for _ in range(3)
constexpr std::size_t kMaxKeyFileRead = 4096;

#if !ASTRALA_WINDOWS
// A file descriptor closed on destruction.
class UniqueFd {
public:
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    ~UniqueFd() {
        if (fd_ >= 0) ::close(fd_);
    }
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

private:
    int fd_;
};
#endif

Error vault_error(std::string message) { return Error{"vault", std::move(message), 400}; }

#if ASTRALA_WINDOWS
// Windows: the key file through a HANDLE that does not follow a reparse point; "tightening" replaces its DACL with the
// owner-only one (the chmod 0600 of vault._read_key), through the same handle.
Result<std::optional<crypto::SecureBytes>> read_key(const std::filesystem::path& p) {
    HANDLE raw = ::CreateFileW(p.c_str(), GENERIC_READ | WRITE_DAC | READ_CONTROL, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) return std::optional<crypto::SecureBytes>();
        return std::unexpected(vault_error("The vault key file is damaged."));
    }
    winpriv::Handle h(raw);
    if (!winpriv::is_plain_disk_file(h.get())) return std::unexpected(vault_error("The vault key file is damaged."));
    (void)winpriv::set_owner_only(h.get());
    crypto::SecureBytes buf(kMaxKeyFileRead);
    std::size_t got = 0;
    while (got < buf.size()) {
        const auto rest = buf.span().subspan(got);
        const std::int64_t n = winpriv::read_some(h.get(), rest.data(), rest.size());
        if (n < 0) return std::unexpected(vault_error("The vault key file is damaged."));
        if (n == 0) break;
        got += static_cast<std::size_t>(n);
    }
    return std::optional<crypto::SecureBytes>(crypto::SecureBytes(buf.view().first(got)));
}
#else
Status write_full(int fd, crypto::ByteView data) {
    std::size_t done = 0;
    while (done < data.size()) {
        const auto rest = data.subspan(done);
        const ssize_t n = ::write(fd, rest.data(), rest.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return fail("io", "The vault key file could not be created.");
        }
        done += static_cast<std::size_t>(n);
    }
    return {};
}

// The key file's bytes; nullopt when there is no file. Tightens a key file someone loosened (vault._read_key).
Result<std::optional<crypto::SecureBytes>> read_key(const std::filesystem::path& p) {
    struct stat st {};
    if (::lstat(p.c_str(), &st) != 0) {
        if (errno == ENOENT) return std::optional<crypto::SecureBytes>();
        return std::unexpected(vault_error("The vault key file is damaged."));
    }
    if (!S_ISREG(st.st_mode)) return std::unexpected(vault_error("The vault key file is damaged."));
    if ((st.st_mode & 077) != 0) (void)::chmod(p.c_str(), 0600);
    UniqueFd fd(::open(p.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd.valid()) return std::unexpected(vault_error("The vault key file is damaged."));
    crypto::SecureBytes buf(kMaxKeyFileRead);
    std::size_t got = 0;
    while (got < buf.size()) {
        const auto rest = buf.span().subspan(got);
        const ssize_t n = ::read(fd.get(), rest.data(), rest.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(vault_error("The vault key file is damaged."));
        }
        if (n == 0) break;
        got += static_cast<std::size_t>(n);
    }
    return std::optional<crypto::SecureBytes>(crypto::SecureBytes(buf.view().first(got)));
}
#endif

std::string_view as_text(crypto::ByteView b) noexcept {
    return {reinterpret_cast<const char*>(b.data()), b.size()};   // C API boundary: bytes viewed as chars
}

bool ref_name_at(std::string_view s, std::size_t& i, std::string& name) {
    // {{ \s* secret: NAME \s* }}  with NAME = [A-Za-z][A-Za-z0-9_]{0,63}
    if (s.substr(i, 2) != "{{") return false;
    std::size_t j = i + 2;
    while (j < s.size() && py_space(s[j])) ++j;
    if (s.substr(j, 7) != "secret:") return false;
    j += 7;
    const std::size_t start = j;
    if (j >= s.size() || !ascii_alpha(s[j])) return false;
    ++j;
    while (j < s.size() && j - start < 64 && (ascii_alnum(s[j]) || s[j] == '_')) ++j;
    const std::size_t end = j;
    while (j < s.size() && py_space(s[j])) ++j;
    if (s.substr(j, 2) != "}}") return false;
    name.assign(s.substr(start, end - start));
    i = j + 2;
    return true;
}

}   // namespace

std::string_view Secret::reveal() const noexcept { return as_text(value_.view()); }

std::string Secret::describe() const { return std::format("Secret({}=****)", name_.empty() ? std::string("?") : name_); }

bool valid_secret_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 64 || !ascii_alpha(name[0])) return false;
    return std::ranges::all_of(name, [](char c) { return ascii_alnum(c) || c == '_'; });
}

std::vector<SecretRef> find_secret_refs(std::string_view text) {
    std::vector<SecretRef> out;
    std::string name;
    for (std::size_t i = 0; i < text.size();) {
        std::size_t j = i;
        if (ref_name_at(text, j, name)) {
            out.push_back(SecretRef{i, j, name});
            i = j;
        } else {
            ++i;
        }
    }
    return out;
}

std::vector<std::string> secret_refs(std::string_view text) {
    std::vector<std::string> out;
    for (auto& r : find_secret_refs(text)) out.push_back(std::move(r.name));
    return out;
}

bool is_ref_only(std::string_view text) {
    const std::string_view t = py_strip(text);
    std::size_t i = 0;
    std::string name;
    return ref_name_at(t, i, name) && i == t.size();
}

bool has_ref(std::string_view text) { return !secret_refs(text).empty(); }

bool maskable(std::string_view value) noexcept { return cp_len(value) >= kMaskMin; }

std::vector<std::string> mask_forms(std::string_view raw) {
    std::vector<std::string> out;
    if (cp_len(raw) < kMaskFloor) return out;
    const std::string q_all = percent_encode(raw, ""), q_path = percent_encode(raw, "/");
    std::string q_plus = replace_all(q_all, "%20", "+");
    const std::string j_ascii = python_json_dumps(Json(std::string(raw)));
    const std::string j_utf8 = python_json_dumps(Json(std::string(raw)), PythonDumpOptions{.ensure_ascii = false});
    const std::string ja = j_ascii.substr(1, j_ascii.size() - 2), ju = j_utf8.substr(1, j_utf8.size() - 2);
    const std::string forms[] = {std::string(raw), q_all, q_path, to_lower_ascii(q_all), to_lower_ascii(q_path), q_plus,
                                 base64_encode(raw), base64url_encode(raw, true), ja, ju,
                                 replace_all(ja, "/", "\\/"), replace_all(raw, "/", "\\/"),
                                 html_escape(raw, true), html_escape(raw, false),
                                 replace_all(html_escape(raw, true), "&#x27;", "&#39;")};
    for (const auto& f : forms) {
        if (!f.empty() && cp_len(f) >= kMaskFloor && std::ranges::find(out, f) == out.end()) out.push_back(f);
    }
    return out;
}

std::string mask(std::string_view text, const std::vector<std::string>& values) {
    std::string out(text);
    std::vector<std::string> forms;
    for (const auto& v : values) {
        for (auto& f : mask_forms(v)) {
            if (std::ranges::find(forms, f) == forms.end()) forms.push_back(std::move(f));
        }
    }
    std::ranges::stable_sort(forms, [](const std::string& a, const std::string& b) { return cp_len(a) > cp_len(b); });
    for (const auto& f : forms) out = replace_all(out, f, "****");
    for (auto& f : forms) wipe_string(f);
    return out;
}

// ------------------------------------------------------------------------------------------------ Vault

Vault::Vault(db::Database& db, std::filesystem::path key_path, AuditSink audit)
    : db_(db), key_path_(std::move(key_path)), audit_(std::move(audit)) {}

std::string Vault::aad(std::string_view scope, std::string_view owner, std::string_view name) {
    return std::format("astrala-vault:v1:{}:{}:{}", scope, owner, name);
}

#if ASTRALA_WINDOWS
// Windows: the same protocol. The lock is LockFileEx on "<key>.lock"; the exclusive publish of a new key (link() on
// POSIX) is MoveFileExW without MOVEFILE_REPLACE_EXISTING, which fails when someone else created the key first.
Result<crypto::SecureBytes> Vault::load_or_create_key() const {
    const std::filesystem::path& p = key_path_;
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::filesystem::path lock_path = p;
    lock_path += ".lock";
    winpriv::OwnerOnly oo;
    winpriv::Handle lock_h(::CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         oo.attributes(), OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                                         nullptr));
    if (!oo.ok() || !lock_h.valid() || !winpriv::is_plain_disk_file(lock_h.get()))
        return std::unexpected(vault_error("The vault key file could not be created."));
    OVERLAPPED ov{};
    if (!::LockFileEx(lock_h.get(), LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &ov))
        return std::unexpected(vault_error("The vault key file could not be created."));
    for (int attempt = 0; attempt < kKeyCreateAttempts; ++attempt) {
        auto raw = read_key(p);
        if (!raw) return std::unexpected(raw.error());
        if (raw->has_value() && (*raw)->size() == kVaultKeySize) return std::move(**raw);
        if (raw->has_value() && !(*raw)->empty()) return std::unexpected(vault_error("The vault key file is damaged."));
        auto key = crypto::random_secure(kVaultKeySize);
        if (!key) return std::unexpected(vault_error("The vault key file could not be created."));
        std::filesystem::path tmp = p;
        tmp += std::format(".{}.{}.tmp", ::GetCurrentProcessId(), ids::token_hex(6));
        {
            winpriv::Handle fd(winpriv::open_private(tmp, winpriv::Open::kCreateNew));
            if (!fd.valid()) return std::unexpected(vault_error("The vault key file could not be created."));
            if (!winpriv::write_all(fd.get(), key->view().data(), key->view().size()) || !::FlushFileBuffers(fd.get())) {
                fd.reset();
                (void)::DeleteFileW(tmp.c_str());
                return std::unexpected(vault_error("The vault key file could not be created."));
            }
        }
        if (raw->has_value()) {   // empty file: swap the complete key in (we hold the lock)
            const bool ok = ::MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
            (void)::DeleteFileW(tmp.c_str());
            if (!ok) return std::unexpected(vault_error("The vault key file could not be created."));
            return std::move(*key);
        }
        // exclusive: fails when someone else created the key first
        const bool moved = ::MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
        const DWORD move_error = ::GetLastError();
        (void)::DeleteFileW(tmp.c_str());
        if (moved) return std::move(*key);
        if (move_error == ERROR_ALREADY_EXISTS || move_error == ERROR_FILE_EXISTS) continue;   // read theirs
        winpriv::Handle fd2(winpriv::open_private(p, winpriv::Open::kCreateNew));
        if (!fd2.valid()) {
            const DWORD e = ::GetLastError();
            if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) continue;
            return std::unexpected(vault_error("The vault key file could not be created."));
        }
        if (!winpriv::write_all(fd2.get(), key->view().data(), key->view().size()) || !::FlushFileBuffers(fd2.get()))
            return std::unexpected(vault_error("The vault key file could not be created."));
        return std::move(*key);
    }
    return std::unexpected(vault_error("The vault key file could not be created."));
}
#else
Result<crypto::SecureBytes> Vault::load_or_create_key() const {
    const std::filesystem::path& p = key_path_;
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    const std::string lock_path = p.string() + ".lock";
    UniqueFd lock_fd(::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (!lock_fd.valid()) return std::unexpected(vault_error("The vault key file could not be created."));
    while (::flock(lock_fd.get(), LOCK_EX) != 0 && errno == EINTR) {
    }
    for (int attempt = 0; attempt < kKeyCreateAttempts; ++attempt) {
        auto raw = read_key(p);
        if (!raw) return std::unexpected(raw.error());
        if (raw->has_value() && (*raw)->size() == kVaultKeySize) return std::move(**raw);
        if (raw->has_value() && !(*raw)->empty()) return std::unexpected(vault_error("The vault key file is damaged."));
        auto key = crypto::random_secure(kVaultKeySize);
        if (!key) return std::unexpected(vault_error("The vault key file could not be created."));
        const std::string tmp = std::format("{}.{}.{}.tmp", p.string(), ::getpid(), ids::token_hex(6));
        {
            UniqueFd fd(::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
            if (!fd.valid()) return std::unexpected(vault_error("The vault key file could not be created."));
            if (!write_full(fd.get(), key->view()) || ::fsync(fd.get()) != 0) {
                (void)::unlink(tmp.c_str());
                return std::unexpected(vault_error("The vault key file could not be created."));
            }
        }
        if (raw->has_value()) {   // empty file: swap the complete key in (we hold the lock)
            const int rc = ::rename(tmp.c_str(), p.c_str());
            (void)::unlink(tmp.c_str());
            if (rc != 0) return std::unexpected(vault_error("The vault key file could not be created."));
            return std::move(*key);
        }
        const int rc = ::link(tmp.c_str(), p.c_str());   // exclusive: fails when someone else created the key first
        const int link_errno = errno;
        (void)::unlink(tmp.c_str());
        if (rc == 0) return std::move(*key);
        if (link_errno == EEXIST) continue;               // read theirs
        UniqueFd fd2(::open(p.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (!fd2.valid()) {
            if (errno == EEXIST) continue;
            return std::unexpected(vault_error("The vault key file could not be created."));
        }
        if (!write_full(fd2.get(), key->view()) || ::fsync(fd2.get()) != 0)
            return std::unexpected(vault_error("The vault key file could not be created."));
        return std::move(*key);
    }
    return std::unexpected(vault_error("The vault key file could not be created."));
}
#endif

Result<const crypto::SecureBytes*> Vault::key() {
    std::scoped_lock lock(mu_);
    if (key_.empty()) {
        auto k = load_or_create_key();
        if (!k) return std::unexpected(k.error());
        key_ = std::move(*k);
    }
    return &key_;
}

Status Vault::migrate() {
    std::scoped_lock lock(mu_);
    if (migrated_) return {};
    auto cols = db_.columns("act_secrets");
    if (!cols) return std::unexpected(cols.error());
    if (!cols->empty() && std::ranges::find(*cols, "short") == cols->end()) {
        if (auto r = db_.execute("ALTER TABLE act_secrets ADD COLUMN short INTEGER DEFAULT 0"); !r) return std::unexpected(r.error());
    }
    migrated_ = true;
    return {};
}

Result<std::string> Vault::encrypt(std::string_view value, std::string_view aad_text) {
    auto k = key();
    if (!k) return std::unexpected(k.error());
    auto sealed = crypto::vault_seal((*k)->view(), crypto::as_bytes(value), crypto::as_bytes(aad_text));
    if (!sealed) return std::unexpected(vault_error("A secret could not be encrypted."));
    return std::string(as_text(*sealed));
}

Result<crypto::SecureBytes> Vault::decrypt(std::string_view blob, std::string_view aad_text) {
    auto k = key();
    if (!k) return std::unexpected(k.error());
    auto opened = crypto::vault_open((*k)->view(), crypto::as_bytes(blob), crypto::as_bytes(aad_text));
    if (!opened || !is_valid_utf8(as_text(opened->view())))
        return std::unexpected(vault_error("A secret could not be decrypted (the vault key changed or the data was altered)."));
    return std::move(*opened);
}

void Vault::audit(std::string_view user, std::string_view kind, std::string_view target, std::string_view detail) noexcept {
    try {
        Json row = Json::object({{"ts", now_unix()}, {"user_id", user.empty() ? std::string("owner") : std::string(user)},
                                 {"kind", std::string(kind)}, {"target", cp_head(target, kAuditTargetMax)},
                                 {"detail", cp_head(detail, kAuditDetailMax)}});
        if (audit_) {
            audit_(row);
            return;
        }
        (void)db_.insert("act_audit", {{"ts", row["ts"].double_or(0)}, {"user_id", row["user_id"].str()}, {"kind", row["kind"].str()},
                                       {"target", row["target"].str()}, {"detail", row["detail"].str()}});
    } catch (...) {
    }
}

namespace {
struct Checked {
    std::string scope, owner, name;
};
Result<Checked> check(std::string_view scope, std::string_view owner, std::string_view name) {
    if (std::ranges::find(kScopes, scope) == std::end(kScopes)) return std::unexpected(vault_error("Unknown secret scope."));
    if (!valid_secret_name(name))
        return std::unexpected(vault_error("A secret name starts with a letter and has only letters, digits and _ (at most 64)."));
    return Checked{std::string(scope), scope == "deployment" ? std::string("*") : (owner.empty() ? std::string("owner") : std::string(owner)),
                   std::string(name)};
}
Json public_row(const db::Row& r) {
    auto num = [&](std::string_view c) -> Json {
        const db::Value* v = r.find(c);
        if (v == nullptr || v->is_null()) return Json();
        if (auto d = v->as_double()) return Json(*d);
        return Json();
    };
    return Json::object({{"name", std::string(r.text_or("name", ""))}, {"scope", std::string(r.text_or("scope", ""))},
                         {"last4", std::string(r.text_or("last4", ""))}, {"created", num("created")}, {"updated", num("updated")},
                         {"used", num("used")}, {"maskable", !r.truthy("short")}});
}
std::string last4(std::string_view value) {
    const std::size_t n = cp_len(value);
    return n >= 12 ? cp_tail(value, 4) : std::string();
}
}   // namespace

Result<Json> Vault::list(std::string_view scope, std::string_view owner) {
    auto c = check(scope, owner, "x");
    if (!c) return std::unexpected(c.error());
    if (auto st = migrate(); !st) return std::unexpected(st.error());
    auto rows = db_.query("SELECT name, scope, last4, created, updated, used, short FROM act_secrets WHERE scope=? AND owner=? ORDER BY name",
                          {c->scope, c->owner});
    if (!rows) return std::unexpected(rows.error());
    Json out = Json::array();
    for (const auto& r : *rows) out.push_back(public_row(r));
    return out;
}

Result<Json> Vault::put(std::string_view scope, std::string_view owner, std::string_view name, const Json& value_json,
                        std::string_view actor) {
    auto c = check(scope, owner, name);
    if (!c) return std::unexpected(c.error());
    const std::string_view value = value_json.is_string() ? std::string_view(value_json.str()) : std::string_view();
    if (!value_json.is_string() || value.empty() || cp_len(value) > kMaxSecretValue)
        return std::unexpected(vault_error(std::format("A secret value is 1 to {} characters.", kMaxSecretValue)));
    if (value.find_first_of(std::string_view("\r\n\0", 3)) != std::string_view::npos)
        return std::unexpected(vault_error("A secret value cannot contain line breaks."));
    if (auto st = migrate(); !st) return std::unexpected(st.error());
    const double now = now_unix();
    const int is_short = maskable(value) ? 0 : 1;
    auto blob = encrypt(value, aad(c->scope, c->owner, c->name));
    if (!blob) return std::unexpected(blob.error());
    const db::Value blob_v = db::Value::blob(std::span(reinterpret_cast<const std::uint8_t*>(blob->data()), blob->size()));
    std::string kind;
    {
        auto hold = db_.hold();   // check-then-insert under the connection lock (count limit, unique name)
        auto old = db_.one("SELECT id FROM act_secrets WHERE scope=? AND owner=? AND name=?", {c->scope, c->owner, c->name});
        if (!old) return std::unexpected(old.error());
        if (*old) {
            auto r = db_.execute("UPDATE act_secrets SET blob=?, last4=?, updated=?, short=? WHERE id=?",
                                 {blob_v, last4(value), now, is_short, std::string((*old)->text_or("id", ""))});
            if (!r) return std::unexpected(r.error());
            kind = "secret.rotate";
        } else {
            auto n = db_.one("SELECT COUNT(*) n FROM act_secrets WHERE scope=? AND owner=?", {c->scope, c->owner});
            if (!n) return std::unexpected(n.error());
            if (*n && (*n)->int_or("n", 0) >= static_cast<std::int64_t>(kMaxSecretsPerOwner))
                return std::unexpected(vault_error(std::format("At most {} secrets.", kMaxSecretsPerOwner)));
            auto r = db_.insert("act_secrets", {{"id", ids::token_hex(8)}, {"scope", c->scope}, {"owner", c->owner}, {"name", c->name},
                                                {"blob", blob_v}, {"last4", last4(value)}, {"created", now}, {"updated", now},
                                                {"used", db::Value()}, {"short", is_short}});
            if (!r) return std::unexpected(r.error());
            kind = "secret.create";
        }
    }
    wipe_string(*blob);
    audit(actor.empty() ? owner : actor, kind, c->scope + ":" + c->name, is_short ? "too short to mask" : "");
    auto row = db_.one("SELECT name, scope, last4, created, updated, used, short FROM act_secrets WHERE scope=? AND owner=? AND name=?",
                       {c->scope, c->owner, c->name});
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::unexpected(vault_error("The secret could not be saved."));
    Json out = public_row(**row);
    if (is_short) out.set("warning", std::string(kShortWarning));
    return out;
}

Result<bool> Vault::remove(std::string_view scope, std::string_view owner, std::string_view name, std::string_view actor) {
    auto c = check(scope, owner, name);
    if (!c) return std::unexpected(c.error());
    auto r = db_.execute("DELETE FROM act_secrets WHERE scope=? AND owner=? AND name=?", {c->scope, c->owner, c->name});
    if (!r) return std::unexpected(r.error());
    if (r->rowcount > 0) audit(actor.empty() ? owner : actor, "secret.delete", c->scope + ":" + c->name);
    return r->rowcount > 0;
}

Result<bool> Vault::exists(std::string_view scope, std::string_view owner, std::string_view name) {
    auto c = check(scope, owner, name);
    if (!c) return std::unexpected(c.error());
    auto r = db_.one("SELECT 1 FROM act_secrets WHERE scope=? AND owner=? AND name=?", {c->scope, c->owner, c->name});
    if (!r) return std::unexpected(r.error());
    return r->has_value();
}

Result<Secret> Vault::get(std::string_view scope, std::string_view owner, std::string_view name, std::string_view actor,
                          std::string_view purpose) {
    auto c = check(scope, owner, name);
    if (!c) return std::unexpected(c.error());
    auto row = db_.one("SELECT id, blob FROM act_secrets WHERE scope=? AND owner=? AND name=?", {c->scope, c->owner, c->name});
    if (!row) return std::unexpected(row.error());
    if (!*row) return std::unexpected(vault_error(std::format("No secret named {}.", c->name)));
    const db::Value& b = (**row)["blob"];
    std::string blob;
    if (const auto* bl = b.as_blob()) blob.assign(bl->bytes.begin(), bl->bytes.end());
    else if (const auto* t = b.as_text()) blob = *t;
    auto value = decrypt(blob, aad(c->scope, c->owner, c->name));
    if (!value) return std::unexpected(value.error());
    (void)db_.execute("UPDATE act_secrets SET used=? WHERE id=?", {now_unix(), std::string((*row)->text_or("id", ""))});
    audit(actor.empty() ? owner : actor, "secret.use", c->scope + ":" + c->name, purpose);
    return Secret(c->name, std::move(*value));
}

Result<std::int64_t> Vault::delete_owner(std::string_view owner, std::string_view actor) {
    if (owner.empty() || owner == "*") return 0;
    auto r = db_.execute("DELETE FROM act_secrets WHERE scope='user' AND owner=?", {std::string(owner)});
    if (!r) return std::unexpected(r.error());
    if (r->rowcount > 0)
        audit(actor.empty() ? owner : actor, "secret.delete_all", std::format("user:{}", owner), std::format("{} secrets", r->rowcount));
    return r->rowcount;
}

}   // namespace astrala::feat_actions
