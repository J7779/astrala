// Python matched: astrala/features/license.py (LicenseService, gate_allows, LicenseGate, routes, check_new_seat,
// the in-process refusal text) and astrala/license.py (build_config, explain, machine_uuid, the BLOCKING_STATES and
// LicenseState display rules). Verification and evaluation: astrala::license (cpp/src/license).
#include "license_feature.hpp"

#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <set>

#include "astrala/app/errors.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "features.hpp"

namespace astrala::appmgmt {

using app::Context;
using app::HandlerResult;
using app::JsonReply;
using app::Reply;

namespace {

constexpr std::int64_t kDay = 86'400;
constexpr std::int64_t kMaxTime = 253'402'300'799;

bool blank(std::string_view s) noexcept {
    return std::ranges::all_of(s, [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; });
}

std::string_view strip_ws(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

std::string upper(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return out;
}

std::string date_of(std::int64_t ts) {
    return std::format("{:%Y-%m-%d}", std::chrono::sys_seconds{std::chrono::seconds{ts}});
}

Json opt_int(const std::optional<std::int64_t>& v) { return v ? Json(*v) : Json(); }
Json opt_str(const std::optional<std::string>& v) { return v ? Json(*v) : Json(); }

std::string type_error_name(const Error& e) {
    return e.code == "parse" ? "JSONDecodeError" : "OSError";
}

// .+ / [^/]+ style helpers for the gate patterns (no newline can occur in a decoded request path).
bool any_plus(std::string_view s) noexcept { return !s.empty(); }

}   // namespace

EnvFn process_env() {
    return [](std::string_view name) -> std::optional<std::string> {
        const std::string n(name);
        const char* v = std::getenv(n.c_str());   // NOLINT(concurrency-mt-unsafe): read-only after start
        if (v == nullptr) return std::nullopt;
        return std::string(v);
    };
}

KeyConfig build_key_config(std::string_view root, const EnvFn& env) {
    KeyConfig out;
    const bool bundled = env("ASTRALA_BUNDLED").value_or("") == "1";
    std::string path = std::string(root) + "/resources/license_keys.json";
    if (auto override_path = env("ASTRALA_LICENSE_KEYS_FILE"); override_path && !override_path->empty() && !bundled) {
        path = *override_path;
        out.source = "test override";
    }
    const std::string fname = std::filesystem::path(path).filename().string();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return out;
    auto text = fs::read_file(path, 1024 * 1024);
    if (!text) {
        out.errors.push_back(std::format("{}: OSError", fname));
        out.required = bundled;
        return out;
    }
    auto data = Json::parse(*text);
    if (!data) {
        out.errors.push_back(std::format("{}: {}", fname, type_error_name(data.error())));
        out.required = bundled;
        return out;
    }
    if (!data->is_object()) {
        out.errors.push_back(std::format("{}: not an object", fname));
        out.required = bundled;
        return out;
    }
    out.required = (*data)["required"].is_bool() && (*data)["required"].bool_or(false);
    const Json& rel = (*data)["released"];
    if (rel.is_int() && rel.int_or(-1) >= 0 && rel.int_or(-1) <= kMaxTime) out.released = rel.int_or(0);
    // Throwaway developer keys (tools/dev_license.py writes this marker) are never trusted in a bundled build.
    if (bundled && (*data)["_comment"].is_string() && (*data)["_comment"].str().find("THROWAWAY") != std::string::npos) {
        out.errors.push_back(std::format("{}: throwaway developer keys are refused in a bundled build", fname));
        out.required = true;
        return out;
    }
    const Json& keys = (*data)["keys"];
    if (!keys.is_null() && !keys.is_array() && !(keys.is_bool() && !keys.bool_or(true))) {
        out.errors.push_back("keys: not a list");
        return out;
    }
    for (std::size_t i = 0; i < keys.size() && i < kMaxBuildKeys; ++i) {
        const Json& k = keys[i];
        if (!k.is_object() || !k["public_key_pem"].is_string()) {
            out.errors.push_back(std::format("keys[{}]: ValueError: needs public_key_pem", i));
            continue;
        }
        const Json& ra = k["retired_after"];
        std::optional<std::int64_t> retired;
        if (!ra.is_null() && !(ra.is_int() && ra.int_or(0) == -1)) {
            if (!ra.is_int() || ra.is_bool() || ra.int_or(-1) < 0 || ra.int_or(-1) > kMaxTime) {
                out.errors.push_back(std::format("keys[{}]: ValueError: retired_after must be null or a unix time", i));
                continue;
            }
            retired = ra.int_or(0);
        }
        auto key = license::public_key_from_pem(k["public_key_pem"].str(), retired);
        if (!key) {
            out.errors.push_back(std::format("keys[{}]: ValueError: {}", i, key.error().message));
            continue;
        }
        if (k["key_id"].is_string() && k["key_id"].str() != key->key_id) {
            out.errors.push_back(std::format("keys[{}]: ValueError: key_id '{}' does not match the key ({})", i,
                                             k["key_id"].str(), key->key_id));
            continue;
        }
        out.keys.push_back(std::move(*key));
    }
    return out;
}

bool gate_allows(std::string_view method, std::string_view path) {
    // _BAD_PATH: //, /. or /.. segments, backslash, %
    if (path.find("//") != std::string_view::npos || path.find('\\') != std::string_view::npos ||
        path.find('%') != std::string_view::npos)
        return false;
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path[i] != '/' || i + 1 >= path.size() || path[i + 1] != '.') continue;
        std::size_t j = i + 2;
        if (j < path.size() && path[j] == '.') ++j;
        if (j == path.size() || path[j] == '/') return false;
    }
    if (!path.starts_with('/')) return false;
    const std::string_view p = path.substr(1);
    // _OPEN_ANY
    if (p == "login" || p == "api/license" || p == "api/license/machine" || p == "api/me" || p == "api/settings" ||
        p == "api/data/clear" || p == "api/appupdate")
        return true;
    for (const std::string_view pre : {"auth/", "api/appx/", "api/dataops/"})
        if (p.starts_with(pre) && any_plus(p.substr(pre.size()))) return true;
    for (const std::string_view pre : {"api/me/", "api/appupdate/", "api/admin/users/", "api/admin/invitations/"})
        if (p.starts_with(pre) && any_plus(p.substr(pre.size()))) return true;
    if (p == "api/admin/users" || p == "api/admin/invitations") return true;
    if (method != "GET" && method != "HEAD") return false;
    // _OPEN_READ
    if (p.empty() || p == "lock" || p == "sw.js" || p == "healthz" || p == "readyz" || p == "favicon.ico" ||
        p == "robots.txt" || p == "canvas/frame" || p == "canvas/katex.css")
        return true;
    if (p.starts_with("static/") && p.size() > 7) return true;
    if (p.starts_with("icons/") && p.size() > 6 && p.substr(6).find('/') == std::string_view::npos) return true;
    if (p.starts_with("api/") && p.size() > 4 && p[4] != '/' && !p.substr(4).starts_with("pub/")) return true;
    return false;
}

