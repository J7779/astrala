// The licence feature (astrala/features/license.py): key configuration from the build file, the licence state
// (stored as in Python: data/astrala.lic, data/astrala.revoked, kv license.first_run / license.high_water /
// license.revocations), the routes /api/license*, the 402 gate and the seat check. Verification itself is the
// `license` foundation library (astrala::license); nothing here re-implements it.
#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/license/keys.hpp"
#include "astrala/license/license.hpp"
#include "astrala/license/state.hpp"

namespace astrala::appmgmt {

inline constexpr std::string_view kLicenseFile = "astrala.lic";          // FILE_NAME
inline constexpr std::string_view kRevokedFile = "astrala.revoked";      // REVOKED_NAME
inline constexpr std::size_t kLicenseMaxFile = 16 * 1024;                // MAX_FILE
inline constexpr double kLicenseCacheSeconds = 3.0;                     // CACHE_SECONDS
inline constexpr double kHighWaterWriteEvery = 600.0;                   // HW_WRITE_EVERY
inline constexpr std::int64_t kTrialDays = 14;                          // L.TRIAL_DAYS
inline constexpr std::int64_t kTrialSeats = 5;                          // L.TRIAL_SEATS
inline constexpr std::size_t kMaxBuildKeys = 16;                        // keys[:16]
inline constexpr std::size_t kLicensePostLimit = 1536 * 1024;           // svc._read_body(request, 1.5)

// Environment as the feature reads it (tests pass their own).
using EnvFn = std::function<std::optional<std::string>(std::string_view name)>;
[[nodiscard]] EnvFn process_env();

// L.build_config: keys / required / released from `<root>/astrala/license_keys.json`, or ASTRALA_LICENSE_KEYS_FILE
// when not bundled. A broken file or key is skipped and reported; a bundled build with an unreadable file stays
// required. In a bundled build a key file marked as throwaway developer keys (tools/dev_license.py) is refused.
struct KeyConfig {
    bool required = false;
    std::vector<license::PublicKey> keys;
    std::optional<std::int64_t> released;
    std::string source = "build";
    std::vector<std::string> errors;
};
[[nodiscard]] KeyConfig build_key_config(std::string_view root, const EnvFn& env);

// features/license.gate_allows: while unlicensed, may this request still pass?
[[nodiscard]] bool gate_allows(std::string_view method, std::string_view path);
// L.explain(code).
[[nodiscard]] std::string explain_code(std::string_view code);

class LicenseService {
public:
    // What evaluate() gave plus the Python-side display values.
    struct State {
        license::LicenseState lib;
        std::string state;                       // licensed | trial | trial_expired | expired | invalid | over_seats
        std::optional<license::License> license; // only when licensed / over_seats (Python: st.license)
        std::optional<std::string> reason;       // error code for invalid / expired
        std::optional<std::int64_t> trial_days_left;
        std::optional<double> trial_ends;
        std::optional<std::int64_t> seats;       // licence seats, or the trial's
        std::int64_t seats_in_use = 0;
        bool clock_rollback = false;
        double now = 0;                          // the time used (after rollback correction)
        bool required = false;
        [[nodiscard]] bool blocked() const noexcept {
            return required && (state == "trial_expired" || state == "expired" || state == "invalid");
        }
    };

    LicenseService(app::Services& svc, KeyConfig cfg, EnvFn env);

    [[nodiscard]] bool required() const noexcept { return cfg_.required; }
    [[nodiscard]] const KeyConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] std::string lic_path() const;
    [[nodiscard]] std::string rev_path() const;

    [[nodiscard]] State state(bool fresh = false);
    [[nodiscard]] bool blocked();
    [[nodiscard]] bool has(std::string_view feature);
    void invalidate();
    [[nodiscard]] std::string message(const State& st, bool admin) const;
    // view(principal): nullptr counts as admin (as Python's `principal is None`).
    [[nodiscard]] Json view(const app::Principal* principal);
    // Verify, then store. Errors: code = a licence error code (LicenseError) or "not_installed" (ValueError);
    // message = the text for people.
    [[nodiscard]] Result<Json> install(const Json& text);
    [[nodiscard]] bool remove();
    // Before an account is created or re-enabled in server mode; `admins` = active administrators.
    // Error code "license_seats", status 402.
    [[nodiscard]] Status check_new_seat(std::int64_t admins);
    // This Mac's machine code, or nullopt.
    [[nodiscard]] std::optional<std::string> this_machine_code();
    // The HTTP gate (nullopt = pass).
    [[nodiscard]] std::optional<app::JsonReply> gate(const app::Context& ctx);
    // The refusal text of the in-process choke points.
    [[nodiscard]] std::string refusal();

private:
    struct Revocations {
        std::int64_t issued = 0;
        std::vector<std::string> ids;
    };
    [[nodiscard]] std::optional<std::string> read_text(const std::string& path, std::size_t limit) const;
    [[nodiscard]] Status accept_revocations(const license::RevocationList& rev);
    [[nodiscard]] std::optional<Revocations> revocations();
    [[nodiscard]] std::int64_t seats_in_use();
    [[nodiscard]] std::optional<std::string> machine_uuid();
    [[nodiscard]] std::int64_t trial_days() const;

    app::Services& svc_;
    KeyConfig cfg_;
    EnvFn env_;
    std::recursive_mutex mutex_;   // guards everything below (Python's RLock)
    std::optional<std::pair<double, State>> cache_;
    double hw_written_ = 0;
    std::optional<std::string> revocation_error_;
    std::optional<std::optional<std::string>> machine_;   // cached hardware UUID lookup
};

}   // namespace astrala::appmgmt
