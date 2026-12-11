// Port of tests/integration/test_appx_server.py: service worker and manifest headers + CSP, the shell's scripts, the
// app lock refusing API calls (local mode), per-user preferences and role checks (server mode), launch-at-login in a
// scratch folder. The plist is read with macOS plutil (plistlib in Python).
#include "i1_util.hpp"

using namespace astrala::kit;
using namespace i1;

namespace {

struct Local {
    std::unique_ptr<Server> srv;
    std::unique_ptr<Http> c;
    stdfs::path agents_dir;
    ~Local() {
        if (srv) srv->stop();
    }
};
Local& local() {
    return fixture<Local>("local", [] {
        auto w = std::make_shared<Local>();
        const auto data = make_data("appx-local", {.lfm = false});
        w->agents_dir = data / "LaunchAgents";
        w->srv = std::make_unique<Server>(data, ServerOptions{.env = {{"ASTRALA_LAUNCHAGENTS_DIR", w->agents_dir.string()},
                                                                      {"ASTRALA_NO_LAUNCHCTL", "1"}}});
        w->srv->start();
        w->c = std::make_unique<Http>(w->srv->base(), HttpOptions{.timeout = 30, .follow_redirects = false});
        return w;
    });
}

struct Sm {
    std::unique_ptr<ServerMode> s;
    ~Sm() {
        if (s) s->stop();
    }
};
ServerMode& sm() {
    return *fixture<Sm>("sm", [] {
               auto w = std::make_shared<Sm>();
               w->s = std::make_unique<ServerMode>("appx-sm");
               w->s->start();
               return w;
           }).s;
}

}   // namespace

TEST(test_service_worker_and_manifest_headers) {
    auto& c = *local().c;
    const auto r = c.get("/sw.js");
    REQUIRE(r.status_code == 200);
    REQUIRE(hdr(r, "content-type").starts_with("text/javascript"));
    REQUIRE(hdr(r, "cache-control") == "no-cache");
    REQUIRE(hdr(r, "service-worker-allowed") == "/");
    REQUIRE(hdr(r, "x-content-type-options") == "nosniff");
    REQUIRE(!has(r.text, "__ASTRALA_SW_VERSION__") && has(r.text, "astrala-shell-"));
    const auto m = c.get("/static/manifest.webmanifest");
    REQUIRE(m.status_code == 200 && m.json()["start_url"] == Json("/"));
    const auto off = c.get("/static/offline.html");
    REQUIRE(off.status_code == 200 && has(hdr(off, "content-security-policy"), "script-src 'self'"));
    REQUIRE(!has(off.text, "<script"));   // nothing inline: the strict static policy applies
}

TEST(test_shell_keeps_strict_csp_and_loads_appx) {
    auto& c = *local().c;
    const auto r = c.get("/");
    REQUIRE(r.status_code == 200);
    const std::string csp = hdr(r, "content-security-policy");
    const auto p = csp.find("script-src");
    REQUIRE(p != std::string::npos);   // csp.split("script-src", 1)[1] raises without it
    std::string script = csp.substr(p + 10);
    script = script.substr(0, script.find(';'));
    REQUIRE(!has(script, "'unsafe-inline'"));
    REQUIRE(has(csp, "'nonce-") && hdr(r, "cache-control") == "no-store");
    REQUIRE(has(r.text, "/static/js/appx-boot.js"));
    REQUIRE(has(r.text, "id=\"rail-more\"") && has(r.text, "/static/css/appx.css"));
    for (const char* path : {"/static/js/appx-boot.js", "/static/js/i18n.js", "/static/js/tour.js", "/static/js/applock.js",
                             "/static/locales/ar.json", "/static/whatsnew.json", "/static/css/appx.css"})
        ASSERT_MSG(c.get(path).status_code == 200, path);
}

TEST(test_lock_refuses_api_calls) {
    auto& c = *local().c;
    REQUIRE(c.get("/lock").status_code == 303);   // not locked: back to the app
    REQUIRE(c.put("/api/appx/lock", {.json = obj({{"passphrase", "night sky 42"}, {"enabled", true}, {"idle_minutes", 0}})}).status_code == 200);
    REQUIRE(c.post("/api/appx/lock/lock").json()["locked"] == Json(true));
    struct Finally {
        Http& c;
        bool ok = false;
        ~Finally() {
            (void)c.post("/api/appx/lock/unlock", {.json = obj({{"passphrase", "night sky 42"}})});
            const auto r = c.put("/api/appx/lock", {.json = obj({{"enabled", false}, {"current", "night sky 42"}})});
            CHECK(r.status_code == 200 && r.json()["enabled"] == Json(false));
        }
    } finally{c};
    for (const char* path : {"/api/chats", "/api/settings", "/api/status", "/api/appx/prefs"}) {
        const auto r = c.get(path);
        ASSERT_MSG(r.status_code == 423, path);
    }
    REQUIRE(c.post("/api/chats", {.json = Json::object()}).status_code == 423);
    const auto r = c.get("/");
    REQUIRE(r.status_code == 303 && hdr(r, "location") == "/lock");
    const auto page = c.get("/lock");
    REQUIRE(page.status_code == 200 && has(page.text, "Astrala is locked"));
    REQUIRE(has(hdr(page, "content-security-policy"), "'nonce-") && has(page.text, "src=\"/static/js/applock.js\""));
    REQUIRE(c.post("/api/appx/lock/unlock", {.json = obj({{"passphrase", "wrong one"}})}).status_code == 403);
    REQUIRE(c.get("/api/chats").status_code == 423);
    REQUIRE(c.post("/api/appx/lock/unlock", {.json = obj({{"passphrase", "night sky 42"}})}).status_code == 200);
    REQUIRE(c.get("/api/chats").status_code == 200);
}