std::string explain_code(std::string_view code) {
    if (code == "malformed")
        return "This is not a valid Astrala licence. Copy the whole licence line (it starts with ASTRALA-LICENSE-1.) and try again.";
    if (code == "too_large") return "This text is too long to be an Astrala licence.";
    if (code == "unknown_key") return "This licence was not issued for this build of Astrala.";
    if (code == "bad_signature") return "This licence has been changed or damaged: its signature does not match.";
    if (code == "wrong_product") return "This licence is for a different product.";
    if (code == "not_yet_valid") return "This licence is not valid yet. Check the date and time on this Mac.";
    if (code == "expired") return "This licence has expired.";
    if (code == "wrong_machine") return "This licence is tied to a different Mac.";
    if (code == "revoked") return "This licence has been revoked. Contact the vendor.";
    if (code == "retired_key") return "This licence was signed with a key that has been retired. Ask the vendor for a new licence.";
    return "This licence cannot be used.";
}

// ------------------------------------------------------------------ service

LicenseService::LicenseService(app::Services& svc, KeyConfig cfg, EnvFn env)
    : svc_(svc), cfg_(std::move(cfg)), env_(std::move(env)) {}

std::string LicenseService::lic_path() const { return svc_.paths().data + "/" + std::string(kLicenseFile); }
std::string LicenseService::rev_path() const { return svc_.paths().data + "/" + std::string(kRevokedFile); }

