#include "astrala/license/state.hpp"
#include "signer.hpp"
#include "test.hpp"

using namespace astrala::license;
using namespace astrala::license::testing;

namespace {

constexpr std::string_view kUuid = "0F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0";
constexpr std::int64_t kH = 3600;

struct Row {
    std::string_view name;
    int licence;                       // 0 none, 1 valid, 2 expired-by-date, 3 garbage, 4 updates ended, 5 trial lic
    std::optional<std::int64_t> first_run;
    std::int64_t high_water;
    std::int64_t now;
    std::int64_t seats_in_use;
    Status want;
    std::int64_t want_days = -1;       // -1 = do not check
    bool want_rollback = false;
    bool want_updates = true;
    Code want_reason = Code::ok;
};

}   // namespace

TEST(state_table) {
    const TestKey a = key_a();
    const std::vector<PublicKey> keys{a.pub};
    License lic = sample_license(a.pub.key_id);            // valid kT0 .. kT0+365d, 5 seats
    const std::string valid = sign_license(a, lic);
    License ended = lic;
    ended.updates_until = kT0 + 10;
    const std::string updates_ended = sign_license(a, ended);
    License trial = lic;
    trial.trial = true;
    trial.expires = kT0 + 30 * kDay;
    const std::string trial_lic = sign_license(a, trial);
    const std::int64_t year = 365 * kDay;
    const std::int64_t T = kT0 + 100;

    const std::vector<Row> rows = {
        {"first run, no licence", 0, std::nullopt, 0, T, 1, Status::trial, 14},
        {"trial day 1", 0, T - kDay, T - kDay, T, 1, Status::trial, 13},
        {"trial last second", 0, T - 14 * kDay + 1, T, T, 1, Status::trial, 1},
        {"trial expired exactly", 0, T - 14 * kDay, T, T, 1, Status::trial_expired, 0},
        {"trial expired long ago", 0, T - 100 * kDay, T, T, 1, Status::trial_expired},
        {"trial over seats", 0, T, T, T, 6, Status::over_seats},
        {"trial at seat limit", 0, T, T, T, 5, Status::trial},
        {"rollback within 48h not flagged", 0, T - kDay, T, T - 47 * kH, 1, Status::trial, -1, false},
        {"rollback beyond 48h uses high water", 0, T - 13 * kDay, T, T - 30 * kDay, 1, Status::trial, 1, true},
        {"rollback cannot revive expired trial", 0, T - 15 * kDay, T, T - 15 * kDay, 1, Status::trial_expired, -1,
         true},
        {"first_run in future counts as floor", 0, T + 10 * kDay, 0, T, 1, Status::trial, 14, true},
        {"licensed", 1, T - kDay, T, T, 1, Status::licensed},
        {"licensed at seat limit", 1, T, T, T, 5, Status::licensed},
        {"licensed over seats", 1, T, T, T, 6, Status::over_seats},
        {"licence expired", 2, T, T, kT0 + year + 5, 1, Status::expired, -1, false, true, Code::expired},
        {"rollback cannot revive expired licence", 2, T, kT0 + year + 5, kT0 + 100, 1, Status::expired, -1, true,
         true, Code::expired},
        {"licence not yet valid", 1, kT0 - 10 * kDay, 0, kT0 - 5 * kDay, 1, Status::invalid, -1, false, false,
         Code::not_yet_valid},
        {"garbage licence", 3, T, T, T, 1, Status::invalid, -1, false, false, Code::malformed},
        {"updates ended", 4, T, T, T, 1, Status::licensed, -1, false, false},
        {"trial licence", 5, T, T, T, 1, Status::licensed},
        {"trial licence expired", 5, T, T, kT0 + 31 * kDay, 1, Status::expired, -1, false, true, Code::expired},
    };
    for (const auto& row : rows) {
        StateInput in;
        std::string_view text;
        switch (row.licence) {
            case 1: case 2: text = valid; break;
            case 3: text = "ASTRALA-LICENSE-1.junk.junk"; break;
            case 4: text = updates_ended; break;
            case 5: text = trial_lic; break;
            default: break;
        }
        if (row.licence != 0) in.license_text = text;
        in.keys = keys;
        in.now = row.now;
        in.first_run = row.first_run;
        in.high_water = row.high_water;
        in.machine_uuid = kUuid;
        in.app_release_time = kT0 + 50;
        in.seats_in_use = row.seats_in_use;
        const LicenseState st = evaluate(in);
        const bool ok = st.status == row.want && (row.want_days < 0 || st.trial_days_left == row.want_days) &&
                        st.clock_rollback == row.want_rollback && st.updates_covered == row.want_updates &&
                        st.reason == row.want_reason;
        if (!ok) {
            std::fputs(std::format("  row '{}': status {} days {} rollback {} updates {} reason {}\n", row.name,
                                   status_name(st.status), st.trial_days_left, st.clock_rollback,
                                   st.updates_covered, code_name(st.reason))
                           .c_str(),
                       stderr);
        }
        CHECK(ok);
        CHECK(st.new_high_water >= row.high_water);
        CHECK(st.new_high_water >= row.now);
    }
}

TEST(state_display_fields) {
    const TestKey a = key_a();
    const std::vector<PublicKey> keys{a.pub};
    const std::string text = sign_license(a, sample_license(a.pub.key_id));
    StateInput in;
    in.license_text = text;
    in.keys = keys;
    in.now = kT0 + 100;
    in.seats_in_use = 1;
    const auto st = evaluate(in);
    CHECK(st.status == Status::licensed);
    CHECK_EQ(st.edition, std::string("team"));
    CHECK_EQ(st.customer_name, std::string("Example Customer"));
    CHECK_EQ(st.features.size(), std::size_t{2});
    CHECK_EQ(st.seats, std::int64_t{5});
    CHECK_EQ(st.first_run, kT0 + 100);
    // Blank licence text counts as none.
    in.license_text = "  \n";
    CHECK(evaluate(in).status == Status::trial);
    // Revoked licence -> invalid(revoked) and still shows the customer.
    RevocationList rev;
    rev.revoked.push_back({"3f1c2b4e-5d6a-4b7c-8d9e-0f1a2b3c4d5e", "refund", kT0});
    in.license_text = text;
    in.revoked = &rev;
    const auto st2 = evaluate(in);
    CHECK(st2.status == Status::invalid);
    CHECK(st2.reason == Code::revoked);
    CHECK_EQ(st2.customer_name, std::string("Example Customer"));
}

TEST(state_seal) {
    const std::string sealed = seal_state("{\"first_run\":1}", kUuid);
    CHECK_EQ(open_state(sealed, kUuid).value_or("x"), std::string("{\"first_run\":1}"));
    CHECK_EQ(open_state(sealed + "\n", kUuid).value_or("x"), std::string("{\"first_run\":1}"));
    CHECK(open_state(sealed, "0f1e2d3c-4b5a-6978-8796-a5b4c3d2e1f0").has_value());   // case-insensitive
    std::string edited = sealed;
    edited[14] = '2';
    CHECK(!open_state(edited, kUuid));
    CHECK(!open_state(sealed, "1F1E2D3C-4B5A-6978-8796-A5B4C3D2E1F0"));
    CHECK(!open_state("no seal", kUuid));
}
