// Port of tests/integration/test_engines_server.py, RE-SPECIFIED for the no-Python app (.scratch/NOPY.md, owner's
// decision 2026-12-10): the engines (llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp) ship inside the app as
// one program, astrala-engine, and there are no in-app engine or package upgrades. Settings -> Engines is the
// component list (attribution) plus the maintainer's version checks against a local fake index; every install,
// preview, llama.cpp setup and runtime switch is refused with "ships with the app" (or "link only"), the only
// llama.cpp runtime is "bundled", and the self-restart still works. Server mode: admin-only, and changes are off
// unless [updates] allow = true.
//
// What the Python test asserted and why it changed: the Python component updater (pip into a throwaway venv,
// automatic rollback, llama.cpp runtime download / SHA-256 verify / select, the pinned first-run setup) no longer
// exists; ASTRALA_ENGINES_PYTHON, ASTRALA_ENGINES_RUNTIMES and ASTRALA_ENGINES_LLAMA_PIN are not read any more. Each
// test keeps its Python name and now asserts that the removed path is refused cleanly and leaves nothing behind.
// The fake index is the kit's FakeIndex (tests/engines_fake_index.py): any GitHub repository other than llama.cpp
// answers one release, v1.2.3.
#include <unistd.h>

#include <algorithm>

#include "kit/fake_feeds.hpp"

#include "i2_common.hpp"

using namespace i2;

namespace {

// Where the Python app put downloaded llama.cpp runtimes; the server must never write there now.
stdfs::path RUNTIMES() { return scratch_owner_dir() / "engines-runtimes"; }

constexpr std::string_view kShips = "ships with Astrala";

struct S_ {
    std::unique_ptr<FakeIndex> idx;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Client> c;
    ~S_() {
        c.reset();
        if (srv) srv->stop();
        if (idx) idx->stop();
    }
};

S_& S() {
    return fixture<S_>("S", [] {
        auto s = std::make_shared<S_>();
        s->idx = std::make_unique<FakeIndex>();
        std::error_code ec;
        stdfs::remove_all(RUNTIMES(), ec);
        // The variables of the removed updater are still passed: the server must ignore them.
        s->srv = std::make_unique<Server>(make_data("engines-local", {.lfm = false}),
                                          ServerOptions{.env = {{"ASTRALA_ENGINES_FAKE_INDEX", s->idx->base()},
                                                                {"ASTRALA_ENGINES_RUNTIMES", RUNTIMES().string()},
                                                                {"ASTRALA_ENGINES_LLAMA_PIN", "b7000"},
                                                                {"ASTRALA_MAINTAINER", "1"}}});
        s->srv->start();
        s->c = std::make_unique<Client>(s->srv->base(), HttpOptions{.timeout = 120});
        return s;
    });
}

Json find_id(const Json& list, std::string_view cid) {
    for (const auto& x : list.items())
        if (x["id"].str() == cid) return x;
    fail(std::format("StopIteration: no component {}", cid));
}

Json comp(Client& c, std::string_view cid) { return find_id(c.get("/api/engines")["components"], cid); }

bool says(const Response& r, std::string_view text) { return r.text.find(text) != std::string::npos; }

// The llama.cpp setup state every route reports: nothing to install, the reason shown in the UI.
void check_llama_state(const Json& st) {
    ASSERT_MSG(st["pin"] == Json("astrala-engine") && st["can_install"] == Json(false) && st["job"].is_null(), st.dump());
    ASSERT_MSG(st["reason"].str().find(kShips) != std::string::npos, st.dump());
    REQUIRE(st["available"].is_bool());
}

}   // namespace