std::int64_t LicenseService::trial_days() const {
    if (env_("ASTRALA_BUNDLED").value_or("") == "1") return kTrialDays;
    const auto raw = env_("ASTRALA_LICENSE_TRIAL_DAYS");   // tests only, never in a bundled app
    if (!raw) return kTrialDays;
    std::string_view s = *raw;
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    bool neg = false;
    if (!s.empty() && (s.front() == '-' || s.front() == '+')) {
        neg = s.front() == '-';
        s.remove_prefix(1);
    }
    if (s.empty() || s.size() > 9 || !std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; })) return kTrialDays;
    const std::int64_t v = std::stoll(std::string(s));
    return neg ? 0 : v;
}

std::optional<std::string> LicenseService::read_text(const std::string& path, std::size_t limit) const {
#if ASTRALA_WINDOWS
    // Same reading (links followed, a folder refused, at most limit + 1 bytes); a file other accounts may read gets the
    // private DACL (fs::set_mode 0600: this user and SYSTEM), as fchmod 0600 does.
    const std::filesystem::path p(path);
    HANDLE h = ::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h, &info) == FALSE || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        ::GetFileType(h) != FILE_TYPE_DISK) {
        ::CloseHandle(h);
        return std::nullopt;
    }
    std::string out;
    std::string buf(8192, '\0');
    while (out.size() <= limit) {
        DWORD n = 0;
        const auto want = static_cast<DWORD>(std::min(buf.size(), limit + 1 - out.size()));
        if (::ReadFile(h, buf.data(), want, &n, nullptr) == FALSE || n == 0) break;
        out.append(buf.data(), n);
    }
    ::CloseHandle(h);
    if (auto m = fs::get_mode(p); m && (*m & 077) != 0) (void)fs::set_mode(p, 0600);
    if (blank(out)) return std::nullopt;
    return out;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    fs::Fd f(fd);
    struct stat st {};
    if (::fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) return std::nullopt;
    std::string out;
    std::string buf(8192, '\0');
    while (out.size() <= limit) {
        const ssize_t n = ::read(fd, buf.data(), std::min(buf.size(), limit + 1 - out.size()));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    if ((st.st_mode & 077) != 0) (void)::fchmod(fd, 0600);   // a dropped-in file: keep it private to this account
    if (blank(out)) return std::nullopt;
    return out;
#endif
}

Status LicenseService::accept_revocations(const license::RevocationList& rev) {
    auto stored = db::kv_get(svc_.db(), "license.revocations");
    std::set<std::string> ids;
    for (const auto& e : rev.revoked) ids.insert(e.id);
    if (stored && stored->is_object() && (*stored)["issued"].is_int() && !(*stored)["issued"].is_bool()) {
        const std::int64_t prev = (*stored)["issued"].int_or(0);
        if (rev.issued < prev) return fail("older_list", "This revocation list is older than the one already installed.");
        if (rev.issued == prev) {
            const Json& old = (*stored)["ids"];
            for (std::size_t i = 0; i < old.size(); ++i)
                if (old[i].is_string()) ids.insert(old[i].str());
        }
    }
    Json list = Json::array();
    for (const auto& id : ids) list.push_back(Json(id));
    return db::kv_set(svc_.db(), "license.revocations", Json::object({{"issued", Json(rev.issued)}, {"ids", std::move(list)}}));
}

std::optional<LicenseService::Revocations> LicenseService::revocations() {
    revocation_error_.reset();
    if (auto text = read_text(rev_path(), license::kMaxRevocationBytes + 1024)) {
        auto rev = license::parse_and_verify_revocations(*text, cfg_.keys);
        if (!rev) {
            revocation_error_ = rev.error().code;
        } else if (auto st = accept_revocations(*rev); !st) {
            revocation_error_ = st.error().code == "older_list" ? "older_list_ignored" : st.error().code;
        }
    }
    auto stored = db::kv_get(svc_.db(), "license.revocations");
    if (!stored || !stored->is_object() || !(*stored)["ids"].is_array()) return std::nullopt;
    Revocations r;
    r.issued = (*stored)["issued"].int_or(0);
    const Json& ids = (*stored)["ids"];
    for (std::size_t i = 0; i < ids.size(); ++i)
        if (ids[i].is_string()) r.ids.push_back(ids[i].str());
    return r;
}

std::int64_t LicenseService::seats_in_use() {
    if (!svc_.config().is_server()) return 1;
    auto row = svc_.db().one("SELECT COUNT(*) AS n FROM users WHERE disabled=0 AND email IS NOT NULL");
    if (!row || !*row) return 0;
    return (**row)["n"].as_int().value_or(0);
}

