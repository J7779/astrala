// The app's licence state evaluator and the state-file seal. No Python counterpart yet (the Python app's licence
// integration is written from the same contract, docs/LICENSING.md).
#include "astrala/license/state.hpp"

#include <algorithm>
#include <format>
#include <numeric>

#include "astrala/base/saturating.hpp"
#include "astrala/license/codec.hpp"

namespace astrala::license {
namespace {

constexpr std::string_view kSealTag = "\nastrala-state-hmac-v1:";
constexpr std::string_view kSealKeyPrefix = "astrala-state-key-v1:";
constexpr std::size_t kMaxStateBytes = 64 * 1024;

bool blank(std::string_view s) noexcept {
    return std::ranges::all_of(s, [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; });
}

void fill_display(LicenseState& st, const License& lic) {
    st.edition = std::string(edition_name(lic.edition));
    st.customer_name = lic.customer.name;
    st.features = lic.features;
    st.expires = lic.expires;
    st.trial_license = lic.trial;
    st.license_id = lic.id;
    st.seats = lic.seats;
}

Digest seal_key(std::string_view machine_uuid) {
    std::string upper(kSealKeyPrefix);
    for (const char c : machine_uuid) upper.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c);
    return sha256(as_bytes(upper));
}

}   // namespace

std::string_view status_name(Status status) noexcept {
    switch (status) {
        case Status::licensed: return "licensed";
        case Status::trial: return "trial";
        case Status::trial_expired: return "trial_expired";
        case Status::expired: return "expired";
        case Status::invalid: return "invalid";
        case Status::over_seats: return "over_seats";
    }
    return "invalid";
}

LicenseState evaluate(const StateInput& in) {
    LicenseState st;
    st.first_run = in.first_run.value_or(in.now);
    // Clock rollback: the floor is the largest time we know has passed.
    const std::int64_t floor = std::max(in.high_water, st.first_run);
    if (in.now < floor && floor - in.now > kRollbackTolerance) {
        st.effective_now = floor;
        st.clock_rollback = true;
    } else {
        st.effective_now = in.now;
    }
    st.new_high_water = std::max({in.high_water, in.now, st.effective_now});

    if (in.license_text && !blank(*in.license_text)) {
        const Outcome o = verify_license(
            VerifyInput{*in.license_text, in.keys, st.effective_now, in.machine_uuid, in.app_release_time, in.revoked});
        if (o.license) fill_display(st, *o.license);
        st.reason = o.code;
        if (o.code == Code::ok || o.code == Code::updates_ended) {
            st.reason = Code::ok;
            st.updates_covered = o.updates_covered;
            st.status = in.seats_in_use > o.license->seats ? Status::over_seats : Status::licensed;
        } else if (o.code == Code::expired) {
            st.status = Status::expired;
            st.updates_covered = o.updates_covered;
        } else {
            st.status = Status::invalid;
            st.updates_covered = false;
        }
        return st;
    }

    // Built-in trial.
    st.seats = in.trial_seats;
    st.updates_covered = true;
    const std::int64_t trial_seconds = std::max<std::int64_t>(in.trial_seconds, 0);
    const std::int64_t end = astrala::sat::add(st.first_run, trial_seconds);
    if (st.effective_now >= end) {
        st.status = Status::trial_expired;
        return st;
    }
    const std::int64_t left = end - std::max(st.effective_now, st.first_run);
    st.trial_days_left = (left + kDay - 1) / kDay;
    st.status = in.seats_in_use > in.trial_seats ? Status::over_seats : Status::trial;
    return st;
}

std::string seal_state(std::string_view payload, std::string_view machine_uuid) {
    const Digest key = seal_key(machine_uuid);
    const Digest mac = hmac_sha256(key, as_bytes(payload));
    return std::format("{}{}{}", payload, kSealTag, hex_lower(mac));
}

Result<std::string> open_state(std::string_view sealed, std::string_view machine_uuid) {
    if (sealed.size() > kMaxStateBytes) return fail("tampered", "state file too large");
    const auto at = sealed.rfind(kSealTag);
    if (at == std::string_view::npos) return fail("tampered", "state file has no seal");
    const std::string_view payload = sealed.substr(0, at);
    std::string_view mac_hex = sealed.substr(at + kSealTag.size());
    while (!mac_hex.empty() && (mac_hex.back() == '\n' || mac_hex.back() == '\r')) mac_hex.remove_suffix(1);
    const Digest key = seal_key(machine_uuid);
    const std::string expect = hex_lower(hmac_sha256(key, as_bytes(payload)));
    if (!equal_constant_time(as_bytes(expect), as_bytes(mac_hex))) return fail("tampered", "state file seal mismatch");
    return std::string(payload);
}

}   // namespace astrala::license
