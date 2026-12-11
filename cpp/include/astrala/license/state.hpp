// The app's licence state: a pure function of its inputs (the caller stores first-run time, the time high-water mark
// and the installed licence; this code does no I/O).
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/license/license.hpp"

namespace astrala::license {

#ifndef ASTRALA_TRIAL_DAYS
#define ASTRALA_TRIAL_DAYS 14
#endif
inline constexpr std::int64_t kDay = 86'400;
inline constexpr std::int64_t kTrialDays = ASTRALA_TRIAL_DAYS;            // build-time constant
inline constexpr std::int64_t kRollbackTolerance = 48 * 3'600;            // clock may go back this much unflagged
inline constexpr std::int64_t kDefaultTrialSeats = 5;                     // accounts allowed while in trial

enum class Status { licensed, trial, trial_expired, expired, invalid, over_seats };
[[nodiscard]] std::string_view status_name(Status status) noexcept;

struct StateInput {
    std::optional<std::string_view> license_text;     // installed licence, nullopt / blank = none
    std::span<const PublicKey> keys;
    const RevocationList* revoked = nullptr;          // already verified
    std::int64_t now = 0;                             // the system clock, unix seconds
    std::optional<std::int64_t> first_run;            // stored first-run time; nullopt = this is the first run
    std::int64_t high_water = 0;                      // stored largest time seen (0 = none)
    std::string_view machine_uuid;
    std::int64_t app_release_time = 0;
    std::int64_t trial_seconds = kTrialDays * kDay;
    std::int64_t trial_seats = kDefaultTrialSeats;
    std::int64_t seats_in_use = 0;                    // accounts in server mode (1 in single-user mode)
};

struct LicenseState {
    Status status = Status::invalid;
    Code reason = Code::ok;                           // for invalid / expired: why
    std::int64_t trial_days_left = 0;                 // trial: whole days left, rounded up (>= 1)
    std::int64_t effective_now = 0;                   // the time used (high-water mark after a rollback)
    bool clock_rollback = false;                      // now was more than 48 h before the high-water mark
    std::int64_t new_high_water = 0;                  // the caller stores this
    std::int64_t first_run = 0;                       // the caller stores this (unchanged once set)
    bool updates_covered = true;                      // false: licence valid, app newer than updates_until
    std::int64_t seats = 0;                           // allowed accounts (licence or trial)
    // For display (set whenever a licence's signature verified, also when expired / over seats).
    std::string edition;
    std::string customer_name;
    std::vector<std::string> features;
    std::optional<std::int64_t> expires;
    bool trial_license = false;
    std::string license_id;
};

// Evaluates the licence state. Rules (docs/LICENSING.md "App state"):
//  - floor = max(high_water, first_run); if now < floor - 48 h the clock went back: effective_now = floor and
//    clock_rollback is set; otherwise effective_now = now. new_high_water = max(high_water, now, effective_now).
//  - a licence is present: verified at effective_now; failure -> expired (Code::expired) or invalid(reason);
//    success -> over_seats if seats_in_use > seats, else licensed (updates_covered says whether this version is
//    covered).
//  - no licence: trial for trial_seconds from first_run (first_run = now when absent); trial_expired after;
//    over_seats if seats_in_use > trial_seats.
[[nodiscard]] LicenseState evaluate(const StateInput& input);

// Tamper-evidence for the state file (first-run time, high-water mark): HMAC-SHA-256 under a key derived from
// the machine's hardware UUID. THIS IS OBFUSCATION, NOT SECURITY: the UUID is readable by any local program and the
// key derivation is in the binary; it only stops casual editing of the file.
[[nodiscard]] std::string seal_state(std::string_view payload, std::string_view machine_uuid);
// Returns the payload if the seal matches (constant-time compare), else an error "tampered".
[[nodiscard]] Result<std::string> open_state(std::string_view sealed, std::string_view machine_uuid);

}   // namespace astrala::license