std::optional<std::string> LicenseService::machine_uuid() {
    if (auto fake = env_("ASTRALA_LICENSE_MACHINE_UUID"); fake && !fake->empty() && env_("ASTRALA_BUNDLED").value_or("") != "1")
        return upper(strip_ws(*fake));
    std::lock_guard lock(mutex_);
    if (!machine_) {
        auto u = proc::hardware_uuid();
        machine_ = u ? std::optional<std::string>(upper(*u)) : std::nullopt;
    }
    return *machine_;
}

std::optional<std::string> LicenseService::this_machine_code() {
    const auto u = machine_uuid();
    if (!u) return std::nullopt;
    auto code = license::machine_fingerprint(*u);
    if (!code) return std::nullopt;
    return *code;
}

void LicenseService::invalidate() {
    std::lock_guard lock(mutex_);
    cache_.reset();
}

LicenseService::State LicenseService::state(bool fresh) {
    std::lock_guard lock(mutex_);
    const double now = svc_.clock().now();
    if (!fresh && cache_ && now - cache_->first < kLicenseCacheSeconds) return cache_->second;
    auto& db = svc_.db();
    auto first_j = db::kv_get(db, "license.first_run");
    auto hw_j = db::kv_get(db, "license.high_water");
    std::optional<double> first, hw;
    if (first_j && first_j->is_number() && !first_j->is_bool()) first = first_j->double_or(0);
    if (hw_j && hw_j->is_number() && !hw_j->is_bool()) hw = hw_j->double_or(0);
    const auto text = read_text(lic_path(), kLicenseMaxFile);
    const auto rev = revocations();
    license::RevocationList revlist;
    if (rev) {
        revlist.issued = rev->issued;
        for (const auto& id : rev->ids) revlist.revoked.push_back(license::RevocationEntry{id, "", 0});
    }
    const std::int64_t days = trial_days();
    const std::int64_t in_use = seats_in_use();
    const std::optional<std::string> machine = text ? machine_uuid() : std::nullopt;

    license::StateInput in;
    if (text) in.license_text = std::string_view(*text);
    in.keys = cfg_.keys;
    in.revoked = rev ? &revlist : nullptr;
    in.now = static_cast<std::int64_t>(std::floor(now));
    if (first) in.first_run = static_cast<std::int64_t>(std::floor(*first));
    in.high_water = hw ? static_cast<std::int64_t>(std::floor(*hw)) : 0;
    in.machine_uuid = machine ? std::string_view(*machine) : std::string_view();
    in.app_release_time = cfg_.released.value_or(0);
    in.trial_seconds = days * kDay;
    in.trial_seats = kTrialSeats;
    in.seats_in_use = in_use;
    State st;
    st.lib = license::evaluate(in);
    st.required = cfg_.required;
    st.state = std::string(license::status_name(st.lib.status));
    st.seats_in_use = in_use;
    st.clock_rollback = st.lib.clock_rollback;
    // Python-side floats: first run, the time used, the high-water mark.
    const double first_f = first.value_or(now);
    const double floor_f = std::max(hw.value_or(0), first_f);
    const double t = st.clock_rollback ? floor_f : now;
    const double hw_new = std::max({hw.value_or(0), now, t});
    st.now = t;
    if (text && !blank(*text)) {
        if (st.lib.status == license::Status::licensed || st.lib.status == license::Status::over_seats) {
            auto v = license::parse_and_verify(*text, cfg_.keys, st.lib.effective_now, in.machine_uuid,
                                               in.app_release_time, in.revoked);
            if (v) {
                st.license = v->license;
                {   // order-preserving dedup (Python list(dict.fromkeys(...)))
                    std::vector<std::string> seen;
                    for (auto& f : st.license->features)
                        if (std::ranges::find(seen, f) == seen.end()) seen.push_back(f);
                    st.license->features = std::move(seen);
                }
                st.seats = v->license.seats;
            }
        } else {
            st.reason = std::string(license::code_name(st.lib.reason));
        }
    } else {
        st.trial_ends = first_f + static_cast<double>(std::max<std::int64_t>(0, days) * kDay);
        st.seats = kTrialSeats;
        st.trial_days_left = st.lib.status == license::Status::trial_expired ? 0 : st.lib.trial_days_left;
    }
    if (!first) (void)db::kv_set(db, "license.first_run", Json(first_f));
    if (!hw || (hw_new > *hw && now - hw_written_ > kHighWaterWriteEvery)) {
        (void)db::kv_set(db, "license.high_water", Json(hw_new));
        hw_written_ = now;
    }
    cache_ = std::pair<double, State>{now, st};
    return st;
}

