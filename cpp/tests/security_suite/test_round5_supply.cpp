// Port of tests/security/test_round5_supply.py (X4): round-5 security review, area `supply` (install, download,
// unpack, restore, re-execute): one regression test per finding (SUP-1 ... SUP-10, plus AZ5-3 / AZ5-8).
//
// Part one of the Python file called functions of the old app in process (astrala.dataops, usage, imagegen,
// modelsx, engines, convert). Those are not server tests: each is listed here under its Python name and skipped
// with the C++ unit test that covers the same behaviour (or the request filed in cpp/docs/status/conformance_x4.md).
// Part two runs one server-mode Astrala on scratch data with the fake model backends, as the Python file did.
#include <format>
#include <memory>
#include <string>
#include <vector>

#include "kit/kit.hpp"
#include "x4_util.hpp"

using namespace astrala::kit;
using astrala::Json;
using x4::has;
using x4::lower;

namespace {

// ============================================================================================ in-process (mapped)
#define MAPPED(name, where)                                                                                     \
    TEST(name) { skip("in-process unit test of the old app; C++ coverage: " where " (see conformance_x4.md)"); }

}   // namespace

// SUP-1
PARAM_TEST(test_sup1_never_restored_names_are_compared_like_the_volume_does, std::string,
           {{"files/Backups/x.txt", "files/Backups/x.txt"}, {"files/BACKUPS/x.txt", "files/BACKUPS/x.txt"},
            {"files/Runtime/llama-runtime.json", "files/Runtime/llama-runtime.json"}, {"files/Logs/a.log", "files/Logs/a.log"},
            {"files/a.TOML", "files/a.TOML"}, {"files/Astrala.TOML", "files/Astrala.TOML"},
            {"files/ASTRALA.DB", "files/ASTRALA.DB"}, {"files/Astrala.db-WAL", "files/Astrala.db-WAL"},
            {"files/Config.JSON", "files/Config.JSON"}, {"files/Models.INI", "files/Models.INI"},
            {"files/back​ups/x", "files/back​ups/x"},
            {"files/ｂａｃｋｕｐｓ/x", "files/ｂａｃｋｕｐｓ/x"},
            {"files/backups./x", "files/backups./x"}}) {
    skip("in-process unit test of astrala.dataops.validate_zip; C++ coverage: "
         "cpp/tests/feat_dataops/archive_test.cpp attacks_refused_with_python_messages (badname fixtures; see "
         "conformance_x4.md for the spellings it lacks) - member " + param);
}
MAPPED(test_sup1_names_that_differ_only_in_case_are_duplicates,
       "cpp/tests/feat_dataops/archive_test.cpp attacks_refused_with_python_messages (duplicate member fixtures)")
MAPPED(test_sup1_reviewers_crafted_archive_is_refused_and_backups_survive,
       "cpp/tests/feat_dataops/archive_test.cpp attacks_refused_with_python_messages + hostile_archives_truncation_and_mutation_loop")
MAPPED(test_sup1_apply_refuses_a_staged_folder_that_is_the_backups_folder,
       "cpp/tests/feat_dataops/archive_test.cpp restore_plan_refuses_guarded_destinations (partial; request filed)")
MAPPED(test_sup1_apply_protects_by_file_identity_not_by_name,
       "cpp/tests/feat_dataops/archive_test.cpp restore_plan_refuses_guarded_destinations")
// SUP-4
MAPPED(test_sup4_no_secrets_manifest_cannot_overwrite_hashes_keys_or_the_lock,
       "cpp/tests/feat_dataops/archive_test.cpp python_plain_backup_restores_in_cpp_keeping_current_secrets (partial; request filed)")
MAPPED(test_sup4_preview_names_what_the_backup_installs, "none - C++ unit test request filed")
MAPPED(test_sup4_automations_arrive_switched_off_on_request, "none - C++ unit test request filed")
// SUP-6
MAPPED(test_sup6_no_secrets_backup_has_no_lock_hash_and_no_embedded_credentials,
       "cpp/tests/feat_dataops/archive_test.cpp cpp_backup_contents_and_manifest, redact_test.cpp (partial; request filed)")
// SUP-3 / SUP-5
MAPPED(test_sup3_ledger_survives_every_deletion_the_account_can_do,
       "cpp/tests/feat_dataops/archive_test.cpp delete_user_data_removes_only_that_account + feat_providers/misc_test.cpp usage_ledger_counts_and_prunes")
MAPPED(test_sup3_window_and_rows_older_than_the_ledger,
       "cpp/tests/feat_providers/misc_test.cpp usage_ledger_counts_and_prunes (partial; request filed)")
MAPPED(test_sup3_image_quota_counts_deleted_images,
       "cpp/tests/feat_imagegen/security_test.cpp g5_daily_quota_survives_deleting_images")
MAPPED(test_sup5_delete_my_data_keeps_audit_trails_and_removes_vault_secrets,
       "cpp/tests/feat_dataops/archive_test.cpp delete_user_data_removes_only_that_account, export_user_only_own_data_matches_python (partial; request filed)")