TEST(test_list) {
    auto& c = *S().c;
    const Json data = c.get("/api/engines");
    REQUIRE(data["maintainer"] == Json(true));
    std::set<std::string> idset;
    for (const auto& x : data["components"].items()) idset.insert(x["id"].str());
    for (const char* k : {"llama-cpp", "whisper-cpp", "stable-diffusion-cpp", "acestep-cpp", "mermaid", "katex", "ollama", "lmstudio"})
        ASSERT_MSG(idset.contains(k), k);
    // MLX, the Python runtime and the Python packages are gone from the list
    for (const char* k : {"mlx", "mlx-lm", "mlx-vlm", "fastapi", "python", "ddgs", "uvicorn"}) ASSERT_MSG(!idset.contains(k), k);
    REQUIRE(data["policy"]["can_change"] == Json(true));
    check_llama_state(data["llama"]);
    const Json llama = comp(c, "llama-cpp");
    REQUIRE(llama["repo"] == Json("https://github.com/ggml-org/llama.cpp") && llama["kind"] == Json("Model runtimes"));
    // installed exactly when astrala-engine is found (a dev build without the engines has none)
    if (llama["installed"].truthy()) REQUIRE(llama["note"] == Json("astrala-engine"));
    else REQUIRE(llama["note"] == Json("not installed"));
    REQUIRE(data["llama"]["available"] == Json(llama["installed"].truthy()));
    for (const auto& x : data["components"].items()) {
        ASSERT_MSG(x["updatable"] == Json(false), x.dump());   // nothing can be changed from here
        if (x["kind"] == Json("Model runtimes")) ASSERT_MSG(!x["checkable"].truthy(), x.dump());
    }
    REQUIRE(comp(c, "mermaid")["installed"] == Json("12.4.1"));
    REQUIRE(col(data["runtimes"], "tag") == std::vector<std::string>{"bundled"});
    REQUIRE(data["job"].is_null());
}