bool LicenseService::blocked() { return cfg_.required && state().blocked(); }

bool LicenseService::has(std::string_view feature) {
    if (!cfg_.required) return true;
    const State st = state();
    return st.license && (st.state == "licensed" || st.state == "over_seats") && st.license->has_feature(feature);
}

std::string LicenseService::message(const State& st, bool admin) const {
    if (!cfg_.required) return "Licensing is not enforced in this build.";
    const bool blocking = st.state == "trial_expired" || st.state == "expired" || st.state == "invalid";
    if (blocking && !admin) return "Astrala is not licensed on this server. Ask your administrator to install a licence.";
    if (st.state == "licensed") {
        std::string ed = st.license ? std::string(license::edition_name(st.license->edition)) : std::string();
        if (!ed.empty() && ed[0] >= 'a' && ed[0] <= 'z') ed[0] = static_cast<char>(ed[0] - 'a' + 'A');
        return std::format("Licensed: {} edition.", ed);
    }
    if (st.state == "over_seats") {
        const std::int64_t n = st.seats.value_or(0);
        return std::format("{} {} account{}; {} are in use. Existing accounts keep working, but no account can be added or "
                           "re-enabled.",
                           st.license ? "This licence allows" : "The trial allows", n, n != 1 ? "s" : "", st.seats_in_use);
    }
    if (st.state == "trial") {
        const std::int64_t d = st.trial_days_left.value_or(0);
        return std::format("Trial: {} day{} left.", d, d != 1 ? "s" : "");
    }
    if (st.state == "trial_expired") return "The trial has ended. Install a licence to keep using Astrala.";
    if (st.state == "expired") return "Your licence has expired. Install a renewed licence to keep using Astrala.";
    return explain_code(st.reason.value_or(""));
}

Json LicenseService::view(const app::Principal* principal) {
    const State st = state();
    const bool admin = principal == nullptr || principal->is_admin();
    const std::string msg = message(st, admin);
    Json out = Json::object({{"required", Json(cfg_.required)},
                             {"state", Json(st.state)},
                             {"licensed", Json(st.state == "licensed" || st.state == "over_seats")},
                             {"edition", st.license ? Json(license::edition_name(st.license->edition)) : Json()},
                             {"blocked", Json(st.blocked())},
                             {"message", Json(msg)},
                             {"admin", Json(admin)}});
    if (!admin) return out;
    const auto& lic = st.license;
    Json banners = Json::array();
    auto banner = [&](std::string_view kind, std::string text) {
        banners.push_back(Json::object({{"kind", Json(kind)}, {"text", Json(std::move(text))}}));
    };
    if (cfg_.required) {
        if (st.state == "trial") banner("info", msg);
        if (st.blocked()) banner("error", msg);
        if (st.state == "over_seats") banner("warn", msg);
        if (lic && cfg_.released && lic->updates_until && *cfg_.released > *lic->updates_until)
            banner("warn", std::format("This version of Astrala was released after your licence's updates ended ({}). It keeps "
                                       "working; renew to stay covered for new versions.",
                                       date_of(*lic->updates_until)));
        if (st.clock_rollback)
            banner("warn", "This Mac's clock is set earlier than a date Astrala has already seen; the licence is checked "
                           "against the later date.");
    }
    const std::optional<std::string> here = (lic && lic->machine) ? this_machine_code() : std::nullopt;
    std::error_code ec;
    Json errors = Json::array();
    for (const auto& e : cfg_.errors) errors.push_back(Json(e));
    out.set("installed", Json(std::filesystem::exists(lic_path(), ec)));
    out.set("source", Json(cfg_.source));
    out.set("keys", Json(static_cast<std::int64_t>(cfg_.keys.size())));
    out.set("config_errors", std::move(errors));
    out.set("reason", opt_str(st.reason));
    out.set("reason_message", st.reason ? Json(explain_code(*st.reason)) : Json());
    out.set("trial_days_left", opt_int(st.trial_days_left));
    out.set("trial_ends", st.trial_ends ? Json(*st.trial_ends) : Json());
    out.set("clock_rollback", Json(st.clock_rollback));
    out.set("seats_used", Json(st.seats_in_use));
    out.set("seats", opt_int(st.seats));
    out.set("server_mode", Json(svc_.config().is_server()));
    out.set("banners", std::move(banners));
    out.set("revocation_error", opt_str(revocation_error_));
    if (!lic) {
        out.set("license", Json());
    } else {
        Json features = Json::array();
        for (const auto& f : lic->features) features.push_back(Json(f));
        const bool covered = !(cfg_.released && lic->updates_until && *cfg_.released > *lic->updates_until);
        Json machine_ok;
        if (lic->machine) machine_ok = Json(here.has_value() && crypto::constant_time_equal(*here, *lic->machine));
        out.set("license", Json::object({
            {"id", Json(lic->id)},
            {"customer", Json::object({{"name", Json(lic->customer.name)}, {"email", opt_str(lic->customer.email)},
                                       {"company", opt_str(lic->customer.company)}})},
            {"edition", Json(license::edition_name(lic->edition))},
            {"seats", Json(lic->seats)},
            {"features", std::move(features)},
            {"issued", Json(lic->issued)},
            {"not_before", Json(lic->not_before)},
            {"expires", opt_int(lic->expires)},
            {"updates_until", opt_int(lic->updates_until)},
            {"updates_covered", Json(covered)},
            {"trial", Json(lic->trial)},
            {"note", opt_str(lic->note)},
            {"machine_bound", Json(lic->machine.has_value())},
            {"machine_ok", std::move(machine_ok)},
        }));
    }
    return out;
}

