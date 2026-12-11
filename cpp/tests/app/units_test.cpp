// Config, policy, security helpers, templates, events: in-process units (no listener).
#include <filesystem>
#include <random>
#include <thread>

#include "astrala/app/errors.hpp"
#include "astrala/app/events.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/toml.hpp"
#include "internal.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::app;

namespace {

Result<Config> cfg_of(std::string_view toml_text) {
    auto parsed = toml::parse(toml_text);
    if (!parsed) return std::unexpected(parsed.error());
    return config_from_json(std::move(*parsed), "test.toml");
}

}   // namespace

// ---------------------------------------------------------------- config

TEST(config_defaults) {
    auto c = cfg_of("");
    REQUIRE(c.has_value());
    CHECK_EQ(c->mode, std::string("local"));
    CHECK_EQ(c->server.host, std::string("127.0.0.1"));
    CHECK_EQ(c->server.port, 8080);
    CHECK(!c->is_server());
}

TEST(config_refuses_local_mode_on_network) {
    auto c = cfg_of("[server]\nhost = \"0.0.0.0\"\n");
    CHECK(!c.has_value());
}

TEST(config_refuses_postgres) {
    auto c = cfg_of("mode = \"server\"\n[database]\nurl = \"postgresql://u@h/db\"\n");
    REQUIRE(!c.has_value());
    CHECK(c.error().message.find("SQLite only") != std::string::npos);
}

TEST(config_unknown_key_warns_and_bad_type_fails) {
    auto c = cfg_of("[server]\nnonsense = 1\n");
    REQUIRE(c.has_value());
    CHECK(!c->warnings.empty());
    CHECK(!cfg_of("[server]\nport = \"x\"\n").has_value());
    CHECK(!cfg_of("mode = \"cloud\"\n").has_value());
}

TEST(config_mutation_loop_never_crashes) {
    const std::string seed_text =
        "mode = \"server\"\n[server]\nhost = \"0.0.0.0\"\nport = 8443\npublic_url = \"https://ai.example.com\"\n"
        "trusted_proxies = [\"10.0.0.0/8\"]\nmax_body_mb = 64\n[auth]\nadmin_emails = [\"a@example.com\"]\n"
        "[tools]\nuser = [\"web_search\"]\n[branding]\napp_name = \"X\"\naccent = \"#123456\"\n";
    std::mt19937 rng(20261209);
    const std::string alphabet = "=[]\"'#.,-_ \n\t0123456789abcdefxyz\\{}:/@";
    int parsed = 0;
    for (int i = 0; i < 3000; ++i) {
        std::string t = seed_text;
        const int edits = 1 + static_cast<int>(rng() % 6);
        for (int e = 0; e < edits && !t.empty(); ++e) {
            const std::size_t pos = rng() % t.size();
            switch (rng() % 3) {
                case 0: t[pos] = alphabet[rng() % alphabet.size()]; break;
                case 1: t.erase(pos, 1 + rng() % 4); break;
                default: t.insert(pos, 1, alphabet[rng() % alphabet.size()]); break;
            }
        }
        if (auto c = cfg_of(t)) ++parsed;
    }
    CHECK(parsed >= 0);
}

// ---------------------------------------------------------------- policy

TEST(policy_base_table_compiles_and_classifies) {
    PolicyTableImpl table;
    for (const auto& r : base_policy()) REQUIRE(table.append(r).has_value());
    CHECK_EQ(table.rules().size(), base_policy().size());
    CHECK(table.required_role("GET", "/healthz") == Role::public_);
    CHECK(table.required_role("GET", "/static/js/app.js") == Role::public_);
    CHECK(table.required_role("PUT", "/api/settings") == Role::user);
    CHECK(table.required_role("GET", "/api/admin/security") == Role::admin);
    CHECK(table.required_role("GET", "/never/classified") == Role::admin);   // fails closed
    CHECK(table.required_role("BREW", "/healthz") == Role::admin);
    // A duplicate rule is ignored; an earlier rule wins.
    CHECK(table.append(PolicyRule{methods(Method::get), R"(^/healthz$)", Role::admin}).has_value());
    CHECK(table.required_role("GET", "/healthz") == Role::public_);
    CHECK(!table.append(PolicyRule{methods(Method::get), R"((unclosed)", Role::user}).has_value());
}

TEST(policy_allowed_by_role) {
    Principal user;
    user.role = Role::user;
    Principal admin;
    admin.role = Role::admin;
    CHECK(allowed(&user, Role::user));
    CHECK(!allowed(&user, Role::admin));
    CHECK(allowed(&admin, Role::builder));
    CHECK(!allowed(nullptr, Role::user));
    CHECK(allowed(nullptr, Role::public_));
}

// ---------------------------------------------------------------- security helpers

TEST(security_ip_and_networks) {
    CHECK_EQ(security::parse_ip("127.0.0.1").value_or(""), std::string("127.0.0.1"));
    CHECK_EQ(security::parse_ip("::ffff:10.1.2.3").value_or(""), std::string("10.1.2.3"));
    CHECK(!security::parse_ip("300.1.1.1").has_value());
    CHECK(!security::parse_ip("example.com").has_value());
    CHECK(security::valid_network("10.0.0.0/8"));
    CHECK(security::valid_network("::1"));
    CHECK(!security::valid_network("10.0.0.0/33"));
    CHECK(security::is_loopback_host("127.0.0.2"));
    CHECK(security::is_loopback_host("::1"));
    CHECK(!security::is_loopback_host("10.0.0.1"));
}