TEST(test_check_and_install_upgrade_downgrade) {
    auto& c = *S().c;
    // the maintainer's version check still works for the components that have a version list
    const Json out = c.post("/api/engines/check", J(R"({"id": "katex"})"));
    const Json d = find_id(out["components"], "katex");
    ASSERT_MSG(d["versions"] == J(R"(["1.2.3"])") && d["latest"] == Json("1.2.3") && d["error"].is_null(), d.dump());
    // the engines have no version list: they are updated with the app
    REQUIRE(c.http().post("/api/engines/check", {.json = J(R"({"id": "llama-cpp"})")}).status_code == 404);
    // removed components are unknown
    for (const char* gone : {"ddgs", "mlx", "python", "requests"}) {
        const Json body = Json::object({{"id", gone}, {"version", "1.0.0"}});
        ASSERT_MSG(c.http().post("/api/engines/check", {.json = Json::object({{"id", gone}})}).status_code == 404, gone);
        ASSERT_MSG(c.http().post("/api/engines/install", {.json = body}).status_code == 404, gone);
        ASSERT_MSG(c.http().post("/api/engines/preview", {.json = body}).status_code == 404, gone);
    }
    // every listed component is link only: install and preview are refused, with or without a listed version
    for (const char* cid : {"katex", "llama-cpp", "whisper-cpp", "stable-diffusion-cpp", "acestep-cpp", "ollama"}) {
        for (const char* v : {"1.2.3", "b7001", "9.9.9"}) {
            const Json body = Json::object({{"id", cid}, {"version", v}});
            const auto r = c.http().post("/api/engines/install", {.json = body});
            ASSERT_MSG(r.status_code == 400 && says(r, "link only"), std::format("{} {} {}", cid, r.status_code, r.text));
            const auto p = c.http().post("/api/engines/preview", {.json = body});
            ASSERT_MSG(p.status_code == 400 && says(p, "link only"), std::format("{} {} {}", cid, p.status_code, p.text));
        }
    }
    REQUIRE(c.http().post("/api/engines/install", {.json = J(R"({"id": "katex", "version": "1.2.3", "url": "https://evil"})")})
                .status_code == 400);
    // input validation is unchanged
    REQUIRE(c.http().post("/api/engines/install", {.json = J(R"({"id": "katex"})")}).status_code == 400);
    REQUIRE(c.http().post("/api/engines/install", {.json = J(R"({"id": 7, "version": "1"})")}).status_code == 400);
    // no job was ever started, and the progress stream ends at once with the (empty) job
    REQUIRE(c.get("/api/engines/job")["job"].is_null());
    std::vector<Json> events;
    (void)c.http().stream_lines("GET", "/api/engines/job/events", {}, [&](std::string_view line) {
        if (starts_with(line, "data: ")) events.push_back(J(line.substr(6)));
        return true;
    });
    // the run envelope (start / done) around one "job" event with no job, and no step or log of any change
    const auto job_ev = std::ranges::find_if(events, [](const Json& e) { return e["type"] == Json("job"); });
    ASSERT_MSG(job_ev != events.end() && (*job_ev)["job"].is_null(), dump_events(events));
    for (const auto& e : events) ASSERT_MSG(e["type"] != Json("step") && e["type"] != Json("log") && !e.contains("state"), dump_events(events));
}

TEST(test_broken_version_rolls_back) {
    // Nothing is installed, so nothing can break or roll back: the history holds no install of any kind.
    auto& c = *S().c;
    const auto r = c.http().post("/api/engines/install", {.json = J(R"({"id": "llama-cpp", "version": "b7001"})")});
    REQUIRE(r.status_code == 400);
    const Json hist = c.get("/api/engines/history")["history"];
    for (const auto& h : hist.items())
        ASSERT_MSG(h["result"] != Json("done") && h["result"] != Json("rolled_back") && h["result"] != Json("failed"), h.dump());
    REQUIRE(c.get("/api/engines/job")["job"].is_null());
    REQUIRE(!path_exists(RUNTIMES()));
}

TEST(test_llama_runtime) {
    auto& c = *S().c;
    // only the llama.cpp inside astrala-engine
    const Json rts = c.get("/api/engines")["runtimes"];
    REQUIRE(rts.size() == 1 && rts[0]["tag"] == Json("bundled") && rts[0]["active"] == Json(true) &&
            rts[0]["path"] == Json("astrala-engine"));
    for (const char* tag : {"b7001", "b7000", "../../etc", "/usr/local/bin", "system"}) {
        const auto r = c.http().post("/api/engines/runtime", {.json = Json::object({{"tag", tag}})});
        ASSERT_MSG(r.status_code == 400 && says(r, std::string(kShips)), std::format("{} {} {}", tag, r.status_code, r.text));
    }
    const Json ok = c.post("/api/engines/runtime", J(R"({"tag": "bundled"})"));
    REQUIRE(col(ok["runtimes"], "tag") == std::vector<std::string>{"bundled"} && ok["runtimes"][0]["active"] == Json(true));
    // the first-run llama.cpp setup has nothing to download
    check_llama_state(c.get("/api/engines/setup-llama"));
    const auto setup = c.http().post("/api/engines/setup-llama", {.json = Json::object()});
    if (c.get("/api/engines/setup-llama")["available"].truthy()) {
        REQUIRE(setup.status_code == 200 && setup.json()["already"] == Json(true));
    } else {
        ASSERT_MSG(setup.status_code == 409 && says(setup, std::string(kShips)), setup.text);
    }
    REQUIRE(!path_exists(RUNTIMES()));
}

TEST(test_audit_rows) {
    auto& s = S();
    if (::access("/usr/bin/sqlite3", X_OK) != 0)   // the Linux build image has no sqlite3 command
        skip("needs the sqlite3 command (/usr/bin/sqlite3), which this system does not have");
    auto r = run_command({"/usr/bin/sqlite3", (s.srv->data() / "astrala.db").string(),
                          "SELECT tool || '|' || ok FROM audit_log WHERE source='engines'"},
                         environ_pairs());
    ASSERT_MSG(r.returncode == 0, r.output);
    std::set<std::string> rows;
    std::size_t p = 0;
    while (p < r.output.size()) {
        auto e = r.output.find('\n', p);
        if (e == std::string::npos) e = r.output.size();
        rows.insert(r.output.substr(p, e - p));
        p = e + 1;
    }
    // checks and the runtime choice are audited, refused switches as failures; no install ever succeeded
    for (const char* t : {"engines.check|1", "engines.runtime|1", "engines.runtime|0", "engines.setup-llama|"})
        ASSERT_MSG(std::ranges::any_of(rows, [&](const std::string& x) { return x.starts_with(t); }), t + std::string(" in ") + r.output);
    REQUIRE(!rows.contains("engines.install|1"));
}

TEST(test_restart) {   // last: the server re-executes itself
#if ASTRALA_WINDOWS
    {
        const auto r = S().c->http().post("/api/engines/restart", {});
        ASSERT_MSG(r.status_code == 409 && r.text.find("not available on Windows") != std::string::npos, r.text);
        return;
    }
#endif
    auto& s = S();
    auto& c = *s.c;
    const Json before = c.get("/api/engines/boot");
    const int pid = s.srv->pid();
    const Json r = c.post("/api/engines/restart");
    REQUIRE(r["restarting"] == Json(true));
    const double t0 = now_s();
    Json after;
    while (now_s() - t0 < 60) {
        try {
            auto got = c.http().get("/api/engines/boot", {.timeout = 2.0});
            if (got.status_code == 200 && got.json()["id"] != before["id"]) {
                after = got.json();
                break;
            }
        } catch (const TransportError&) {
        }
        sleep_s(0.3);
    }
    ASSERT_MSG(after.truthy(), "the server did not come back");
    REQUIRE(after["started"].double_or(0) > before["started"].double_or(0));
    REQUIRE(s.srv->running() && s.srv->pid() == pid);   // same process, re-executed
    REQUIRE(c.get("/api/status")["version"].truthy());
    REQUIRE(col(c.get("/api/engines")["runtimes"], "tag") == std::vector<std::string>{"bundled"});
}

// ------------------------------------------------------------------ server mode

TEST(test_server_mode_roles_and_switch) {
    ServerMode sm("engines-srv");
    sm.server.env().emplace_back("ASTRALA_MAINTAINER", "1");
    sm.start();
    REQUIRE(sm.user_a->http().get("/api/engines").status_code == 403);
    REQUIRE(sm.builder->http().post("/api/engines/restart").status_code == 403);
    const int an = sm.anon->http().get("/api/engines").status_code;
    REQUIRE(an == 401 || an == 403);
    const Json data = sm.admin->get("/api/engines");
    REQUIRE(data["policy"]["can_change"] == Json(false) && data["policy"]["reason"].str().find("allow = true") != std::string::npos);
    REQUIRE(sm.admin->http().post("/api/engines/install", {.json = J(R"({"id": "katex", "version": "1.2.3"})")}).status_code == 403);
    REQUIRE(sm.admin->http().post("/api/engines/restart").status_code == 403);
    REQUIRE(sm.admin->http().post("/api/engines/runtime", {.json = J(R"({"tag": "bundled"})")}).status_code == 403);
    REQUIRE(sm.admin->http().post("/api/engines/setup-llama", {.json = Json::object()}).status_code == 403);
    REQUIRE(sm.admin->http().get("/api/engines/history").status_code == 200);
    sm.stop();
}

TEST(test_server_mode_updates_allowed) {
    ServerMode sm("engines-srv2", {}, Json::object(), "[updates]\nallow = true\n");
    sm.server.env().emplace_back("ASTRALA_MAINTAINER", "1");
    sm.start();
    REQUIRE(sm.admin->get("/api/engines")["policy"]["can_change"] == Json(true));
    REQUIRE(sm.user_a->http().post("/api/engines/runtime", {.json = J(R"({"tag": "bundled"})")}).status_code == 403);
    REQUIRE(sm.admin->http().post("/api/engines/runtime", {.json = J(R"({"tag": "bundled"})")}).status_code == 200);
    REQUIRE(sm.admin->http().post("/api/engines/runtime", {.json = J(R"({"tag": "b7001"})")}).status_code == 400);
    sm.stop();
}

TEST(test_pinned_llama_setup) {
    // The Python first-run path downloaded the pinned llama.cpp tag. Now: without the maintainer switch, the setup
    // state says llama.cpp ships with the app, the pin variable is ignored and nothing is downloaded or written.
    auto& s = S();
    const auto pin_rt = scratch_owner_dir() / "engines-pin-runtimes";
    struct Cleanup {
        stdfs::path p;
        ~Cleanup() {
            std::error_code ec;
            stdfs::remove_all(p, ec);
        }
    } cleanup{pin_rt};
    {
        std::error_code ec;
        stdfs::remove_all(pin_rt, ec);
    }
    Server srv(make_data("engines-pin", {.lfm = false}),
               {.env = {{"ASTRALA_ENGINES_FAKE_INDEX", s.idx->base()}, {"ASTRALA_ENGINES_RUNTIMES", pin_rt.string()},
                        {"ASTRALA_ENGINES_LLAMA_PIN", "b7000"}}});
    srv.start();
    Client c(srv.base());
    const Json st = c.get("/api/engines/setup-llama");
    check_llama_state(st);
    REQUIRE(c.http().post("/api/engines/check", {.json = Json::object()}).status_code == 404);   // maintainer tools are off here
    REQUIRE(c.http().get("/api/engines/history").status_code == 404);
    const auto setup = c.http().post("/api/engines/setup-llama", {.json = Json::object()});
    if (st["available"].truthy()) REQUIRE(setup.status_code == 200 && setup.json()["already"] == Json(true));
    else ASSERT_MSG(setup.status_code == 409 && says(setup, std::string(kShips)), setup.text);
    // the attribution list: components without version details, no runtimes, no job
    const Json data = c.get("/api/engines");
    REQUIRE(data["maintainer"] == Json(false) && data["components"].truthy());
    REQUIRE(!data.contains("runtimes") && !data.contains("job"));
    for (const auto& x : data["components"].items()) ASSERT_MSG(!x.contains("versions") && !x.contains("updatable"), x.dump());
    REQUIRE(!path_exists(pin_rt));
    srv.stop();
}

KIT_MAIN