Result<Json> LicenseService::install(const Json& text_json) {
    if (!text_json.is_string() || blank(text_json.str())) return fail("not_installed", "Paste a licence first.", 400);
    const std::string text(strip_ws(text_json.str()));
    if (cfg_.keys.empty())
        return fail("not_installed",
                    "This build of Astrala has no licence keys, so it cannot check a licence. Licensing is not enforced in "
                    "this build.",
                    400);
    std::lock_guard lock(mutex_);
    if (text.starts_with(license::kRevokedPrefix)) {
        auto rev = license::parse_and_verify_revocations(text, cfg_.keys);
        if (!rev) return fail(rev.error().code, explain_code(rev.error().code), 400);
        (void)revocations();   // take in a newer dropped-in file first
        if (auto st = accept_revocations(*rev); !st) {
            if (st.error().code == "older_list") return fail("not_installed", st.error().message, 400);
            return std::unexpected(st.error());
        }
        if (auto st = fs::write_file_atomic(rev_path(), text + "\n", 0600); !st) return std::unexpected(st.error());
        invalidate();
        auto stored = db::kv_get(svc_.db(), "license.revocations");
        const std::int64_t count = stored ? static_cast<std::int64_t>((*stored)["ids"].size()) : 0;
        return Json::object({{"kind", Json("revocations")}, {"count", Json(count)}});
    }
    const State st = state(true);
    const auto rev = revocations();
    license::RevocationList revlist;
    if (rev)
        for (const auto& id : rev->ids) revlist.revoked.push_back(license::RevocationEntry{id, "", 0});
    const auto machine = machine_uuid();
    auto ok = license::parse_and_verify(text, cfg_.keys, st.lib.effective_now, machine.value_or(""),
                                        cfg_.released.value_or(0), rev ? &revlist : nullptr);
    if (!ok) return fail(ok.error().code, explain_code(ok.error().code), 400);
    if (auto w = fs::write_file_atomic(lic_path(), text + "\n", 0600); !w) return std::unexpected(w.error());
    invalidate();
    svc_.log().write(app::LogLevel::info, "astrala.license", "licence installed");
    return Json::object({{"kind", Json("license")}});
}

bool LicenseService::remove() {
    std::lock_guard lock(mutex_);
    std::error_code ec;
    const bool found = std::filesystem::remove(lic_path(), ec);
    invalidate();
    return found;
}