// SUP-2 (unit)
MAPPED(test_sup2_render_is_bounded_in_size_time_and_memory,
       "cpp/tests/feat_modelsx/template_test.cpp template_hostile_cases_match_python, template_limits_before_any_process")
MAPPED(test_sup2_runaway_template_is_killed, "cpp/tests/feat_modelsx/template_test.cpp template_limits_before_any_process")
// SUP-8 / SUP-9 / SUP-10
MAPPED(test_sup8_runtime_without_a_published_digest_is_not_installed, "none - C++ unit test request filed")
MAPPED(test_sup9_failed_conversion_keeps_the_earlier_one,
       "none: MLX conversion is removed (NOPY.md); the Python test checked the converter only")
MAPPED(test_sup10_chained_links_that_leave_the_folder_are_refused,
       "cpp/tests/feat_appmgmt/archive_test.cpp archive_hostile_zip (chained links), archive_good_zip")
MAPPED(test_sup10_selected_runtime_program_must_live_in_its_own_folder, "none - C++ unit test request filed")

// ============================================================================================ server mode
namespace {

struct SmFixture {
    Fakes fakes;
    std::unique_ptr<ServerMode> s;
    ~SmFixture() {
        if (s) s->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return fixture<SmFixture>("sm", [] {
               auto f = std::make_shared<SmFixture>();
               f->fakes = start_fakes();
               f->s = std::make_unique<ServerMode>("supply5-sm", f->fakes.ports, J(R"({"imagegen_daily_images": 1})"));
               f->s->start();
               return f;
           })
        .s.operator*();
}

struct ChatOut {
    int status = 0;
    std::vector<Json> events;
};

ChatOut chat_of(Api& api) {
    auto r = api.http().request("POST", "/api/chat",
                                {.json = J(R"({"messages": [{"role": "user", "content": "hello"}],
                                               "settings": {"tools_enabled": false}})")});
    return {r.status_code, r.status_code == 200 ? sse_events(r.text) : std::vector<Json>{}};
}

x4::RoDb db_of(ServerMode& s) { return x4::RoDb(s.data / "astrala.db"); }

std::int64_t ledger_of(ServerMode& s, const std::string& uid) {
    return db_of(s).scalar("SELECT COALESCE(SUM(tokens),0) FROM usage_ledger WHERE user_id=?", {uid}).int_or(-1);
}

}   // namespace

TEST(test_sup2_template_render_is_admin_only) {
    auto& s = sm();
    for (auto* who : {s.user_a.get(), s.builder.get()})
        ASSERT_MSG(who->r("POST", "/api/modelsx/template/render", J(R"({"template": "x"})")).status_code == 403, "");
    const int anon = s.anon->r("POST", "/api/modelsx/template/render", J(R"({"template": "x"})")).status_code;
    ASSERT_MSG(anon == 401 || anon == 403, anon);
    auto r = s.admin->r("POST", "/api/modelsx/template/render", J(R"({"template": "{{ messages|length }} turns"})"));
    ASSERT_MSG(r.status_code == 200 && r.json()["text"] == Json("4 turns"), r.text);
    for (const char* bad : {"{{ 'x' * 10**9 }}", "{{ 1/0 }}"}) {
        r = s.admin->r("POST", "/api/modelsx/template/render", obj({{"template", Json(bad)}}));
        ASSERT_MSG(r.status_code == 400, r.text);
    }
    ASSERT_MSG(s.admin->r("GET", "/api/status").status_code == 200, "");
}

TEST(test_sup7_image_engine_install_follows_the_update_policy) {
    auto& s = sm();
    ASSERT_MSG(s.user_a->r("POST", "/api/imagegen/setup", J(R"({"what": "engine"})")).status_code == 403, "");
    auto r = s.admin->r("POST", "/api/imagegen/setup", J(R"({"what": "engine"})"));   // server mode without [updates] allow
    ASSERT_MSG(r.status_code == 403 && has(lower(r.text), "updates"), r.text);
    const Json st = s.admin->r("GET", "/api/imagegen/status").json();
    ASSERT_MSG(st["can_install_engine"] == Json(false) && st["setup"]["state"] != Json("running"), st.dump());
    ASSERT_MSG(!s.user_a->r("GET", "/api/imagegen/status").json().contains("can_install_engine"), "");
}

TEST(test_sup3_deleting_my_data_does_not_reset_the_token_quota) {
    auto& s = sm();
    auto& u = *s.user_a;
    auto [status, events] = chat_of(u);
    ASSERT_MSG(status == 200 && !events.empty(), status);
    const auto used = ledger_of(s, u.id);
    ASSERT_MSG(used > 0, "the reply was recorded in the ledger");
    ASSERT_MSG(s.admin->r("PUT", "/api/admin/users/" + u.id, J(R"({"quota_tokens_day": 1})")).status_code == 200, "");
    ASSERT_MSG(chat_of(u).status == 429, "");
    ASSERT_MSG(u.r("POST", "/api/dataops/me/delete", J(R"({"confirm": "DELETE"})")).status_code == 200, "");
    ASSERT_MSG(chat_of(u).status == 429, "delete-my-data must not reset the quota");
    ASSERT_MSG(u.r("POST", "/api/data/clear", J(R"({"scope": "all", "confirm": "all"})")).status_code == 200, "");
    ASSERT_MSG(chat_of(u).status == 429, "clear-data must not reset the quota");
    ASSERT_MSG(db_of(s).scalar("SELECT COUNT(*) FROM replies WHERE user_id=?", {u.id}).int_or(-1) == 0, "");
    ASSERT_MSG(ledger_of(s, u.id) == used, "");
    ASSERT_MSG(s.admin->r("PUT", "/api/admin/users/" + u.id, J(R"({"quota_tokens_day": null})")).status_code == 200, "");
    ASSERT_MSG(chat_of(u).status == 200, "");
}

TEST(test_az5_3_arena_battles_obey_the_quota_and_are_counted) {
    auto& s = sm();
    auto& u = *s.user_b;
    ASSERT_MSG(u.r("PUT", "/api/modelsx/arena/pool", obj({{"pool", arr({Json(FAKE), Json(FAKE_TAGS)})}})).status_code == 200, "");
    const auto before = db_of(s).scalar("SELECT COUNT(*) FROM replies WHERE user_id=?", {u.id}).int_or(-1);
    auto resp = u.http().request("POST", "/api/modelsx/arena/battles", {.json = J(R"({"prompt": "hi there", "max_tokens": 64})")});
    ASSERT_MSG(resp.status_code == 200, resp.status_code);
    const auto events = sse_events(resp.text);
    ASSERT_MSG(!events.empty() && events.back()["type"] == Json("done"), resp.text);
    std::vector<Json> rows;
    std::int64_t ledger = 0;
    {
        auto c = db_of(s);
        rows = c.rows("SELECT prompt_tokens, output_tokens FROM replies WHERE user_id=?", {u.id});
        ledger = c.scalar("SELECT COALESCE(SUM(tokens),0) FROM usage_ledger WHERE user_id=?", {u.id}).int_or(-1);
    }
    ASSERT_MSG(static_cast<std::int64_t>(rows.size()) == before + 2, "both answers of a battle are recorded");
    std::int64_t sum = 0;
    for (const auto& r : rows) sum += r[std::size_t{0}].int_or(0) + r[std::size_t{1}].int_or(0);
    ASSERT_MSG(ledger >= sum && sum > 0, std::format("ledger {} sum {}", ledger, sum));
    ASSERT_MSG(s.admin->r("PUT", "/api/admin/users/" + u.id, J(R"({"quota_tokens_day": 1})")).status_code == 200, "");
    ASSERT_MSG(chat_of(u).status == 429, "");
    auto r = u.r("POST", "/api/modelsx/arena/battles", J(R"({"prompt": "hi there", "max_tokens": 64})"));
    ASSERT_MSG(r.status_code == 429, r.text);
    // deleting the stored battles (the account's own rows) changes nothing
    for (const auto& b : u.r("GET", "/api/modelsx/arena/battles").json()["battles"].items())
        (void)u.r("DELETE", "/api/modelsx/arena/battles/" + b["id"].str());
    ASSERT_MSG(u.r("POST", "/api/modelsx/arena/battles", J(R"({"prompt": "hi there"})")).status_code == 429, "");
    ASSERT_MSG(s.admin->r("PUT", "/api/admin/users/" + u.id, J(R"({"quota_tokens_day": null})")).status_code == 200, "");
}

TEST(test_az5_8_delete_my_data_removes_vault_secrets_and_keeps_the_audit) {
    auto& s = sm();
    auto& b = *s.builder;
    auto r = b.r("PUT", "/api/actions/secrets/TOK", J(R"({"value": "s3cret-value-123456"})"));
    ASSERT_MSG(r.status_code == 200, r.text);
    ASSERT_MSG(x4::strs_of(b.r("GET", "/api/actions/secrets").json()["secrets"], "name") == std::vector<std::string>{"TOK"}, "");
    const auto audit = db_of(s).scalar("SELECT COUNT(*) FROM act_audit WHERE user_id=?", {b.id}).int_or(-1);
    ASSERT_MSG(audit >= 1, audit);
    ASSERT_MSG(b.r("POST", "/api/dataops/me/delete", J(R"({"confirm": "DELETE"})")).status_code == 200, "");
    ASSERT_MSG(b.r("GET", "/api/actions/secrets").json()["secrets"] == Json::array(), "");
    auto c = db_of(s);
    ASSERT_MSG(c.scalar("SELECT COUNT(*) FROM act_secrets WHERE owner=?", {b.id}).int_or(-1) == 0, "");
    ASSERT_MSG(c.scalar("SELECT COUNT(*) FROM act_audit WHERE user_id=?", {b.id}).int_or(-1) == audit + 1, "");
}

KIT_MAIN
