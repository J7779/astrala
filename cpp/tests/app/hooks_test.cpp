// Follow-up items of 2026-12-09: audit writes, schema re-apply, settings reload, response gate, hook registries,
// restart without a handler, log redaction through the dataops Redactor.
#include <filesystem>

#include "astrala/app/store_impl.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/log.hpp"
#include "astrala/db/database.hpp"
#include "internal.hpp"
#include "support.hpp"
#include "test.hpp"
#if ASTRALA_HAVE_DATAOPS
#include "astrala/feat_dataops/redact.hpp"
#endif

using namespace astrala;
using namespace astrala::app;
using astrala::testing::TestApp;

namespace {

constexpr PolicyRule kAuditPolicy[] = {{methods(Method::post), R"(^/api/audited$)", Role::user}};
constexpr SchemaStep kAuditSchema[] = {
    {"CREATE TABLE IF NOT EXISTS t_audit (id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL, who TEXT, n INTEGER, ok INTEGER, "
     "empty TEXT, detail TEXT)", {}, {}, {}},
};

const Feature& audit_feature() {
    static const Feature f{
        .name = "audited", .order = 100, .policy = kAuditPolicy, .schema = kAuditSchema,
        .install = [](Routes& routes, Services&) -> Status {
            return routes.post("/api/audited", [](Context& ctx) -> HandlerResult {
                ctx.services().audit().write(AuditEntry{"t_audit", Json::object({{"ts", 1.5}, {"who", "owner"}, {"n", 3},
                                                                                {"ok", true}, {"empty", Json()},
                                                                                {"detail", Json::object({{"a", 1}})}})});
                return Reply(JsonReply{Json::object({{"ok", true}}), 200, {}});
            });
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}

}   // namespace

TEST(audit_writes_every_value_kind) {
    TestApp app({.features = {&audit_feature()}});
    REQUIRE(app.ok());
    app.services().audit().write(AuditEntry{"t_audit", Json::object({{"ts", 2.25}, {"who", "u1"}, {"n", 7}, {"ok", false},
                                                                    {"empty", Json()}, {"detail", "plain"}})});
    auto row = app.services().db().one("SELECT * FROM t_audit WHERE who='u1'");
    REQUIRE(row && *row);
    CHECK_EQ((**row).int_or("n", 0), std::int64_t{7});
    CHECK_EQ((**row).int_or("ok", -1), std::int64_t{0});
    CHECK((**row)["empty"].is_null());
    CHECK_EQ((**row).text_or("detail", ""), std::string("plain"));
}

TEST(audit_row_written_by_an_http_action) {
    TestApp app({.features = {&audit_feature()}});
    REQUIRE(app.ok());
    CHECK_EQ(app.post("/api/audited", "{}").status, 200);
    auto row = app.services().db().one("SELECT * FROM t_audit WHERE who='owner'");
    REQUIRE(row && *row);
    CHECK_EQ((**row).text_or("detail", ""), std::string(R"({"a": 1})"));
    CHECK_EQ((**row).int_or("ok", 0), std::int64_t{1});
}

TEST(schema_maintenance_reapplies_feature_schemas) {
    TestApp app({.features = {&audit_feature()}});
    REQUIRE(app.ok());
    REQUIRE(app.services().db().execute("DROP TABLE t_audit").has_value());
    auto sm = app.services().find<SchemaMaintenance>();
    REQUIRE(sm != nullptr);
    CHECK(sm->reapply_all().has_value());
    CHECK(app.services().db().one("SELECT COUNT(*) AS n FROM t_audit").has_value());
}

TEST(settings_reload_reads_the_file_again) {
    TestApp app;
    REQUIRE(app.ok());
    REQUIRE(app.put("/api/settings", R"({"temperature": 0.5})").status == 200);
    const std::string path = app.services().paths().config_path;
    REQUIRE(fs::write_file_atomic(path, R"({"settings": {"temperature": 0.25, "unknown_key": 1}})", 0600).has_value());
    CHECK_EQ(app.services().settings().settings()["temperature"].double_or(0), 0.5);   // not yet
    REQUIRE(app.services().settings().reload().has_value());
    CHECK_EQ(app.services().settings().settings()["temperature"].double_or(0), 0.25);
    CHECK(app.services().settings().config()["subagents"].is_array());                 // setdefaults again
    REQUIRE(fs::write_file_atomic(path, "not json", 0600).has_value());
    REQUIRE(app.services().settings().reload().has_value());
    CHECK_EQ(app.services().settings().settings()["temperature"].double_or(0), 1.0);   // Store(): defaults
}

TEST(response_gate_can_redirect) {
    static const Feature gate{
        .name = "lock", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes&, Services& svc) -> Status {
            return svc.set_response_gate([](const Context& ctx) -> std::optional<RawReply> {
                if (ctx.path() != "/api/status") return std::nullopt;
                RawReply r;
                r.status = 303;
                r.headers.emplace_back("Location", "/lock");
                r.body = std::string();
                return r;
            });
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    TestApp app({.features = {&gate}});
    REQUIRE(app.ok());
    auto r = app.get("/api/status");
    CHECK_EQ(r.status, 303);
    CHECK_EQ(r.header("location"), std::string("/lock"));
    CHECK_EQ(r.header("x-content-type-options"), std::string("nosniff"));
    CHECK_EQ(app.get("/healthz").status, 200);
}

TEST(hook_registries_and_restart_refusal) {
    TestApp app({.listen = false});
    REQUIRE(app.ok());
    Services& svc = app.services();
    CHECK(!svc.check_before_start("generate", Json::object()).has_value());
    svc.add_before_start([](std::string_view kind, const Json&) -> std::optional<Refusal> {
        if (kind == "load") return Refusal{402, "A licence is required."};
        return std::nullopt;
    });
    auto refused = svc.check_before_start("load", Json::object());
    REQUIRE(refused.has_value());
    CHECK_EQ(refused->status, 402);
    CHECK(!svc.check_before_start("run", Json::object()).has_value());
    svc.add_before_seat([](const Json&) -> std::optional<Refusal> { return Refusal{402, "no seat"}; });
    CHECK(svc.check_before_seat(Json::object()).has_value());
    svc.add_nav_badges("a", [](const Principal&) { return Json::object({{"runs", 2}}); });
    svc.add_nav_badges("b", [](const Principal&) { return Json::object({{"updates", true}}); });
    const Json badges = svc.nav_badges(local_owner());
    CHECK_EQ(badges["runs"].int_or(0), std::int64_t{2});
    CHECK(!badges.contains("updates"));   // booleans are not counts (appx.badges)
    auto restart = svc.request_restart();
    REQUIRE(!restart.has_value());
    CHECK_EQ(restart.error().message, std::string("This launch mode cannot restart itself; restart Astrala by hand."));
}

TEST(standard_headers_added_to_own_csp_pages) {
    static const Feature page{
        .name = "page", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes& routes, Services&) -> Status {
            return routes.get("/login", [](Context&) -> HandlerResult {
                RawReply r;
                r.content_type = "text/html; charset=utf-8";
                r.headers.emplace_back("Content-Security-Policy", "default-src 'none'; frame-ancestors https://a.example");
                r.headers.emplace_back("Referrer-Policy", "no-referrer");
                r.body = std::string("<p>x</p>");
                return Reply(std::move(r));
            });
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    TestApp app({.features = {&page}});
    REQUIRE(app.ok());
    auto r = app.get("/login");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.header("referrer-policy"), std::string("no-referrer"));          // the page's own value stays
    CHECK_EQ(r.header("x-content-type-options"), std::string("nosniff"));       // missing ones are added
    CHECK_EQ(r.header("cross-origin-opener-policy"), std::string("same-origin"));
    CHECK_EQ(r.header("x-frame-options"), std::string());                      // embeddable page: no DENY
}

#if ASTRALA_HAVE_DATAOPS
TEST(log_lines_go_through_the_dataops_redactor) {
    struct Marking final : feat_dataops::Redactor {
        std::string redact(std::string_view text) const noexcept override {
            std::string out = feat_dataops::redact(text);
            if (const auto at = out.find("PLAINWORD"); at != std::string::npos) out.replace(at, 9, "[MARKED]");
            return out;
        }
    };
    static const Feature red{
        .name = "dataops_stub", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes&, Services& svc) -> Status { return svc.provide<feat_dataops::Redactor>(std::make_shared<Marking>()); },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    TestApp app({.features = {&red}, .listen = false});
    REQUIRE(app.ok());
    const std::string file = app.folder() + "/log.txt";
    const log::Options saved = log::options();
    log::Options o = saved;
    o.to_stderr = false;
    o.file = file;
    o.min_level = log::Level::debug;
    log::configure(o);
    app.services().log().write(LogLevel::warning, "astrala.test", "token=sk-ant-api03-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA and PLAINWORD");
    log::configure(saved);
    auto text = fs::read_file(file, 1 << 20);
    REQUIRE(text.has_value());
    CHECK(text->find("[MARKED]") != std::string::npos);       // the package's redactor ran
    CHECK(text->find("sk-ant-api03-AAAA") == std::string::npos);
    CHECK(text->find("[REDACTED]") != std::string::npos);
}
#endif

TEST(encoded_separator_never_served) {
    TestApp app({.features = {&audit_feature()}});
    REQUIRE(app.ok());
    for (const char* target : {"/api/dataops/backups/..%2Fconfig.json", "/api/audited%2F..", "/static/..%2Findex.html",
                               "/api/status%5C", "/chat/..%2F..%2Fconfig.json"}) {
        auto r = app.get(target);
        CHECK_EQ(r.status, 404);
        CHECK(r.body.find("\"settings\"") == std::string::npos);
        CHECK_EQ(r.header("x-content-type-options"), std::string("nosniff"));
    }
}

TEST(repeated_reply_headers_are_all_sent) {
    static const Feature f{
        .name = "cookies", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes& routes, Services&) -> Status {
            if (auto st = routes.get("/api/status/cookies", [](Context&) -> HandlerResult {
                    JsonReply j{Json::object({{"ok", true}}), 200, {}};
                    j.headers = {{"Set-Cookie", "a=1; Path=/"}, {"Set-Cookie", "b=2; Path=/"}, {"set-cookie", "c=3; Path=/"},
                                 {"Cache-Control", "private"}, {"Vary", "Cookie"}, {"Vary", "Accept"}};
                    return Reply(std::move(j));
                }); !st) return st;
            return routes.get("/api/status/raw", [](Context&) -> HandlerResult {
                RawReply r;
                r.status = 303;
                r.headers = {{"Location", "/"}, {"Set-Cookie", "__Host-astrala_session=; Max-Age=0"}, {"Set-Cookie", "astrala_session=; Max-Age=0"}};
                return Reply(std::move(r));
            });
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    TestApp app({.features = {&f}});
    REQUIRE(app.ok());
    auto r = app.get("/api/status/cookies");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.headers_named("set-cookie").size(), std::size_t{3});
    CHECK_EQ(r.headers_named("cache-control").size(), std::size_t{1});   // the first one replaces the default
    CHECK_EQ(r.header("cache-control"), std::string("private"));
    CHECK_EQ(r.headers_named("vary").size(), std::size_t{2});
    auto raw = app.get("/api/status/raw");
    CHECK_EQ(raw.status, 303);
    CHECK_EQ(raw.headers_named("set-cookie").size(), std::size_t{2});
}

TEST(before_database_steps_run_first_in_order_and_are_fatal) {
    static std::vector<std::string> ran;
    static bool db_existed = true;
    static const Feature early_a{.name = "early_a", .order = 120, .policy = {}, .schema = {},
                                 .install = [](Routes&, Services&) -> Status { return {}; },
                                 .startup = {}, .shutdown = {}, .maintenance = {}};
    static const Feature early_b{.name = "early_b", .order = 110, .policy = {}, .schema = {},
                                 .install = [](Routes&, Services&) -> Status { return {}; },
                                 .startup = {}, .shutdown = {}, .maintenance = {}};
    add_before_database("early_a", 120, [](const Paths&) -> Status { ran.emplace_back("a"); return {}; });
    add_before_database("early_b", 110, [](const Paths& p) -> Status {
        ran.emplace_back("b");
        db_existed = std::filesystem::exists(p.db_path);
        return {};
    });
    add_before_database("not_given", 1, [](const Paths&) -> Status { ran.emplace_back("x"); return {}; });
    {
        TestApp app({.features = {&early_a, &early_b}, .name = "early"});
        REQUIRE(app.ok());
        REQUIRE(ran.size() == 2);
        CHECK_EQ(ran[0], std::string("b"));   // (order, name)
        CHECK_EQ(ran[1], std::string("a"));
        CHECK(!db_existed);                    // before the database is opened
    }
    add_before_database("early_a", 120, [](const Paths&) -> Status { return fail("io", "could not move the old folder"); });
    TestApp bad({.features = {&early_a}, .name = "early_bad"});
    CHECK(!bad.ok());
    CHECK(bad.error().find("early_a: could not move the old folder") != std::string::npos);
    add_before_database("early_a", 0, {});   // unregister (later tests)
    add_before_database("early_b", 0, {});
    add_before_database("not_given", 0, {});
}

// Python's complete settings defaults table (fixtures/settings_defaults.json, generated once from store.DEFAULT_SETTINGS
// plus every feature's setdefault; frozen, and on 2026-12-10 the 3-D and text-to-speech keys were removed by hand): every
// key, its default value (and so its type), in Python's order; the personal (non-admin) keys; the only two validated keys.
TEST(settings_defaults_match_python_table) {
    auto text = fs::read_file(std::string(ASTRALA_APP_FIXTURES) + "/settings_defaults.json", 1 << 20);
    REQUIRE(text.has_value());
    auto fixture = Json::parse(*text);
    REQUIRE(fixture.has_value());
    const Json& want = (*fixture)["defaults"];
    const Json have = default_settings("<workspace>");
    std::vector<std::string> want_keys, have_keys;
    for (const auto& [k, v] : want.members()) {
        want_keys.push_back(k);
        if (!have.contains(k)) {
            ::astrala::test::report("missing key", k, std::source_location::current());
            continue;
        }
        const Json& h = have[k];
        const bool same = h.dump() == v.dump() || (h.is_number() && v.is_number() && h.double_or(0) == v.double_or(1) && h.is_int() == v.is_int());
        if (!same) ::astrala::test::report("default differs", std::format("{}: C++ {} Python {}", k, h.dump(), v.dump()), std::source_location::current());
    }
    for (const auto& [k, v] : have.members()) have_keys.push_back(k);
    CHECK(have_keys == want_keys);   // same keys, same order (the order /api/settings answers in)
    std::vector<std::string> personal;
    for (auto k : personal_settings()) personal.emplace_back(k);
    std::ranges::sort(personal);
    std::vector<std::string> want_personal;
    for (const Json& k : (*fixture)["personal"].items()) want_personal.push_back(k.str());
    CHECK(personal == want_personal);
}

namespace {
Principal someone(Role role, std::string id) {
    Principal p;
    p.id = std::move(id);
    p.name = "P";
    p.email = "p@example.com";
    p.role = role;
    p.via = Via::session;
    return p;
}
Principal admin_person() { return someone(Role::admin, "admin1"); }
Principal user_person() { return someone(Role::user, "user1"); }
}   // namespace

TEST(feature_settings_keys_are_settable_by_an_admin_only) {
    const Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    TestApp admin({.mode = "server", .config = cfg, .principal = admin_person(), .name = "fadmin"});
    REQUIRE(admin.ok());
    const std::string csrf_free = R"({"audiogen_daily_seconds": 120, "generation_max_seconds_video": 600, "media_storage_mb": 512, "threed_daily_models": 3})";   // a removed key is ignored
    auto r = admin.put("/api/settings", csrf_free);
    CHECK_EQ(r.status, 200);
    const Json s = admin.services().settings().settings();
    CHECK_EQ(s["audiogen_daily_seconds"].int_or(0), std::int64_t{120});
    CHECK_EQ(s["generation_max_seconds_video"].int_or(0), std::int64_t{600});
    CHECK_EQ(s["media_storage_mb"].int_or(0), std::int64_t{512});
    CHECK(!s.contains("threed_daily_models"));   // 3-D generation was removed: the key is not a setting any more
    TestApp user({.mode = "server", .config = cfg, .principal = user_person(), .name = "fuser"});
    REQUIRE(user.ok());
    auto refused = user.put("/api/settings", R"({"audiogen_daily_seconds": 1})");
    CHECK_EQ(refused.status, 403);
    CHECK(refused.body.find("Only an administrator can change: audiogen_daily_seconds") != std::string::npos);
}

TEST(nav_badges_add_up_like_python) {
    TestApp app({.name = "badges", .listen = false});
    REQUIRE(app.ok());
    Services& svc = app.services();
    svc.add_nav_badges("a", [](const Principal&) { return Json::object({{"runs", 2}, {"updates", true}, {"chats", -1}}); });
    svc.add_nav_badges("b", [](const Principal&) { return Json::object({{"runs", 3}, {"mail", 998}, {"x", 1.5}}); });
    svc.add_nav_badges("c", [](const Principal&) { return Json::object({{"mail", 5}}); });
    svc.add_nav_badges("d", [](const Principal&) -> Json { throw std::runtime_error("broken provider"); });
    const Json b = svc.nav_badges(local_owner());
    CHECK_EQ(b["runs"].int_or(0), std::int64_t{5});
    CHECK_EQ(b["mail"].int_or(0), std::int64_t{999});   // capped
    CHECK(!b.contains("updates") && !b.contains("chats") && !b.contains("x"));
}

TEST(listen_info_for_features) {
    TestApp app({.name = "listen"});
    REQUIRE(app.ok());
    const ListenInfo info = app.services().listen_info();
    CHECK_EQ(info.port, app.port());
    CHECK(info.port != 0);
    CHECK_EQ(info.host, std::string("127.0.0.1"));
    CHECK(!info.host_given && !info.server_mode && !info.tls);
    const Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    TestApp srv({.mode = "server", .config = cfg, .name = "listen_srv"});
    REQUIRE(srv.ok());
    CHECK(srv.services().listen_info().server_mode);
    TestApp quiet({.name = "listen_none", .listen = false});
    REQUIRE(quiet.ok());
    CHECK_EQ(quiet.services().listen_info().port, std::uint16_t{0});
}

TEST(raw_sse_frames_are_line_safe) {
    CHECK_EQ(sse_raw_frame("[DONE]"), std::string("data: [DONE]\n\n"));
    CHECK_EQ(sse_raw_frame(R"({"a":1})", "message"), std::string("event: message\ndata: {\"a\":1}\n\n"));
    // A caller string with CR / LF / CRLF stays inside one frame: every line is a data line.
    CHECK_EQ(sse_raw_frame("x\n\ndata: forged\r\nevent: evil\ry"),
             std::string("data: x\ndata: \ndata: data: forged\ndata: event: evil\ndata: y\n\n"));
    CHECK_EQ(sse_raw_frame("z", "name\n\ndata: forged"), std::string("event: name\ndata: z\n\n"));
    CHECK_EQ(sse_comment_frame("keep-alive"), std::string(": keep-alive\n\n"));
    CHECK_EQ(sse_comment_frame("a\n\ndata: forged"), std::string(": a\n: \n: data: forged\n\n"));
}

TEST(raw_stream_reply_ends_with_done_line) {
    static const Feature f{
        .name = "rawsse", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes& routes, Services&) -> Status {
            return routes.add(methods(Method::post), "/api/status/rawsse", [](Context& ctx) -> HandlerResult {
                auto run = ctx.services().runs().start(RunSpec{"", ctx.me(), "test",
                    [](const EmitFn& emit, std::stop_token) -> Status {
                        (void)emit(Json::object({{"type", "text"}, {"text", "not written in raw mode"}}));
                        (void)emit(sse_comment_event("openai"));
                        (void)emit(sse_raw_event(R"({"choices":[{"delta":{"content":"hi\n\ndata: x"}}]})"));
                        (void)emit(sse_raw_event("line1\nline2", "chunk"));
                        (void)emit(sse_raw_event("[DONE]"));
                        return {};
                    }});
                if (!run) return std::unexpected(to_http_error(run.error()));
                StreamReply s{std::move(*run), {}, false};
                s.raw = true;
                return Reply(std::move(s));
            }, RouteOptions{.stream = true});
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    TestApp app({.features = {&f}, .name = "rawsse"});
    REQUIRE(app.ok());
    auto r = app.post("/api/status/rawsse", "{}");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.body, std::string(": openai\n\n"
                                 "data: {\"choices\":[{\"delta\":{\"content\":\"hi\\n\\ndata: x\"}}]}\n\n"
                                 "event: chunk\ndata: line1\ndata: line2\n\n"
                                 "data: [DONE]\n\n"));
}

TEST(route_too_large_message) {
    static const Feature f{
        .name = "bigup", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes& routes, Services&) -> Status {
            auto h = [](Context& ctx) -> HandlerResult {
                auto saved = ctx.body_to_file();
                if (!saved) return std::unexpected(saved.error());
                return Reply(JsonReply{Json::object({{"size", static_cast<std::int64_t>(saved->size)}}), 200, {}});
            };
            return routes.add(methods(Method::post), "/api/status/bigup", h,
                              RouteOptions{.max_body = 100 * 1024, .streaming_body = true, .too_large_message = "Too large: the limit is 0.1 MB."});
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    TestApp app({.features = {&f}, .name = "bigup"});
    REQUIRE(app.ok());
    CHECK_EQ(app.post("/api/status/bigup", std::string(50 * 1024, 'x')).status, 200);
    auto declared = app.post("/api/status/bigup", std::string(200 * 1024, 'x'));
    CHECK_EQ(declared.status, 413);
    CHECK_EQ(declared.jstr("detail"), std::string("Too large: the limit is 0.1 MB."));
    std::string chunked;
    const std::string piece(64 * 1024, 'y');
    for (int i = 0; i < 4; ++i) chunked += std::format("{:x}\r\n{}\r\n", piece.size(), piece);
    chunked += "0\r\n\r\n";
    auto streamed = astrala::testing::http_request(app.port(), "POST", "/api/status/bigup", chunked, "Transfer-Encoding: chunked\r\nContent-Type: application/octet-stream\r\n");
    CHECK_EQ(streamed.status, 413);
    CHECK_EQ(streamed.jstr("detail"), std::string("Too large: the limit is 0.1 MB."));
}

TEST(after_restore_listeners_run_guarded) {
    TestApp app({.name = "restore_hooks", .listen = false});
    REQUIRE(app.ok());
    Services& svc = app.services();
    std::vector<std::string> ran;
    svc.add_after_restore("presets", [&ran]() -> Status { ran.emplace_back("presets"); return {}; });
    svc.add_after_restore("broken", [&ran]() -> Status { ran.emplace_back("broken"); return fail("io", "cannot read models.ini"); });
    svc.add_after_restore("throws", [&ran]() -> Status { ran.emplace_back("throws"); throw std::runtime_error("boom"); });
    svc.add_after_restore("last", [&ran]() -> Status { ran.emplace_back("last"); return {}; });
    CHECK_EQ(svc.run_after_restore(), std::size_t{2});
    CHECK(ran == std::vector<std::string>({"presets", "broken", "throws", "last"}));
}

namespace {
// Captures the base log into a file for the lifetime of the object.
struct LogCapture {
    std::string file;
    log::Options saved = log::options();
    explicit LogCapture(std::string path, log::Format format = log::Format::text) : file(std::move(path)) {
        log::Options o = saved;
        o.to_stderr = false;
        o.file = file;
        o.min_level = log::Level::debug;
        o.format = format;
        log::configure(o);
    }
    ~LogCapture() { log::configure(saved); }
    [[nodiscard]] std::string text() const { return fs::read_file(file, 1 << 22).value_or(""); }
};
std::size_t count_of(const std::string& text, std::string_view needle) {
    std::size_t n = 0;
    for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
}
AccessLog& access_of(TestApp& app) { return dynamic_cast<ServicesImpl&>(app.services()).access_log(); }

constexpr PolicyRule kRefusePolicy[] = {{methods(Method::post), R"(^/api/upload/anon$)", Role::public_},
                                        {methods(Method::get), R"(^/api/locked$)", Role::public_},
                                        {methods(Method::get), R"(^/api/licensed$)", Role::public_}};
const Feature& refusals_feature() {
    static const Feature f{
        .name = "refusals", .order = 100, .policy = kRefusePolicy, .schema = {},
        .install = [](Routes& routes, Services& svc) -> Status {
            auto ok = [](Context&) -> HandlerResult { return Reply(JsonReply{Json::object({{"ok", true}}), 200, {}}); };
            if (auto st = routes.post("/api/upload/anon", ok); !st) return st;
            if (auto st = routes.get("/api/locked", ok); !st) return st;
            if (auto st = routes.get("/api/licensed", ok); !st) return st;
            if (auto st = svc.set_request_gate([](const Context& ctx) -> std::optional<JsonReply> {
                    if (ctx.path() == "/api/licensed") return JsonReply{Json::object({{"detail", "A licence is required."}}), 402, {}};
                    return std::nullopt;
                }); !st) return st;
            return svc.set_response_gate([](const Context& ctx) -> std::optional<RawReply> {
                if (ctx.path() != "/api/locked") return std::nullopt;
                RawReply r;
                r.status = 303;
                r.headers.emplace_back("Location", "/lock");
                return r;
            });
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}
}   // namespace

TEST(access_line_for_every_refusal) {
    const Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    TestApp anon({.features = {&refusals_feature()}, .mode = "server", .config = cfg, .name = "acc_anon"});
    TestApp user({.mode = "server", .config = cfg, .principal = user_person(), .name = "acc_user"});
    REQUIRE(anon.ok() && user.ok());
    LogCapture cap(anon.folder() + "/access.log");
    const std::string secret_headers = "Authorization: Bearer ak_supersecretvalue123456\r\nCookie: astrala_session=cookievalue987654321\r\n";
    CHECK_EQ(astrala::testing::http_request(anon.port(), "GET", "/api/settings?token=querysecret55555", "", secret_headers).status, 401);
    CHECK_EQ(user.get("/api/admin/security").status, 403);
    CHECK_EQ(astrala::testing::http_request(anon.port(), "GET", "/healthz", "", "Host: evil.example\r\n", false).status, 403);
    CHECK_EQ(anon.get("/api/licensed").status, 402);
    CHECK_EQ(anon.get("/api/locked").status, 303);
    CHECK_EQ(anon.post("/api/upload/anon", std::string(1536 * 1024, 'x')).status, 413);
    CHECK_EQ(anon.get("/healthz").status, 200);
    access_of(anon).flush_for_test();
    access_of(user).flush_for_test();
    const std::string text = cap.text();
    CHECK_EQ(count_of(text, "\"GET /api/settings?token="), std::size_t{1});
    CHECK_EQ(count_of(text, "HTTP/1.1\" 401 Unauthorized"), std::size_t{1});
    CHECK_EQ(count_of(text, "\"GET /api/admin/security HTTP/1.1\" 403 Forbidden"), std::size_t{1});
    CHECK_EQ(count_of(text, "\"GET /healthz HTTP/1.1\" 403 Forbidden"), std::size_t{1});
    CHECK_EQ(count_of(text, "\"GET /api/licensed HTTP/1.1\" 402 Payment Required"), std::size_t{1});
    CHECK_EQ(count_of(text, "\"GET /api/locked HTTP/1.1\" 303 See Other"), std::size_t{1});
    CHECK_EQ(count_of(text, "\"POST /api/upload/anon HTTP/1.1\" 413 "), std::size_t{1});
    CHECK_EQ(count_of(text, "\"GET /healthz HTTP/1.1\" 200 OK"), std::size_t{1});
    CHECK(text.find("querysecret55555") == std::string::npos);
    CHECK(text.find("supersecretvalue") == std::string::npos);
    CHECK(text.find("cookievalue987654321") == std::string::npos);
}

TEST(access_line_json_format_for_a_refusal) {
    const Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    TestApp anon({.mode = "server", .config = cfg, .name = "acc_json"});
    REQUIRE(anon.ok());
    LogCapture cap(anon.folder() + "/access.json", log::Format::json);
    CHECK_EQ(anon.get("/api/settings").status, 401);
    access_of(anon).flush_for_test();
    const std::string text = cap.text();
    CHECK_EQ(count_of(text, "\"logger\": \"uvicorn.access\""), std::size_t{1});
    CHECK_EQ(count_of(text, "\\\"GET /api/settings HTTP/1.1\\\" 401\""), std::size_t{1});   // no reason phrase in json
}

TEST(refused_flood_never_stalls_on_the_log) {
    const Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    TestApp anon({.mode = "server", .config = cfg, .name = "acc_flood"});
    REQUIRE(anon.ok());
    LogCapture cap(anon.folder() + "/flood.log");
    AccessLog& acc = access_of(anon);
    acc.pause_for_test(true);   // a sink that does not move
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 300; ++i) CHECK_EQ(anon.get("/api/settings").status, 401);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60));
    CHECK_EQ(acc.queued(), std::size_t{300});
    for (int i = 0; i < 10000; ++i) acc.write("synthetic line");   // far past the bound
    CHECK_EQ(acc.queued(), AccessLog::kCapacity);
    CHECK_EQ(acc.dropped_total(), std::size_t{300 + 10000 - AccessLog::kCapacity});
    CHECK_EQ(anon.get("/healthz").status, 200);   // still serving with the queue full
    acc.pause_for_test(false);
    acc.flush_for_test();
    CHECK_EQ(acc.queued(), std::size_t{0});
    CHECK(cap.text().find("access log line(s) dropped") != std::string::npos);
}

// ---- item 29: a feature hook that throws anything, or crashes, is named --------------------------------------------

#if ASTRALA_WINDOWS
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"

#include <csignal>
#include <cstdlib>
// spawn_self() returns the exit code; a crash (an NTSTATUS exception code) or abort() (0xC0000409 or exit code 3) reads
// as "killed by a signal" for the checks below, which are written with the POSIX wait macros.
#define WIFSIGNALED(s) (static_cast<unsigned>(s) >= 0xC0000000u || (s) == 3)
#define WIFEXITED(s) (!WIFSIGNALED(s))
#define WEXITSTATUS(s) (s)
#define WTERMSIG(s) ((s) == 3 || static_cast<unsigned>(s) == 0xC0000409u ? SIGABRT : SIGSEGV)
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
extern char** environ;
#endif

namespace {
struct NeverProvided {};   // stands in for an optional package's service that is not in this build
const Feature& throws_anything_feature() {
    static const Feature f{.name = "thrower", .order = 100, .policy = {}, .schema = {},
                           .install = [](Routes&, Services&) -> Status { return {}; },
                           .startup = [](Services&) -> Status { throw 42; },   // not a std::exception
                           .shutdown = {}, .maintenance = {}};
    return f;
}
const Feature& crashes_feature() {
    static const Feature f{.name = "crasher", .order = 100, .policy = {}, .schema = {},
                           .install = [](Routes&, Services&) -> Status { return {}; },
                           .startup = [](Services& svc) -> Status {
                               // The class of bug item 29 is about: an optional service assumed present.
                               auto missing = svc.find<NeverProvided>();
                               volatile int* p = nullptr;
                               if (!missing) *p = 1;
                               return {};
                           },
                           .shutdown = {}, .maintenance = {}};
    return f;
}
}   // namespace

TEST(startup_hook_throwing_anything_is_named_and_server_keeps_running) {
    TestApp app({.features = {&throws_anything_feature()}, .name = "thrower"});
    REQUIRE(app.ok());
    CHECK_EQ(app.get("/healthz").status, 200);
    const Json st = app.get("/api/status").json();
    CHECK_EQ(st["features"]["errors"]["thrower"].str(), std::string("startup: unknown exception"));
}

namespace {
// Runs one test of this binary in a fresh process (posix_spawn) with `env_extra` added; returns the wait status
// and everything the child wrote to stderr.
#if ASTRALA_WINDOWS
std::pair<int, std::string> spawn_self(std::string_view test_name, std::string_view env_extra) {
    auto exe = astrala::proc::current_executable();
    if (!exe) return {-1, "spawn setup failed"};
    astrala::proc::SpawnOptions o;
    const auto u8 = exe->u8string();
    o.argv = {std::string(u8.begin(), u8.end()), std::string(test_name)};
    o.env = astrala::proc::Environment::scrubbed_parent();
    const auto eq = env_extra.find('=');
    o.env.set(env_extra.substr(0, eq), env_extra.substr(eq + 1));
    o.err = astrala::proc::Stdio::pipe();
    auto p = astrala::proc::Process::spawn(o);
    if (!p) return {-1, "spawn setup failed"};
    auto err = p->take_stderr();
    std::string out;
    std::array<char, 4096> buf{};
    while (true) {
        auto ready = astrala::proc::wait_readable(err.get(), std::chrono::seconds(120));
        if (!ready || !*ready) break;
        auto n = astrala::proc::read_some(err.get(), std::span<char>(buf));
        if (!n) break;
        if (!n->has_value()) continue;
        if (**n == 0) break;
        out.append(buf.data(), **n);
    }
    const auto st = p->wait();
    const int status = st.exited ? st.code : static_cast<int>(0xC0000000u | static_cast<unsigned>(st.signal));
    return {status, out};
}
#else
std::pair<int, std::string> spawn_self(std::string_view test_name, std::string_view env_extra) {
    char exe[4096] = {};
#if defined(__APPLE__)
    std::uint32_t size = sizeof exe;
    if (!(_NSGetExecutablePath(exe, &size) == 0)) return {-1, "spawn setup failed"};
#else
    if (!(::readlink("/proc/self/exe", exe, sizeof exe - 1) > 0)) return {-1, "spawn setup failed"};
#endif
    int fds[2] = {-1, -1};
    if (!(::pipe(fds) == 0)) return {-1, "spawn setup failed"};
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 2);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    std::string arg0 = exe, arg1(test_name);
    std::vector<char*> argv{arg0.data(), arg1.data(), nullptr};
    std::vector<std::string> env_store{std::string(env_extra)};
    for (char** e = environ; *e; ++e) env_store.emplace_back(*e);
    std::vector<char*> envp;
    for (auto& e : env_store) envp.push_back(e.data());
    envp.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, exe, &actions, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    ::close(fds[1]);
    if (rc != 0) {
        ::close(fds[0]);
        return {-1, "spawn setup failed"};
    }
    std::string out;
    char buf[4096];
    for (ssize_t n; (n = ::read(fds[0], buf, sizeof buf)) > 0;) out.append(buf, static_cast<std::size_t>(n));
    ::close(fds[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    return {status, out};
}
#endif
}   // namespace

// The crashing app runs in a fresh copy of this test binary (posix_spawn, not fork: forking a process that has
// threads can deadlock the child), selected by ASTRALA_TEST_CRASH_CHILD.
TEST(startup_hook_crash_names_the_feature) {
    if (const char* child = std::getenv("ASTRALA_TEST_CRASH_CHILD"); child && std::string_view(child) == "1") {
        astrala::app::install_crash_reporter();
        TestApp app({.features = {&crashes_feature()}, .name = "crasher", .listen = false});
        std::_Exit(app.ok() ? 0 : 3);   // not reached when the hook crashes
    }
    const auto [status, out] = spawn_self("startup_hook_crash_names_the_feature", "ASTRALA_TEST_CRASH_CHILD=1");
    CHECK(!(WIFEXITED(status) && WEXITSTATUS(status) == 0));   // the child did die
#if ASTRALA_WINDOWS   // the unhandled-exception filter names the exception code
    const bool named = out.find("astrala-server crashed in the startup hook of feature \"crasher\" (exception ") != std::string::npos;
#else
    const bool named = out.find("astrala-server crashed in the startup hook of feature \"crasher\" (signal ") != std::string::npos;
#endif
    if (!named) std::fputs(std::format("  child status {:#x}, stderr:\n{}\n", status, out).c_str(), stderr);
    CHECK(named);
}

// ---- item 30: SSE ids, Last-Event-ID, verbatim NDJSON streams ------------------------------------------------------

#include "astrala/http/fd.hpp"
#include "http/tsock.hpp"   // POSIX sockets / Winsock

#include <atomic>
#include <cstring>
#include <limits>
#include <thread>

TEST(raw_sse_id_field_and_forgery) {
    CHECK_EQ(sse_raw_frame("d", "", "7"), std::string("id: 7\ndata: d\n\n"));
    CHECK_EQ(sse_raw_frame("d", "ev", "7"), std::string("id: 7\nevent: ev\ndata: d\n\n"));
    CHECK_EQ(sse_raw_frame("d"), std::string("data: d\n\n"));   // unchanged without an id
    // Caller text in the id can never end the frame or add a field: only the part before CR, LF or NUL is kept.
    CHECK_EQ(sse_raw_frame("d", "", "7\n\ndata: forged\nevent: evil"), std::string("id: 7\ndata: d\n\n"));
    CHECK_EQ(sse_raw_frame("d", "", "8\r\nretry: 1"), std::string("id: 8\ndata: d\n\n"));
    CHECK_EQ(sse_raw_frame("d", "", "9\rid: 10"), std::string("id: 9\ndata: d\n\n"));
    CHECK_EQ(sse_raw_frame("d", "", std::string_view("4\0x", 3)), std::string("id: 4\ndata: d\n\n"));
    CHECK_EQ(sse_raw_frame("d", "", "\nid: 99"), std::string("data: d\n\n"));   // nothing before the break: no id
    // ndjson_line_ok: exactly one line ending in exactly one LF.
    CHECK(ndjson_line_ok("{\"a\":1}\n"));
    CHECK(ndjson_line_ok("\n") == true);
    CHECK(!ndjson_line_ok(""));
    CHECK(!ndjson_line_ok("{\"a\":1}"));
    CHECK(!ndjson_line_ok("{\"a\":1}\n\n"));
    CHECK(!ndjson_line_ok("{\"a\":1}\n{\"b\":2}\n"));
    CHECK(!ndjson_line_ok("{\"a\":\n1}\n"));
}

TEST(raw_sse_stream_with_ids) {
    static const Feature f{
        .name = "idsse", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes& routes, Services&) -> Status {
            return routes.add(methods(Method::get), "/api/status/idsse", [](Context& ctx) -> HandlerResult {
                const std::int64_t start = resume_after(ctx, 0);
                auto run = ctx.services().runs().start(RunSpec{"", ctx.me(), "test",
                    [start](const EmitFn& emit, std::stop_token) -> Status {
                        for (std::int64_t seq = start + 1; seq <= 3; ++seq)
                            (void)emit(sse_raw_event(std::format(R"({{"n":{}}})", seq), "", std::to_string(seq)));
                        (void)emit(sse_raw_event(R"({"type":"end"})"));
                        return {};
                    }});
                if (!run) return std::unexpected(to_http_error(run.error()));
                StreamReply s{std::move(*run), {}, false};
                s.raw = true;
                return Reply(std::move(s));
            }, RouteOptions{.stream = true});
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    TestApp app({.features = {&f}, .name = "idsse"});
    REQUIRE(app.ok());
    auto all = app.get("/api/status/idsse");
    CHECK_EQ(all.status, 200);
    CHECK(all.header("content-type").starts_with("text/event-stream"));
    CHECK_EQ(all.body, std::string("id: 1\ndata: {\"n\":1}\n\nid: 2\ndata: {\"n\":2}\n\nid: 3\ndata: {\"n\":3}\n\n"
                                   "data: {\"type\":\"end\"}\n\n"));
    auto resumed = app.get("/api/status/idsse", "Last-Event-ID: 2\r\n");
    CHECK_EQ(resumed.body, std::string("id: 3\ndata: {\"n\":3}\n\ndata: {\"type\":\"end\"}\n\n"));
}

TEST(last_event_id_as_python) {
    static const Feature f{
        .name = "leid", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes& routes, Services&) -> Status {
            return routes.get("/api/status/leid", [](Context& ctx) -> HandlerResult {
                const std::int64_t after = ctx.raw_query() == "after=-2" ? -2 : 3;
                const auto id = last_event_id(ctx);
                return Reply(JsonReply{Json::object({{"start", resume_after(ctx, after)}, {"has", id.has_value()}}), 200, {}});
            });
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    TestApp app({.features = {&f}, .name = "leid"});
    REQUIRE(app.ok());
    auto start = [&](std::string_view target, std::string_view head) { return app.get(target, head).json()["start"].int_or(-99); };
    CHECK_EQ(start("/api/status/leid", "Last-Event-ID: 5\r\n"), std::int64_t{5});
    CHECK_EQ(start("/api/status/leid", "Last-Event-ID: 0\r\n"), std::int64_t{0});
    CHECK_EQ(start("/api/status/leid", ""), std::int64_t{3});                         // ?after=
    CHECK_EQ(start("/api/status/leid?after=-2", ""), std::int64_t{0});                // max(after, 0)
    CHECK_EQ(start("/api/status/leid", "Last-Event-ID: abc\r\n"), std::int64_t{3});   // not digits: the query
    CHECK_EQ(start("/api/status/leid", "Last-Event-ID: -1\r\n"), std::int64_t{3});
    CHECK_EQ(start("/api/status/leid", "Last-Event-ID: +5\r\n"), std::int64_t{3});
    CHECK_EQ(start("/api/status/leid", "Last-Event-ID: 5x\r\n"), std::int64_t{3});
    CHECK_EQ(start("/api/status/leid", "Last-Event-ID: 99999999999999999999999\r\n"),
             std::numeric_limits<std::int64_t>::max());
}

namespace {
std::atomic<bool> g_ndjson_stopped{false};
std::atomic<int> g_ndjson_sent{0};
const Feature& ndjson_feature() {
    static const Feature f{
        .name = "ndjson", .order = 100, .policy = {}, .schema = {},
        .install = [](Routes& routes, Services&) -> Status {
            if (auto st = routes.add(methods(Method::post), "/api/status/ndjson", [](Context& ctx) -> HandlerResult {
                    auto run = ctx.services().runs().start(RunSpec{"", ctx.me(), "test",
                        [](const EmitFn& emit, std::stop_token) -> Status {
                            (void)emit(Json::object({{"type", "text"}, {"text", "not written in raw mode"}}));
                            (void)emit(stream_bytes_event("{\"message\":{\"content\":\"a\\nb\"},\"done\":false}\n"));
                            (void)emit(stream_bytes_event("{\"done\":true}\n"));
                            return {};
                        }});
                    if (!run) return std::unexpected(to_http_error(run.error()));
                    StreamReply s{std::move(*run), {}, true};   // idle_ping asked for: never written on NDJSON
                    s.raw = true;
                    s.content_type = "application/x-ndjson";
                    return Reply(std::move(s));
                }, RouteOptions{.stream = true});
                !st)
                return st;
            // Endless: emits until the stream stops it (client gone).
            return routes.add(methods(Method::post), "/api/status/ndjson-endless", [](Context& ctx) -> HandlerResult {
                auto run = ctx.services().runs().start(RunSpec{"", ctx.me(), "test",
                    [](const EmitFn& emit, std::stop_token stop) -> Status {
                        const std::string line = std::format("{{\"pad\":\"{}\"}}\n", std::string(4000, 'p'));
                        while (!stop.stop_requested()) {
                            if (!emit(stream_bytes_event(line))) break;
                            g_ndjson_sent.fetch_add(1);
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                        g_ndjson_stopped.store(true);
                        return {};
                    }});
                if (!run) return std::unexpected(to_http_error(run.error()));
                StreamReply s{std::move(*run), {}, false};
                s.raw = true;
                s.content_type = "application/x-ndjson";
                return Reply(std::move(s));
            }, RouteOptions{.stream = true});
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}
}   // namespace

TEST(ndjson_stream_written_verbatim) {
    TestApp app({.features = {&ndjson_feature()}, .name = "ndjson"});
    REQUIRE(app.ok());
    auto r = app.post("/api/status/ndjson", "{}");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.header("content-type"), std::string("application/x-ndjson"));
    CHECK_EQ(r.header("cache-control"), std::string("no-cache"));
    CHECK(r.header("content-encoding").empty());
    CHECK_EQ(r.body, std::string("{\"message\":{\"content\":\"a\\nb\"},\"done\":false}\n{\"done\":true}\n"));
}

TEST(ndjson_stream_stops_when_the_client_goes) {
    g_ndjson_stopped = false;
    g_ndjson_sent = 0;
    TestApp app({.features = {&ndjson_feature()}, .name = "ndjson_gone"});
    REQUIRE(app.ok());
    {
        astrala::http::Fd s(tsock::socket(AF_INET, SOCK_STREAM, 0));   // closes a socket on Windows too
        REQUIRE(s.get() >= 0);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(app.port());
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sockaddr_storage storage{};
        std::memcpy(&storage, &to, sizeof to);
        REQUIRE(tsock::connect(s.get(), static_cast<const sockaddr*>(static_cast<const void*>(&storage)), sizeof to) == 0);
        const std::string req = "POST /api/status/ndjson-endless HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                                "Content-Length: 2\r\n\r\n{}";
        REQUIRE(tsock::send(s.get(), req.data(), req.size(), 0) == static_cast<tsock::ssize_type>(req.size()));
        char buf[8192];
        std::size_t got = 0;
        while (got < 64 * 1024) {   // read some lines, then stop reading (back-pressure) for a moment, then leave
            const auto n = tsock::recv(s.get(), buf, sizeof buf, 0);
            if (n <= 0) break;
            got += static_cast<std::size_t>(n);
        }
        CHECK(got >= 64 * 1024);
        const int before = g_ndjson_sent.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        // Not reading: the producer is held back by the bounded queue / socket, not running ahead without limit.
        CHECK(g_ndjson_sent.load() - before < 20000);
    }   // the socket closes here
    for (int i = 0; i < 100 && !g_ndjson_stopped.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(g_ndjson_stopped.load());
    CHECK_EQ(app.get("/healthz").status, 200);
}

#if ASTRALA_STREAM_CHECKS
// A merged line (two JSON values in one chunk) on an NDJSON stream stops a debug build at the writer, naming the
// rule. Runs in a spawned copy of this binary (the check aborts the process).
TEST(ndjson_merged_line_asserts_in_debug) {
    if (const char* child = std::getenv("ASTRALA_TEST_NDJSON_CHILD"); child && std::string_view(child) == "1") {
        static const Feature f{
            .name = "badndjson", .order = 100, .policy = {}, .schema = {},
            .install = [](Routes& routes, Services&) -> Status {
                return routes.add(methods(Method::post), "/api/status/badndjson", [](Context& ctx) -> HandlerResult {
                    auto run = ctx.services().runs().start(RunSpec{"", ctx.me(), "test",
                        [](const EmitFn& emit, std::stop_token) -> Status {
                            (void)emit(stream_bytes_event("{\"a\":1}\n{\"b\":2}\n"));
                            return {};
                        }});
                    if (!run) return std::unexpected(to_http_error(run.error()));
                    StreamReply s{std::move(*run), {}, false};
                    s.raw = true;
                    s.content_type = "application/x-ndjson";
                    return Reply(std::move(s));
                }, RouteOptions{.stream = true});
            },
            .startup = {}, .shutdown = {}, .maintenance = {},
        };
        TestApp app({.features = {&f}, .name = "badndjson"});
        if (app.ok()) (void)app.post("/api/status/badndjson", "{}");
        std::_Exit(0);   // not reached: the writer asserts
    }
    const auto [status, out] = spawn_self("ndjson_merged_line_asserts_in_debug", "ASTRALA_TEST_NDJSON_CHILD=1");
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    CHECK(out.find("an NDJSON chunk must be exactly one line") != std::string::npos);
}
#endif

// ---- item 31: Via::run ---------------------------------------------------------------------------------------------

TEST(via_run_text_and_value) {
    using astrala::app::Via;
    CHECK_EQ(static_cast<int>(Via::local), 0);   // stored integers stay valid
    CHECK_EQ(static_cast<int>(Via::session), 1);
    CHECK_EQ(static_cast<int>(Via::api_key), 2);
    CHECK_EQ(static_cast<int>(Via::web_key), 3);
    CHECK_EQ(static_cast<int>(Via::run), 4);
    CHECK_EQ(astrala::app::via_name(Via::run), std::string_view("run"));
    CHECK_EQ(astrala::app::via_name(Via::web_key), std::string_view("web_key"));
    // The core's stand-in describe (/api/me without feat_auth) writes the same text.
    TestApp app({.name = "viatext"});
    REQUIRE(app.ok());
    Principal p = someone(astrala::app::Role::user, "r1");
    p.via = Via::run;
    CHECK_EQ(app.services().auth().describe(p)["via"].str(), std::string("run"));
}

TEST(pipeline_drops_a_run_principal_from_a_request) {
    // An authenticator that (wrongly) hands back a run's principal: the request goes on anonymous, fail closed.
    const Json cfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});
    Principal run = admin_person();
    run.via = astrala::app::Via::run;
    TestApp app({.mode = "server", .config = cfg, .principal = run, .name = "viarun"});
    REQUIRE(app.ok());
    CHECK_EQ(app.get("/api/status").status, 401);
    CHECK_EQ(app.put("/api/settings", R"({"audiogen_daily_seconds": 1})").status, 401);
    CHECK_EQ(app.get("/healthz").status, 200);
    // The same principal as a session is let in (the stand-in has no CSRF): only `run` is dropped.
    Principal session = admin_person();
    TestApp ok({.mode = "server", .config = cfg, .principal = session, .name = "viasession"});
    REQUIRE(ok.ok());
    CHECK_EQ(ok.get("/api/status").status, 200);
}

// ---- item 32: Services::dispatch and feature_loaded ---------------------------------------------------------------

namespace {
using astrala::app::DispatchOptions;
using astrala::app::Via;

std::atomic<int> g_dispatch_deepest{0};

constexpr PolicyRule kDispatchPolicy[] = {
    {methods(Method::get) | methods(Method::post), R"(^/api/dsp/user$)", Role::user},
    {methods(Method::get), R"(^/api/dsp/builder$)", Role::builder},
    {methods(Method::get), R"(^/api/dsp/admin$)", Role::admin},
    {methods(Method::get) | methods(Method::post), R"(^/api/dsp/public$)", Role::public_},
    {methods(Method::get), R"(^/api/dsp/(self|stream|big|slow|licensed|locked|file)$)", Role::user},
    {methods(Method::post), R"(^/api/dsp/(upload|capped)$)", Role::user},
};

HandlerResult who_answers(Context& ctx) {
    const auto flags = astrala::app::request_flags(ctx);
    Json out = Json::object({{"internal", flags.internal}, {"path", std::string(ctx.path())},
                             {"query", std::string(ctx.raw_query())}});
    if (const auto* p = ctx.principal()) {
        out.set("me", p->id);
        out.set("via", std::string(astrala::app::via_name(p->via)));
    }
    return Reply(JsonReply{std::move(out), 200, {}});
}

const Feature& dispatch_feature() {
    static const Feature f{
        .name = "dsp", .order = 100, .policy = kDispatchPolicy, .schema = {},
        .install = [](Routes& routes, Services& svc) -> Status {
            for (const char* p : {"/api/dsp/user", "/api/dsp/builder", "/api/dsp/admin", "/api/dsp/public"})
                if (auto st = routes.get(p, who_answers); !st) return st;
            if (auto st = routes.post("/api/dsp/user", [](Context& ctx) -> HandlerResult {
                    auto body = ctx.json_object();
                    return Reply(JsonReply{Json::object({{"echo", body ? *body : Json()}, {"me", ctx.me().id}}), 200, {}});
                }); !st) return st;
            if (auto st = routes.post("/api/dsp/public", who_answers); !st) return st;
            // A route that calls itself in-process: depth 1 -> 2 -> refused at 3.
            if (auto st = routes.get("/api/dsp/self", [](Context& ctx) -> HandlerResult {
                    int seen = g_dispatch_deepest.load();
                    while (seen < 99 && !g_dispatch_deepest.compare_exchange_weak(seen, seen + 1)) {}
                    auto inner = ctx.services().dispatch(ctx.me(), "GET", "/api/dsp/self");
                    Json out = Json::object({{"inner_status", inner ? inner->status : 0},
                                             {"inner_error", inner ? std::string() : inner.error().code}});
                    if (inner) out.set("inner", inner->json());
                    return Reply(JsonReply{std::move(out), 200, {}});
                }); !st) return st;
            if (auto st = routes.add(methods(Method::get), "/api/dsp/stream", [](Context&) -> HandlerResult {
                    return std::unexpected(HttpError{500, Json("never runs"), {}});
                }, RouteOptions{.stream = true}); !st) return st;
            if (auto st = routes.add(methods(Method::post), "/api/dsp/upload", [](Context&) -> HandlerResult {
                    return std::unexpected(HttpError{500, Json("never runs"), {}});
                }, RouteOptions{.streaming_body = true}); !st) return st;
            if (auto st = routes.add(methods(Method::post), "/api/dsp/capped", [](Context& ctx) -> HandlerResult {
                    auto body = ctx.json_object();
                    if (!body) return std::unexpected(body.error());
                    return Reply(JsonReply{Json::object({{"ok", true}}), 200, {}});
                }, RouteOptions{.max_body = 1024}); !st) return st;
            if (auto st = routes.get("/api/dsp/big", [](Context&) -> HandlerResult {
                    return Reply(JsonReply{Json::object({{"pad", std::string(200 * 1024, 'x')}}), 200, {}});
                }); !st) return st;
            if (auto st = routes.get("/api/dsp/slow", [](Context&) -> HandlerResult {
                    std::this_thread::sleep_for(std::chrono::milliseconds(800));
                    return Reply(JsonReply{Json::object({{"late", true}}), 200, {}});
                }); !st) return st;
            if (auto st = routes.get("/api/dsp/licensed", who_answers); !st) return st;
            if (auto st = routes.get("/api/dsp/locked", who_answers); !st) return st;
            if (auto st = svc.set_request_gate([](const Context& ctx) -> std::optional<JsonReply> {
                    if (ctx.path() == "/api/dsp/licensed") return JsonReply{Json::object({{"detail", "A licence is required."}}), 402, {}};
                    return std::nullopt;
                }); !st) return st;
            return svc.set_response_gate([](const Context& ctx) -> std::optional<RawReply> {
                if (ctx.path() != "/api/dsp/locked") return std::nullopt;
                RawReply r;
                r.status = 303;
                r.headers.emplace_back("Location", "/lock");
                return r;
            });
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}

const Feature& failing_install_feature() {
    static const Feature f{.name = "dsp_broken", .order = 200, .policy = {}, .schema = {},
                           .install = [](Routes&, Services&) -> Status { return astrala::fail("internal", "boom"); },
                           .startup = {}, .shutdown = {}, .maintenance = {}};
    return f;
}

const Json kServerCfg = Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}});

Principal with_via(Principal p, Via via) {
    p.via = via;
    if (via == Via::api_key) p.key = astrala::app::KeyScope{};
    return p;
}
int status_of(const astrala::Result<astrala::app::DispatchReply>& r) { return r ? r->status : -r.error().status; }
}   // namespace

TEST(dispatch_role_table) {
    TestApp app({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .name = "dsp_roles"});
    REQUIRE(app.ok());
    auto& svc = app.services();
    {
        std::lock_guard lock(astrala::testing::disabled_mutex());
        astrala::testing::disabled_ids().push_back("gone1");
    }
    const Principal user = user_person(), builder = someone(Role::builder, "b1"), admin = admin_person();
    const Principal key = with_via(user_person(), Via::api_key), run = with_via(user_person(), Via::run);
    const Principal admin_run = with_via(admin_person(), Via::run), gone = someone(Role::admin, "gone1");
    Principal anonymous;
    const Principal web = with_via(user_person(), Via::web_key);
    struct Row { const char* method; const char* path; int user, builder, admin, key, run, admin_run, gone, anon, web; };
    // >0: the reply status; <0: refused before running, with that status.
    const Row rows[] = {
        {"GET", "/api/dsp/user", 200, 200, 200, 403, 200, 200, -403, -401, -403},
        {"GET", "/api/dsp/builder", 403, 200, 200, 403, 403, 200, -403, -401, -403},
        {"GET", "/api/dsp/admin", 403, 403, 200, 403, 403, 200, -403, -401, -403},
        {"GET", "/api/dsp/public", 200, 200, 200, 403, 200, 200, -403, -401, -403},
        {"POST", "/api/dsp/user", 200, 200, 200, 403, 403, 403, -403, -401, -403},
        {"POST", "/api/dsp/public", 200, 200, 200, 403, 403, 403, -403, -401, -403},
        {"GET", "/api/dsp/nothing-here", 403, 403, 404, 403, 403, 404, -403, -401, -403},   // unknown: admin-only
    };
    std::string table = "\n  route | user builder admin key run admin_run gone anon web\n";
    for (const Row& r : rows) {
        const int got[] = {status_of(svc.dispatch(user, r.method, r.path)), status_of(svc.dispatch(builder, r.method, r.path)),
                           status_of(svc.dispatch(admin, r.method, r.path)), status_of(svc.dispatch(key, r.method, r.path)),
                           status_of(svc.dispatch(run, r.method, r.path)), status_of(svc.dispatch(admin_run, r.method, r.path)),
                           status_of(svc.dispatch(gone, r.method, r.path)), status_of(svc.dispatch(anonymous, r.method, r.path)),
                           status_of(svc.dispatch(web, r.method, r.path))};
        const int want[] = {r.user, r.builder, r.admin, r.key, r.run, r.admin_run, r.gone, r.anon, r.web};
        table += std::format("  {} {} |", r.method, r.path);
        for (std::size_t i = 0; i < std::size(got); ++i) {
            table += std::format(" {}", got[i]);
            if (got[i] != want[i])
                ::astrala::test::report("dispatch role", std::format("{} {} column {}: got {} want {}", r.method, r.path, i, got[i], want[i]),
                                        std::source_location::current());
        }
        table += "\n";
    }
    std::fputs(table.c_str(), stderr);
    // The handler sees the caller as me(), marked internal; a POST body arrives as JSON.
    auto me = svc.dispatch(builder, "GET", "/api/dsp/user", Json::object({{"q", "a b&c"}, {"n", 3}, {"skip", Json()}}));
    REQUIRE(me.has_value());
    CHECK_EQ(me->json()["me"].str(), std::string("b1"));
    CHECK(me->json()["internal"].bool_or(false));
    CHECK_EQ(me->json()["query"].str(), std::string("q=a+b%26c&n=3"));
    CHECK_EQ(me->content_type, std::string("application/json"));
    auto echo = svc.dispatch(user, "POST", "/api/dsp/user", Json::object(), Json::object({{"x", 1}}));
    REQUIRE(echo.has_value());
    CHECK_EQ(echo->json()["echo"]["x"].int_or(0), std::int64_t{1});
    CHECK(!svc.dispatch(user, "GET", "/api/dsp/user", Json::array()).has_value());                       // query shape
    CHECK(!svc.dispatch(user, "GET", "/api/dsp/user", Json::object({{"a", Json::object()}})).has_value());
    CHECK_EQ(status_of(svc.dispatch(user, "OPTIONS", "/api/dsp/user")), -405);
    {
        std::lock_guard lock(astrala::testing::disabled_mutex());
        astrala::testing::disabled_ids().clear();
    }
}

TEST(dispatch_path_shapes_decide_on_one_path) {
    // Every shape answers in-process exactly as it answers over HTTP for the same principal (one parser, one
    // normaliser, one guard), and the guard and the router decided on one string. Shapes no HTTP path could carry
    // as a path ('?', '#', space, controls, relative) are refused by dispatch before parsing.
    TestApp as_user({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .principal = user_person(), .name = "dsp_paths_u"});
    TestApp as_admin({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .principal = admin_person(), .name = "dsp_paths_a"});
    REQUIRE(as_user.ok() && as_admin.ok());
    std::mutex m;
    std::vector<astrala::app::GuardTrace> traces;   // guarded by m
    astrala::app::set_guard_trace([&](const astrala::app::GuardTrace& t) {
        std::lock_guard lock(m);
        traces.push_back(t);
    });
    const char* shapes[] = {"/api/dsp/user/../admin", "/api/dsp/x/%2e%2e/admin", "/api/dsp/./admin", "/api/dsp//admin",
                            "/api/dsp/admin/", "/api/dsp%2fadmin", "/api/dsp/admin%2f", "/API/dsp/admin", "/api/dsp/admin/.",
                            "/api/dsp/user/../../dsp/admin", "/api/dsp/%2e%2e/dsp/admin", "/api/dsp/admin%00", "/api/dsp/admin;x=1",
                            "//api/dsp/admin", "/api/dsp/.%2e/dsp/admin", "/api/dsp/user%5c..%5cadmin"};
    std::string table = "\n  shape | user http/dispatch | admin http/dispatch\n";
    for (const char* shape : shapes) {
        int got[4] = {};
        int i = 0;
        for (TestApp* a : {&as_user, &as_admin}) {
            const Principal who = a == &as_user ? user_person() : admin_person();
            got[i++] = a->get(shape, "Accept: application/json\r\n").status;
            {
                std::lock_guard lock(m);
                traces.clear();
            }
            got[i++] = status_of(a->services().dispatch(who, "GET", shape));
            std::lock_guard lock(m);
            for (const auto& t : traces) {
                CHECK_EQ(t.policy_path, t.router_path);
                if (!t.route_pattern.empty()) CHECK(t.need == a->services().policy().required_role("GET", t.router_path));
            }
        }
        table += std::format("  {} | {}/{} | {}/{}\n", shape, got[0], got[1], got[2], got[3]);
        if (std::abs(got[0]) != std::abs(got[1]) || std::abs(got[2]) != std::abs(got[3]))   // %00: HTTP 400 = refused 400
            ::astrala::test::report("dispatch path differs from HTTP", shape, std::source_location::current());
    }
    std::fputs(table.c_str(), stderr);
    for (const char* bad : {"/api/dsp/admin?x=1", "/api/dsp/admin#x", "/api/dsp/ad min", "api/dsp/admin", "/api/dsp/\x01", ""}) {
        auto r = as_admin.services().dispatch(admin_person(), "GET", bad);
        CHECK(!r && r.error().status == 400);
    }
    astrala::app::set_guard_trace({});
}

TEST(dispatch_recursion_is_bounded) {
    g_dispatch_deepest = 0;
    TestApp app({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .name = "dsp_self"});
    REQUIRE(app.ok());
    auto r = app.services().dispatch(user_person(), "GET", "/api/dsp/self");
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    const Json outer = r->json();
    CHECK_EQ(outer["inner_status"].int_or(0), std::int64_t{200});              // depth 2 ran
    CHECK_EQ(outer["inner"]["inner_error"].str(), std::string("loop"));        // depth 3 refused
    CHECK_EQ(g_dispatch_deepest.load(), astrala::app::kDispatchMaxDepth);
    // Over HTTP the same route starts at depth 1 (the network request is not a dispatch).
    g_dispatch_deepest = 0;
    TestApp http_app({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .principal = user_person(), .name = "dsp_self_http"});
    REQUIRE(http_app.ok());
    CHECK_EQ(http_app.get("/api/dsp/self").status, 200);
    CHECK_EQ(g_dispatch_deepest.load(), astrala::app::kDispatchMaxDepth + 1);
}

TEST(dispatch_refuses_streams_uploads_and_limits) {
    TestApp app({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .name = "dsp_limits"});
    REQUIRE(app.ok());
    auto& svc = app.services();
    const Principal u = user_person();
    auto stream = svc.dispatch(u, "GET", "/api/dsp/stream");
    CHECK(!stream && stream.error().code == "unsupported");
    auto upload = svc.dispatch(u, "POST", "/api/dsp/upload", Json::object(), Json::object());
    CHECK(!upload && upload.error().code == "unsupported");
    // Body over the route's cap: the pipeline's 413, by the same code as over HTTP.
    CHECK_EQ(status_of(svc.dispatch(u, "POST", "/api/dsp/capped", Json::object(), Json::object({{"pad", std::string(4096, 'x')}}))), 413);
    CHECK_EQ(status_of(svc.dispatch(u, "POST", "/api/dsp/capped", Json::object(), Json::object({{"pad", "small"}}))), 200);
    // The general cap: a re-checked principal gets the configured cap (25 MB), not the 1 MB anonymous one; over it, 413.
    CHECK_EQ(status_of(svc.dispatch(u, "POST", "/api/dsp/user", Json::object(), Json::object({{"pad", std::string(2 * 1024 * 1024, 'x')}}))), 200);
    CHECK_EQ(status_of(svc.dispatch(u, "POST", "/api/dsp/user", Json::object(), Json::object({{"pad", std::string(26 * 1024 * 1024, 'x')}}))), 413);
    // Reply cap.
    auto big = svc.dispatch(u, "GET", "/api/dsp/big", Json::object(), Json(), DispatchOptions{.max_reply_bytes = 100 * 1024});
    CHECK(!big && big.error().code == "reply_too_large");
    CHECK_EQ(status_of(svc.dispatch(u, "GET", "/api/dsp/big")), 200);
    // Time limit: the caller gets 504; the handler finishes on its worker.
    auto slow = svc.dispatch(u, "GET", "/api/dsp/slow", Json::object(), Json(), DispatchOptions{.time_limit = std::chrono::milliseconds(100)});
    CHECK(!slow && slow.error().code == "timeout" && slow.error().status == 504);
    CHECK_EQ(status_of(svc.dispatch(u, "GET", "/api/dsp/slow")), 200);
    // Licence gate and lock gate apply as over HTTP.
    CHECK_EQ(status_of(svc.dispatch(u, "GET", "/api/dsp/licensed")), 402);
    auto locked = svc.dispatch(u, "GET", "/api/dsp/locked");
    REQUIRE(locked.has_value());
    CHECK_EQ(locked->status, 303);
    bool to_lock = false;
    for (const auto& [k, v] : locked->headers) to_lock = to_lock || (astrala::http::iequals(k, "location") && v == "/lock");
    CHECK(to_lock);
}

TEST(dispatch_internal_marker_is_unreachable_from_the_network) {
    TestApp app({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .principal = user_person(), .name = "dsp_net"});
    REQUIRE(app.ok());
    for (const char* target : {"/api/dsp/user", "/api/dsp/user?internal=1&dispatch=1&via=run"}) {
        for (const char* head : {"", "X-Astrala-Internal: 1\r\n", "X-Internal: true\r\nX-Dispatch-Depth: 0\r\n",
                                 "Cookie: internal=1; astrala_internal=1\r\n"}) {
            auto r = app.get(target, head);
            CHECK_EQ(r.status, 200);
            CHECK(!r.json()["internal"].bool_or(true));
        }
    }
    auto inside = app.services().dispatch(user_person(), "GET", "/api/dsp/user");
    REQUIRE(inside.has_value());
    CHECK(inside->json()["internal"].bool_or(false));
}

TEST(dispatch_access_line_is_marked_internal) {
    TestApp app({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .name = "dsp_log"});
    REQUIRE(app.ok());
    LogCapture cap(app.folder() + "/access.log");
    (void)app.services().dispatch(user_person(), "GET", "/api/dsp/user", Json::object({{"token", "s3cret-value"}}));
    (void)app.services().dispatch(user_person(), "GET", "/api/dsp/admin");
    access_of(app).flush_for_test();
    const std::string text = cap.text();
    CHECK_EQ(count_of(text, "internal - \"GET /api/dsp/user?token="), std::size_t{1});
    CHECK_EQ(count_of(text, "internal - \"GET /api/dsp/admin HTTP/1.1\" 403"), std::size_t{1});
    CHECK(text.find("s3cret-value") == std::string::npos);
}

TEST(dispatch_concurrent) {
    TestApp app({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .name = "dsp_conc"});
    REQUIRE(app.ok());
    std::atomic<int> ok{0}, bad{0};
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                const Principal p = t % 2 == 0 ? user_person() : admin_person();
                for (int i = 0; i < 25; ++i) {
                    auto r = app.services().dispatch(p, i % 3 == 0 ? "POST" : "GET", "/api/dsp/user", Json::object(), Json::object({{"i", i}}));
                    (r && r->status == 200 ? ok : bad).fetch_add(1);
                }
            });
        }
    }
    CHECK_EQ(ok.load(), 200);
    CHECK_EQ(bad.load(), 0);
}

TEST(feature_loaded_names_installed_features) {
    TestApp app({.features = {&dispatch_feature(), &failing_install_feature()}, .name = "dsp_loaded"});
    REQUIRE(app.ok());
    CHECK(app.services().feature_loaded("dsp"));
    CHECK(!app.services().feature_loaded("dsp_broken"));   // install failed
    CHECK(!app.services().feature_loaded("nothing"));
}

// ---- item 33: a critical feature that fails stops the server from serving -----------------------------------------

namespace {
std::atomic<int> g_probe_runs{0}, g_starter_started{0}, g_starter_stopped{0}, g_late_started{0}, g_crit_stopped{0};

constexpr PolicyRule kProbePolicy[] = {
    {methods(Method::get), R"(^/api/probe$)", Role::user},
    {methods(Method::post), R"(^/v1/chat/completions$)", Role::public_},
    {methods(Method::post) | methods(Method::get), R"(^/mcp$)", Role::public_},
    {methods(Method::get), R"(^/a/[^/]+$)", Role::public_},
    {methods(Method::get), R"(^/ws/probe$)", Role::public_},
};
HandlerResult probe_ran(Context&) {
    g_probe_runs.fetch_add(1);
    return Reply(JsonReply{Json::object({{"ran", true}}), 200, {}});
}
const Feature& probe_feature() {
    static const Feature f{
        .name = "probe", .order = 300, .policy = kProbePolicy, .schema = {},
        .install = [](Routes& routes, Services&) -> Status {
            if (auto st = routes.get("/api/probe", probe_ran); !st) return st;
            if (auto st = routes.post("/v1/chat/completions", probe_ran); !st) return st;
            if (auto st = routes.add(methods(Method::get) | methods(Method::post), "/mcp", probe_ran); !st) return st;
            if (auto st = routes.get("/a/{slug}", probe_ran); !st) return st;
            return routes.get("/ws/probe", probe_ran);
        },
        .startup = [](Services&) -> Status {
            g_late_started.fetch_add(1);
            return {};
        },
        .shutdown = {}, .maintenance = {},
    };
    return f;
}
const Feature& starter_feature() {
    static const Feature f{.name = "starter", .order = 50, .policy = {}, .schema = {},
                           .install = [](Routes&, Services&) -> Status { return {}; },
                           .startup = [](Services&) -> Status { g_starter_started.fetch_add(1); return {}; },
                           .shutdown = [](Services&) -> Status { g_starter_stopped.fetch_add(1); return {}; },
                           .maintenance = {}};
    return f;
}
Feature critical_variant(std::string_view name, int how) {   // 0 install error, 1 startup error, 2 startup throws 42, 3 install throws
    Feature f{.name = name, .order = 100, .policy = {}, .schema = {},
              .install = [how](Routes& routes, Services&) -> Status {
                  // A route registered before the failure: rolled back, never reachable.
                  if (auto st = routes.get("/api/guard/own", probe_ran); !st) return st;
                  if (how == 0) return astrala::fail("internal", "guard tables missing");
                  if (how == 3) throw 7;
                  return {};
              },
              .startup = [how](Services&) -> Status {
                  if (how == 1) return astrala::fail("internal", "guard model missing");
                  if (how == 2) throw 42;
                  return {};
              },
              .shutdown = [](Services&) -> Status { g_crit_stopped.fetch_add(1); return {}; }, .maintenance = {}};
    f.critical = true;
    return f;
}

void expect_refusing(TestApp& app, std::string_view feature, bool local) {
    const std::string msg = std::format("Astrala could not start a required part: {}. See the log.", feature);
    struct Probe { const char* method; const char* target; const char* head; };
    const Probe probes[] = {
        {"GET", "/api/probe", ""}, {"POST", "/v1/chat/completions", "Content-Type: application/json\r\n"},
        {"POST", "/mcp", "Content-Type: application/json\r\n"}, {"GET", "/mcp", ""}, {"GET", "/a/some-agent", ""},
        {"GET", "/ws/probe", "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"},
        {"GET", "/", "Accept: text/html\r\n"}, {"GET", "/api/guard/own", ""}, {"GET", "/api/settings", ""},
        {"GET", "/static/app.js", ""}, {"GET", "/nothing/here", ""},
    };
    for (const Probe& p : probes) {
        auto r = astrala::testing::http_request(app.port(), p.method, p.target, p.method[0] == 'P' ? "{}" : "", p.head);
        // A websocket upgrade the app did not accept is answered 403 by the HTTP layer (uvicorn's answer), after
        // the pipeline refused it: refused all the same, and no handler ran (checked below).
        if (std::string_view(p.target) == "/ws/probe") {
            CHECK_EQ(r.status, 403);
            continue;
        }
        if (r.status != 503 || r.body != msg)
            ::astrala::test::report("not refused", std::format("{} {} -> {} {}", p.method, p.target, r.status, r.body.substr(0, 80)),
                                    std::source_location::current());
    }
    auto health = app.get("/healthz");
    CHECK_EQ(health.status, 503);
    CHECK_EQ(health.json()["error"].str(), msg);
    CHECK_EQ(app.get("/readyz").status, 503);
    auto status = app.get("/api/status");
    if (local) {
        CHECK_EQ(status.status, 200);
        CHECK(status.json()["features"]["errors"].contains(std::string(feature)));
    } else {
        CHECK_EQ(status.status, 503);
    }
    auto d = app.services().dispatch(admin_person(), "GET", "/api/probe");
    CHECK(!d && d.error().status == 503 && d.error().message == msg);
    CHECK_EQ(g_probe_runs.load(), 0);   // no handler ran
    CHECK_EQ(g_late_started.load(), 0); // no later feature started
}
}   // namespace

TEST(critical_feature_failing_refuses_every_route) {
    for (int how : {0, 1, 2, 3}) {
        for (bool local : {true, false}) {
            g_probe_runs = 0;
            g_starter_started = g_starter_stopped = g_late_started = g_crit_stopped = 0;
            const Feature crit = critical_variant("guard", how);
            {
                const Json cfg = local ? Json::object() : kServerCfg;
                TestApp app({.features = {&starter_feature(), &crit, &probe_feature()}, .mode = local ? "local" : "server",
                             .config = cfg, .principal = admin_person(),
                             .name = std::format("crit{}{}", how, local ? "l" : "s")});
                REQUIRE(app.ok());
                expect_refusing(app, "guard", local);
                if (how == 1 || how == 2) {   // a startup failure: what had started is shut down again
                    CHECK_EQ(g_starter_started.load(), 1);
                    CHECK_EQ(g_starter_stopped.load(), 1);
                } else {                      // an install failure: nothing starts
                    CHECK_EQ(g_starter_started.load(), 0);
                }
            }
            CHECK(g_starter_stopped.load() <= 1);   // never shut down twice
            // The failing feature's own shutdown: called once after a startup failure (it may have half-started),
            // never after an install failure (it never started).
            CHECK_EQ(g_crit_stopped.load(), (how == 1 || how == 2) ? 1 : 0);
        }
    }
}

TEST(critical_refusals_are_logged_rate_limited) {
    g_probe_runs = 0;
    g_late_started = 0;
    const Feature crit = critical_variant("guard", 0);
    TestApp app({.features = {&crit, &probe_feature()}, .mode = "server", .config = kServerCfg, .principal = admin_person(), .name = "critlog"});
    REQUIRE(app.ok());
    LogCapture cap(app.folder() + "/refusals.log");
    for (int i = 0; i < 20; ++i) CHECK_EQ(app.get("/api/probe").status, 503);
    const std::string text = cap.text();
    CHECK_EQ(count_of(text, "refused 1 request(s): Astrala could not start a required part: guard. See the log."), std::size_t{1});
    CHECK_EQ(count_of(text, "refused "), std::size_t{1});   // the other 19 wait for the next 10-second line
    CHECK(text.find("ERROR") != std::string::npos);
}

TEST(non_critical_failure_keeps_serving) {
    g_probe_runs = 0;
    g_late_started = 0;
    Feature soft = critical_variant("soft", 0);
    soft.critical = false;
    TestApp app({.features = {&soft, &probe_feature()}, .mode = "server", .config = kServerCfg, .principal = admin_person(), .name = "soft"});
    REQUIRE(app.ok());
    CHECK_EQ(app.get("/healthz").status, 200);
    CHECK_EQ(app.get("/api/probe").status, 200);
    CHECK_EQ(app.get("/api/guard/own").status, 404);   // the failed feature's own route is rolled back, as before
    CHECK_EQ(app.get("/api/status").json()["features"]["errors"]["soft"].str(), std::string("install: guard tables missing"));
    CHECK_EQ(g_late_started.load(), 1);
}

TEST(critical_feature_needing_an_unbuilt_package_is_skipped_not_fatal) {
    g_probe_runs = 0;
    static constexpr std::string_view kNeedsMissing[] = {"not_in_this_build"};
    static constexpr std::string_view kNeedsProbe[] = {"probe"};
    Feature needs_missing = critical_variant("guard_x", 0);   // would fail, but is never tried
    needs_missing.needs = kNeedsMissing;
    Feature needs_present = critical_variant("guard_y", 9);   // installs and starts fine
    needs_present.needs = kNeedsProbe;
    TestApp app({.features = {&needs_missing, &needs_present, &probe_feature()}, .mode = "server", .config = kServerCfg,
                 .principal = admin_person(), .name = "needs"});
    REQUIRE(app.ok());
    CHECK_EQ(app.get("/healthz").status, 200);
    CHECK_EQ(app.get("/api/probe").status, 200);
    const Json st = app.get("/api/status").json();
    CHECK_EQ(st["features"]["errors"]["guard_x"].str(), std::string("install: needs feature \"not_in_this_build\", which is not in this build"));
    CHECK(app.services().feature_loaded("guard_y"));
    CHECK(!app.services().feature_loaded("guard_x"));
    // A need that is in the build but failed is not excused: the dependent's own failure counts.
    Feature broken_dep = critical_variant("dep", 0);
    broken_dep.critical = false;
    static constexpr std::string_view kNeedsDep[] = {"dep"};
    Feature dependent = critical_variant("needs_dep", 0);
    dependent.needs = kNeedsDep;
    TestApp app2({.features = {&broken_dep, &dependent, &probe_feature()}, .mode = "server", .config = kServerCfg,
                  .principal = admin_person(), .name = "needs2"});
    REQUIRE(app2.ok());
    CHECK_EQ(app2.get("/healthz").status, 503);
}

// Item 33, the crash path: a critical feature that crashes in a hook takes the whole process down (the item 29 crash
// reporter names it and re-raises), so nothing is ever served unguarded. The child listens; it must die before it
// prints that it is serving.
TEST(critical_feature_crash_never_serves) {
    if (const char* child = std::getenv("ASTRALA_TEST_CRASH_CHILD"); child && std::string_view(child) == "2") {
        astrala::app::install_crash_reporter();
        Feature crit = crashes_feature();
        crit.critical = true;
        TestApp app({.features = {&crit, &probe_feature()}, .name = "crasher"});
        std::fputs("SERVING\n", stderr);
        std::_Exit(app.ok() ? 0 : 3);
    }
    const auto [status, out] = spawn_self("critical_feature_crash_never_serves", "ASTRALA_TEST_CRASH_CHILD=2");
    CHECK(WIFSIGNALED(status));
    CHECK(out.find("SERVING") == std::string::npos);
    CHECK(out.find("crashed in the startup hook of feature \"crasher\"") != std::string::npos);
}

// The core's own critical choices: "auth" only in server mode, "license" always, and only when in the build.
TEST(core_critical_choices) {
    for (const bool server : {false, true}) {
        Feature auth_like = critical_variant("auth", 0);
        auth_like.critical = false;   // the package has not marked it: the core does, in server mode
        TestApp app({.features = {&auth_like, &probe_feature()}, .mode = server ? "server" : "local",
                     .config = server ? kServerCfg : Json::object(), .principal = admin_person(),
                     .name = server ? "coreauth-s" : "coreauth-l"});
        REQUIRE(app.ok());
        CHECK_EQ(app.get("/healthz").status, server ? 503 : 200);
        Feature lic = critical_variant("license", 1);
        lic.critical = false;
        TestApp app2({.features = {&lic, &probe_feature()}, .mode = server ? "server" : "local",
                      .config = server ? kServerCfg : Json::object(), .principal = admin_person(),
                      .name = server ? "corelic-s" : "corelic-l"});
        REQUIRE(app2.ok());
        CHECK_EQ(app2.get("/healthz").status, 503);
    }
}

// ---- item 34: DispatchOptions::key_may_use_app_routes (a narrow opt-in, only for API keys) ------------------------

TEST(dispatch_key_opt_in_skips_only_the_app_surface_rule) {
    TestApp app({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .name = "dsp_keyopt"});
    REQUIRE(app.ok());
    auto& svc = app.services();
    const Principal key_user = with_via(user_person(), Via::api_key);
    const Principal key_admin = with_via(admin_person(), Via::api_key);
    const astrala::app::DispatchOptions opt_in{.key_may_use_app_routes = true};
    const auto code = [&](const Principal& p, std::string_view m, std::string_view path, const astrala::app::DispatchOptions& o) {
        auto r = svc.dispatch(p, m, path, Json::object(), m == "GET" ? Json() : Json::object(), o);
        return r ? r->status : -r.error().status;
    };
    // Default false: today's 403 with today's text.
    CHECK_EQ(astrala::app::DispatchOptions{}.key_may_use_app_routes, false);
    auto refused = svc.dispatch(key_user, "GET", "/api/dsp/user");
    REQUIRE(refused.has_value());
    CHECK_EQ(refused->status, 403);
    CHECK_EQ(refused->json()["detail"].str(), std::string("API keys work on /v1 and /ollama only. Sign in to use the app."));
    // Opted in: an ordinary app route the key's account role allows; the handler still sees an API key.
    auto ok = svc.dispatch(key_user, "GET", "/api/dsp/user", Json::object(), Json(), opt_in);
    REQUIRE(ok.has_value());
    CHECK_EQ(ok->status, 200);
    CHECK_EQ(ok->json()["via"].str(), std::string("api_key"));
    CHECK_EQ(ok->json()["internal"].bool_or(false), true);
    // Everything else still holds.
    CHECK_EQ(code(key_user, "GET", "/api/dsp/admin", opt_in), 403);         // role policy for the key's account
    CHECK_EQ(code(key_admin, "GET", "/api/dsp/admin", opt_in), 200);
    CHECK_EQ(code(key_user, "GET", "/api/dsp/licensed", opt_in), 402);      // licence gate
    CHECK_EQ(code(key_user, "GET", "/api/dsp/locked", opt_in), 303);        // app lock
    CHECK_EQ(code(key_user, "POST", "/api/dsp/capped", opt_in), 200);
    // No effect for any other principal kind.
    const Principal web = with_via(user_person(), Via::web_key);
    CHECK_EQ(code(web, "GET", "/api/dsp/user", opt_in), -403);              // a web key: refused before anything
    const Principal run = with_via(user_person(), Via::run);
    CHECK_EQ(code(run, "POST", "/api/dsp/user", opt_in), 403);              // the run rule stays
    CHECK_EQ(code(user_person(), "GET", "/api/dsp/user", opt_in), 200);
    // A disabled account (the key's owner) is refused whatever the option says.
    {
        std::lock_guard lock(astrala::testing::disabled_mutex());
        astrala::testing::disabled_ids().push_back(user_person().id);
    }
    CHECK_EQ(code(key_user, "GET", "/api/dsp/user", opt_in), -403);
    {
        std::lock_guard lock(astrala::testing::disabled_mutex());
        std::erase(astrala::testing::disabled_ids(), user_person().id);
    }
}

TEST(dispatch_key_opt_in_access_line_says_so) {
    TestApp app({.features = {&dispatch_feature()}, .mode = "server", .config = kServerCfg, .name = "dsp_keylog"});
    REQUIRE(app.ok());
    LogCapture cap(app.folder() + "/access.log");
    const astrala::app::DispatchOptions opt_in{.key_may_use_app_routes = true};
    (void)app.services().dispatch(with_via(user_person(), Via::api_key), "GET", "/api/dsp/user", Json::object(), Json(), opt_in);
    (void)app.services().dispatch(user_person(), "GET", "/api/dsp/builder", Json::object(), Json(), opt_in);   // not a key
    (void)app.services().dispatch(with_via(user_person(), Via::api_key), "GET", "/api/dsp/public");            // not opted in
    access_of(app).flush_for_test();
    const std::string text = cap.text();
    CHECK_EQ(count_of(text, "internal(key) - \"GET /api/dsp/user HTTP/1.1\" 200"), std::size_t{1});
    CHECK_EQ(count_of(text, "internal - \"GET /api/dsp/builder HTTP/1.1\" 403"), std::size_t{1});
    CHECK_EQ(count_of(text, "internal - \"GET /api/dsp/public HTTP/1.1\""), std::size_t{1});
    CHECK_EQ(count_of(text, "internal(key)"), std::size_t{1});
}