Status LicenseService::check_new_seat(std::int64_t admins) {
    if (!cfg_.required || !svc_.config().is_server()) return {};
    const State st = state(true);
    if (st.blocked()) {
        if (admins == 0) return {};   // recovery: the first / only administrator can always be set up
        return fail("license_seats", "Astrala is not licensed, so no account can be added.", 402);
    }
    if (st.seats && st.seats_in_use + 1 > *st.seats) {
        const std::int64_t limit = *st.seats;
        return fail("license_seats",
                    std::format("{} {} account{} and {} are in use. Disable an account or get a licence with more seats.",
                                st.license ? "Your licence allows" : "The trial allows", limit, limit != 1 ? "s" : "",
                                st.seats_in_use),
                    402);
    }
    return {};
}

std::string LicenseService::refusal() { return "Astrala is not licensed: " + message(state(), true); }

std::optional<JsonReply> LicenseService::gate(const Context& ctx) {
    if (!cfg_.required) return std::nullopt;
    const auto upgrade = ctx.header("upgrade");
    const bool websocket = upgrade && upgrade->size() == 9 &&
                           std::ranges::equal(*upgrade, std::string_view("websocket"), [](char a, char b) {
                               return (a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a) == b;
                           });
    if (!websocket && gate_allows(ctx.method(), ctx.path())) return std::nullopt;
    if (!blocked()) return std::nullopt;
    const app::Principal* p = ctx.principal();
    if (p != nullptr && p->role == app::Role::public_) p = nullptr;   // the pipeline's "nobody"
    const State st = state();
    Json view = p != nullptr ? this->view(p)
                             : Json::object({{"required", Json(true)}, {"state", Json(st.state)}, {"licensed", Json(false)},
                                             {"blocked", Json(true)}});
    const std::string msg = message(st, p != nullptr && p->is_admin());
    return JsonReply{Json::object({{"detail", Json(msg)}, {"error", Json(msg)}, {"license", std::move(view)}}), 402,
                     {{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}, {"X-Astrala-License", st.state}}};
}

// ------------------------------------------------------------------ routes

Status install_license_routes(app::Routes& routes, std::shared_ptr<LicenseService> service) {
    auto is_admin = [](const Context& ctx) { return ctx.me().is_admin(); };
    if (auto st = routes.get("/api/license", [service](Context& ctx) -> HandlerResult {
            return Reply(JsonReply{service->view(&ctx.me()), 200, {}});
        }); !st) return st;
    if (auto st = routes.post("/api/license", [service, is_admin](Context& ctx) -> HandlerResult {
            if (!is_admin(ctx)) return std::unexpected(app::http_error(403, "Only an administrator can install a licence."));
            auto raw = ctx.bytes(kLicensePostLimit);
            if (!raw) {
                if (raw.error().status == 413) return std::unexpected(app::http_error(413, "Too large: the limit is 1.5 MB."));
                return std::unexpected(raw.error());
            }
            auto body = Json::parse(raw->empty() ? std::string_view("{}") : std::string_view(*raw));
            if (!body) return std::unexpected(app::http_error(400, "Send JSON: {\"text\": \"ASTRALA-LICENSE-1....\"}"));
            const Json text = body->is_object() ? (*body)["text"] : Json();
            auto result = service->install(text);
            if (!result) {
                const Error& e = result.error();
                if (e.status != 400) return std::unexpected(app::to_http_error(e));
                return Reply(JsonReply{Json::object({{"detail", Json(e.message)}, {"code", Json(e.code)}}), 400, {}});
            }
            Json out = service->view(&ctx.me());
            for (const auto& [k, v] : result->members()) out.set(k, v);
            return Reply(JsonReply{std::move(out), 200, {}});
        }, app::RouteOptions{.max_body = kLicensePostLimit + 1}); !st) return st;
    if (auto st = routes.del("/api/license", [service, is_admin](Context& ctx) -> HandlerResult {
            if (!is_admin(ctx)) return std::unexpected(app::http_error(403, "Only an administrator can remove the licence."));
            const bool removed = service->remove();
            Json out = Json::object({{"removed", Json(removed)}});
            for (const auto& [k, v] : service->view(&ctx.me()).members()) out.set(k, v);
            return Reply(JsonReply{std::move(out), 200, {}});
        }); !st) return st;
    return routes.get("/api/license/machine", [service, is_admin](Context& ctx) -> HandlerResult {
        if (!is_admin(ctx)) return std::unexpected(app::http_error(403, "Only an administrator can see the machine code."));
        const auto code = service->this_machine_code();
        return Reply(JsonReply{Json::object({{"machine_code", opt_str(code)}, {"available", Json(code.has_value())}}), 200, {}});
    });
}

}   // namespace astrala::appmgmt