TEST(security_csp_and_cookie_secure) {
    const std::string nonce = security::new_nonce();
    CHECK(nonce.size() >= 16);
    auto csp = security::csp(nonce);
    REQUIRE(csp.has_value());
    CHECK(csp->find("'nonce-" + nonce + "'") != std::string::npos);
    CHECK(csp->find("frame-ancestors 'none'") != std::string::npos);
    CHECK(!security::csp("bad nonce;").has_value());
    auto local = cfg_of("");
    REQUIRE(local.has_value());
    CHECK(!security::cookie_secure(*local, false));
    CHECK(security::cookie_secure(*local, true));
}

// ---------------------------------------------------------------- templates (byte-for-byte against jinja2)

TEST(templates_match_jinja_fixtures) {
    const std::string fixtures = ASTRALA_APP_FIXTURES;
    const std::string templates = testing::repo_root() + "/resources/templates";
    for (const char* name : {"error_404", "error_branded", "app_shell"}) {
        auto ctx_text = fs::read_file(fixtures + "/" + name + ".ctx.json", 1 << 20);
        auto want = fs::read_file(fixtures + "/" + name + ".html", 1 << 20);
        REQUIRE(ctx_text.has_value());
        REQUIRE(want.has_value());
        auto ctx = Json::parse(*ctx_text);
        REQUIRE(ctx.has_value());
        auto got = render_page(templates, (*ctx)["template"].str(), (*ctx)["context"]);
        REQUIRE(got.has_value());
        CHECK_EQ(*got, *want);
    }
    CHECK(!render_page(templates, "error.html", Json::object()).has_value());   // StrictUndefined
    CHECK(!render_page(templates, "../secret", Json::object()).has_value());
}

TEST(on_accent_and_tojson) {
    CHECK_EQ(on_accent("#ffffff"), std::string("#000000"));
    CHECK_EQ(on_accent("#000"), std::string("#ffffff"));
    CHECK_EQ(on_accent("zz"), std::string("#ffffff"));
    CHECK_EQ(html_safe_json(Json::object({{"b", "</script>&'"}, {"a", 1}})),
             std::string("{\"a\": 1, \"b\": \"") + "\\" + "u003c/script" + "\\" + "u003e" + "\\" + "u0026" + "\\" + "u0027\"}");
}

// ---------------------------------------------------------------- errors

TEST(error_shapes) {
    CHECK_EQ(safe_download_name("a b/c..txt"), std::string("a-b-c..txt"));
    CHECK_EQ(safe_download_name("///"), std::string("export"));
    const HttpError e = to_http_error(Error{"not_found", "No such thing.", 0});
    CHECK_EQ(e.status, 404);
    CHECK_EQ(response_json(Json::object({{"detail", "é"}})), std::string("{\"detail\":\"é\"}"));
}

// ---------------------------------------------------------------- runs and SSE frames

TEST(sse_frame_format) {
    CHECK_EQ(sse_frame(Json::object({{"type", "text"}, {"text", "hé"}})), std::string("data: {\"type\": \"text\", \"text\": \"hé\"}\n\n"));
    CHECK_EQ(std::string(sse_ping()), std::string(": ping\n\n"));
}

TEST(run_registry_lifecycle_and_owner_check) {
    StderrLog log;
    RunRegistryImpl runs(log);
    Principal alice;
    alice.id = "alice";
    Principal bob;
    bob.id = "bob";
    auto handle = runs.start(RunSpec{"rid-1", alice, "test", [](const EmitFn& emit, std::stop_token stop) -> Status {
        (void)emit(Json::object({{"type", "text"}, {"text", "a"}}));
        while (!stop.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return {};
    }});
    REQUIRE(handle.has_value());
    CHECK_EQ((*handle)->request_id(), std::string("rid-1"));
    CHECK(runs.request_id("rid-1") != "rid-1");   // in use: a fresh id is chosen
    CHECK(!runs.stop("rid-1", bob));               // not bob's
    CHECK(runs.stop("rid-1", alice));
    std::stop_source never;
    std::vector<std::string> types;
    while (auto ev = (*handle)->events().pop(std::chrono::seconds(5), never.get_token())) {
        types.push_back((*ev)["type"].str());
        if (types.back() == "done") {
            CHECK((*ev)["cancelled"].bool_or(false));
            break;
        }
    }
    REQUIRE(types.size() == 3);
    CHECK_EQ(types[0], std::string("start"));
    CHECK_EQ(types[1], std::string("text"));
    CHECK_EQ(runs.request_id("bad id!").size(), std::size_t{32});
}

TEST(run_failure_reports_error_then_done) {
    StderrLog log;
    RunRegistryImpl runs(log);
    auto handle = runs.start(RunSpec{"", Principal{}, "test", [](const EmitFn&, std::stop_token) -> Status {
        return fail("unavailable", "No model.", 503);
    }});
    REQUIRE(handle.has_value());
    std::stop_source never;
    std::vector<Json> evs;
    while (auto ev = (*handle)->events().pop(std::chrono::seconds(5), never.get_token())) evs.push_back(*ev);
    REQUIRE(evs.size() == 3);
    CHECK_EQ(evs[1]["type"].str(), std::string("error"));
    CHECK_EQ(evs[1]["message"].str(), std::string("No model."));
    CHECK_EQ(evs[2]["type"].str(), std::string("done"));
}