TEST(test_launch_at_login_writes_plist_in_scratch) {   // skipif(sys.platform != "darwin"): this suite is macOS only
    auto& l = local();
    auto& c = *l.c;
#if !defined(__APPLE__)
    REQUIRE(c.get("/api/appx/launcher").json()["supported"] == Json(false));
    REQUIRE(c.post("/api/appx/launcher", {.json = obj({{"enabled", true}})}).status_code == 400);
    skip("launch at login is a macOS LaunchAgent (refused here, as checked)");
#endif
    REQUIRE(c.get("/api/appx/launcher").json()["supported"] == Json(true));
    const auto r = c.post("/api/appx/launcher", {.json = obj({{"enabled", true}})});
    REQUIRE(r.status_code == 200 && r.json()["enabled"].truthy());
    const auto conv = run_command({"/usr/bin/plutil", "-convert", "json", "-o", "-", (l.agents_dir / "com.astrala.server.plist").string()},
                                  harness_env({}));
    ASSERT_MSG(conv.returncode == 0, conv.output);
    const Json plist = J(conv.output);
    // Python: [python, server.py, --port N]; the C++ server: [astrala-server, --port N]
    const Json args = plist["ProgramArguments"];
    REQUIRE(ends(nth(args, 1), "server.py") || (ends(nth(args, 0), "astrala-server") && !in_list(args, "--host")));
    REQUIRE(c.post("/api/appx/launcher", {.json = obj({{"enabled", "yes"}})}).status_code == 400);
    REQUIRE(c.post("/api/appx/launcher", {.json = obj({{"enabled", false}})}).json()["enabled"] == Json(false));
    REQUIRE(!path_exists(l.agents_dir / "com.astrala.server.plist"));
}

TEST(test_server_mode_prefs_are_per_user) {
    auto& s = sm();
    REQUIRE(s.user_a->r("PUT", "/api/appx/prefs", obj({{"preset", "midnight"}, {"lang", "ar"}, {"nav_pinned", arr({"compare"})}})).status_code == 200);
    REQUIRE(s.user_b->r("PUT", "/api/appx/prefs", obj({{"preset", "solar"}})).status_code == 200);
    const Json a = s.user_a->r("GET", "/api/appx/prefs").json();
    const Json b = s.user_b->r("GET", "/api/appx/prefs").json();
    REQUIRE(a["preset"] == Json("midnight") && a["lang"] == Json("ar") && a["nav_pinned"] == arr({"compare"}));
    REQUIRE(b["preset"] == Json("solar") && b["lang"] == Json("") && b["nav_pinned"] == Json::array());
    REQUIRE(s.user_a->r("PUT", "/api/appx/prefs", obj({{"preset", "<script>"}})).status_code == 400);
    REQUIRE(s.anon->r("GET", "/api/appx/prefs").status_code == 401);
    REQUIRE(s.without_csrf(*s.user_a)->r("PUT", "/api/appx/prefs", obj({{"preset", "default"}})).status_code == 403);
}

TEST(test_server_mode_roles) {
    auto& s = sm();
    REQUIRE(s.user_a->r("GET", "/api/appx/nav").json()["pages"]["workbench"] == Json(false));
    REQUIRE(s.user_a->r("GET", "/api/appx/badges").status_code == 200);
    REQUIRE(s.user_a->r("PUT", "/api/appx/lock", obj({{"enabled", false}})).status_code == 403);
    REQUIRE(s.admin->r("PUT", "/api/appx/lock", obj({{"enabled", false}})).status_code == 400);   // local mode only
    REQUIRE(s.user_a->r("GET", "/api/appx/lock").json()["available"] == Json(false));
    REQUIRE(s.user_a->r("POST", "/api/appx/launcher", obj({{"enabled", true}})).status_code == 403);
    REQUIRE(s.admin->r("POST", "/api/appx/launcher", obj({{"enabled", true}})).status_code == 400);   // local mode only
    REQUIRE(s.anon->r("GET", "/sw.js").status_code == 200);                                           // public, no user data
    const Json pal = s.user_a->r("GET", "/api/appx/palette", std::nullopt, {.params = {{"hex", "#ff8800"}}}).json();
    REQUIRE(pal["aa"] == Json(true));
    REQUIRE(s.user_a->r("GET", "/api/appx/palette", std::nullopt, {.params = {{"hex", "javascript:"}}}).status_code == 400);
}

KIT_MAIN
