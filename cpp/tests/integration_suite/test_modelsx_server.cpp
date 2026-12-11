// Port of tests/integration/test_modelsx_server.py (slice I4).
// modelsx on real servers (scratch data only, fake backends): fit / route / status, settings (admin-only), arena with
// hidden identities, votes and a per-user leaderboard, notes isolation between users, template render, LoRA
// validation, import refusing arbitrary paths, disk report. Plus one real benchmark and fit calibration with the small
// GGUF (real_model: skipped when the model is not downloaded; run it only through the GPU lock).
#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>

#include "i4_util.hpp"

using namespace astrala::kit;
using namespace i4;

namespace {

const std::string F(FAKE);
const std::string FT(FAKE_TAGS);

struct Sm {
    Fakes fakes;
    std::unique_ptr<ServerMode> server;
    ~Sm() {
        if (server) server->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return *fixture<Sm>("sm", [] {
               auto s = std::make_shared<Sm>();
               s->fakes = start_fakes();
               s->server = std::make_unique<ServerMode>("modelsx-sm", s->fakes.ports);
               s->server->start();
               return s;
           }).server;
}

Json body(std::initializer_list<Json::Member> m) { return obj(m); }

TEST(test_feature_loaded_and_fit) {
    auto& s = sm();
    const Json st = s.admin->r("GET", "/api/status").json();
    ASSERT_MSG(has(dumps(st["features"]), "modelsx"), dumps(st["features"]));
    auto r = s.user_a->r("GET", "/api/modelsx/fit?model=" + F);
    ASSERT_MSG(r.status_code == 200, r.text);
    PY_ASSERT(key(r.json(), "verdict") == Json("remote") && key(r.json(), "limit").double_or(0) > 0);
    PY_ASSERT(s.user_a->r("GET", "/api/modelsx/fit?model=nope::x").status_code == 404);
    r = s.user_a->r("POST", "/api/modelsx/fit/sizes",
                    J(R"({"items": [{"id": "a/b", "size": 2000000000, "params": 3000000000},
                                    {"id": "c/d", "size": 300000000000}]})"));
    std::vector<std::string> verdicts;
    for (const auto& i : key(r.json(), "items").items()) verdicts.push_back(i["verdict"].str());
    PY_ASSERT((verdicts == std::vector<std::string>{"ok", "too-large"}));
    PY_ASSERT(status_in(s.anon->r("GET", "/api/modelsx/fit?model=" + F).status_code, {401, 403}));
}

TEST(test_settings_admin_only_and_validated) {
    auto& s = sm();
    PY_ASSERT(s.user_a->r("GET", "/api/modelsx/settings").status_code == 403);
    PY_ASSERT(s.builder->r("PUT", "/api/modelsx/settings", J(R"({"fit_mode": "off"})")).status_code == 403);
    PY_ASSERT(s.admin->r("PUT", "/api/modelsx/settings", J(R"({"fit_mode": "maybe"})")).status_code == 400);
    auto r = s.admin->r("PUT", "/api/modelsx/settings",
                        body({{"fit_mode", Json("refuse")}, {"memory_budget_gb", Json(0)},
                              {"routing", body({{"enabled", Json(true)}, {"small", Json(FT)}, {"small_max_tokens", Json(20)},
                                                {"default", Json(F)}})}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    PY_ASSERT(key(r.json(), "fit_mode") == Json("refuse") && key(r.json(), "hooks") == Json(true));
    const Json st = s.user_a->r("GET", "/api/modelsx/status").json();
    const Json level = key(key(st, "pressure"), "level");
    PY_ASSERT(!st.contains("settings") && (level == Json("normal") || level == Json("warn") || level == Json("critical") ||
                                           level == Json("unknown")));
    for (const char* path : {"/api/modelsx/disk", "/api/modelsx/import", "/api/modelsx/lora", "/api/modelsx/bench",
                             "/api/modelsx/events"})
        ASSERT_MSG(s.user_a->r("GET", path).status_code == 403, path);
    // MLX conversion is removed (NOPY.md, builder cleanup): the route no longer exists for anyone.
    PY_ASSERT(s.user_a->r("GET", "/api/modelsx/convert").status_code == 404);
}

TEST(test_route) {
    auto& s = sm();
    Json r = s.user_a->r("POST", "/api/modelsx/route", J(R"({"text": "hi"})")).json();
    PY_ASSERT(key(r, "model") == Json(FT) && key(r, "reason") == Json("short"));
    r = s.user_a->r("POST", "/api/modelsx/route", body({{"text", Json(std::string(2000, 'x'))}})).json();
    PY_ASSERT(key(r, "model") == Json(F) && key(r, "reason") == Json("default"));
}

TEST(test_arena_blind_vote_and_isolation) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto& b = *s.user_b;
    PY_ASSERT(a.r("POST", "/api/modelsx/arena/battles", J(R"({"prompt": "hi"})")).status_code == 400);   // no pool yet
    auto r = a.r("PUT", "/api/modelsx/arena/pool", body({{"pool", arr({Json(F), Json(FT), Json("nope::x")})}}));
    std::vector<std::string> want{F, FT};
    std::ranges::sort(want);
    PY_ASSERT(key(r.json(), "pool") == arr({Json(want[0]), Json(want[1])}));
    auto resp = a.http().post("/api/modelsx/arena/battles", {.json = J(R"({"prompt": "Say hello"})")});
    PY_ASSERT(resp.status_code == 200);
    const auto events = sse_events(resp.text);
    Json not_text = Json::array();
    for (const auto& e : events)
        if (e["type"] != Json("text")) not_text.push_back(e);
    const std::string raw = dumps(not_text);   // the fake backends echo their own name in the answer
    ASSERT_MSG(!has(raw, "fake-native") && !has(raw, "fake-tags"), "model identities leaked before the vote");
    const std::string bid = key(nth(events, 0), "id").str();
    std::set<std::string> sides;
    for (const auto& e : events)
        if (e["type"] == Json("side_done")) sides.insert(key(e, "side").str());
    PY_ASSERT((sides == str_set({"left", "right"})));
    const Json got = a.r("GET", "/api/modelsx/arena/battles/" + bid).json();
    PY_ASSERT(!key(got, "left").contains("model") && key(got["left"], "answer").truthy());
    PY_ASSERT(b.r("GET", "/api/modelsx/arena/battles/" + bid).status_code == 404);
    PY_ASSERT(b.r("POST", "/api/modelsx/arena/battles/" + bid + "/vote", J(R"({"vote": "left"})")).status_code == 404);
    PY_ASSERT(a.r("POST", "/api/modelsx/arena/battles/" + bid + "/vote", J(R"({"vote": "maybe"})")).status_code == 400);
    const Json v = a.r("POST", "/api/modelsx/arena/battles/" + bid + "/vote", J(R"({"vote": "left"})")).json();
    PY_ASSERT((std::set<std::string>{key(key(v, "left"), "model").str(), key(key(v, "right"), "model").str()} ==
               std::set<std::string>{F, FT}));
    PY_ASSERT(a.r("POST", "/api/modelsx/arena/battles/" + bid + "/vote", J(R"({"vote": "right"})")).status_code == 409);
    const Json board = a.r("GET", "/api/modelsx/arena/leaderboard").json();
    PY_ASSERT(key(board, "votes") == Json(1) && key(nth(key(board, "leaderboard"), 0), "model") == v["left"]["model"]);
    PY_ASSERT(key(b.r("GET", "/api/modelsx/arena/leaderboard").json(), "votes") == Json(0));
    PY_ASSERT(b.r("DELETE", "/api/modelsx/arena/battles/" + bid).status_code == 404);
    PY_ASSERT(key(a.r("GET", "/api/modelsx/arena/battles").json(), "battles").size() == 1);
}

TEST(test_notes_per_user) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto& b = *s.user_b;
    PY_ASSERT(a.r("PUT", "/api/modelsx/notes",
                  body({{"model", Json(F)}, {"favorite", Json(true)}, {"tags", arr({Json("fast"), Json("fast")})},
                        {"alias", Json("Fast one")}, {"note", Json("good")}}))
                  .status_code == 200);
    PY_ASSERT(a.r("PUT", "/api/modelsx/notes", body({{"model", Json(F)}, {"tags", arr({Json(std::string(41, 'x'))})}}))
                  .status_code == 400);
    const Json mine = key(a.r("GET", "/api/modelsx/notes").json(), "notes");
    const Json expect = arr({merged(nth(mine, 0), body({{"model", Json(F)}, {"favorite", Json(true)}, {"tags", arr({Json("fast")})},
                                                        {"alias", Json("Fast one")}, {"note", Json("good")}}))});
    ASSERT_MSG(mine == expect, dumps(mine));
    PY_ASSERT(key(b.r("GET", "/api/modelsx/notes").json(), "notes") == Json::array());
    (void)b.r("PUT", "/api/modelsx/notes", body({{"model", Json(F)}, {"alias", Json("B's")}}));
    PY_ASSERT(key(nth(key(a.r("GET", "/api/modelsx/notes").json(), "notes"), 0), "alias") == Json("Fast one"));
}

TEST(test_template_render_and_admin_paths) {
    auto& s = sm();
    const std::string tpl =
        "{% for m in messages %}[{{ m.role }}] {{ m.content }}\n{% endfor %}{% if add_generation_prompt %}[assistant]{% endif %}";
    // rendering a caller-supplied template is a host-level tool: administrators only (security review 5, SUP-2)
    PY_ASSERT(s.user_a->r("POST", "/api/modelsx/template/render", body({{"template", Json(tpl)}})).status_code == 403);
    auto r = s.admin->r("POST", "/api/modelsx/template/render",
                        body({{"template", Json(tpl)}, {"messages", J(R"([{"role": "user", "content": "hi"}])")}}));
    PY_ASSERT(key(r.json(), "text") == Json("[user] hi\n[assistant]"));
    PY_ASSERT(s.admin->r("POST", "/api/modelsx/template/render", J(R"({"template": "{{ ''.__class__.__mro__ }}"})")).status_code ==
              400);
    PY_ASSERT(s.user_a->r("PUT", "/api/modelsx/template/override", body({{"model", Json(F)}, {"template", Json(tpl)}}))
                  .status_code == 403);
    PY_ASSERT(s.admin->r("PUT", "/api/modelsx/template/override", body({{"model", Json(F)}, {"template", Json(tpl)}}))
                  .status_code == 400);   // not llama.cpp
    PY_ASSERT(s.admin->r("POST", "/api/modelsx/import", J(R"({"path": "/etc/passwd"})")).status_code == 404);
    PY_ASSERT(s.admin->r("PUT", "/api/modelsx/lora", body({{"model", Json(F)}, {"adapters", Json::array()}})).status_code == 400);
    const Json d = s.admin->r("GET", "/api/modelsx/disk").json();
    PY_ASSERT(has_keys(d, {"models", "repos", "duplicates", "unused"}));
    // MLX conversion is removed: 404 (the Python app answered 400 for the bad repo).
    PY_ASSERT(s.admin->r("POST", "/api/modelsx/convert", J(R"({"repo": "../etc"})")).status_code == 404);
}

// @pytest.mark.real_model, skipped when the small GGUF is not downloaded.
TEST(test_real_benchmark_template_lora_and_calibration) {
    if (!lfm_files()) skip("the small GGUF test model is not downloaded");
    const auto data = make_data("modelsx-real", {.settings = J(R"({"idle_unload_seconds": 0})")});
    stdfs::create_directories(data / "lora");
    write_file(data / "lora" / "fake-adapter.gguf", std::string("GGUF") + std::string(32, '\0'));
    Server srv(data);
    srv.start();
    Client c(Http(srv.base(), {.timeout = 120}));
    const std::string mid = "llamacpp::" + std::string(LFM_SECTION);
    const Json f = c.get("/api/modelsx/fit", {.params = {{"model", mid}}});
    ASSERT_MSG(key(f, "weights").double_or(0) > 1e9 && key(f, "projector").double_or(0) > 0 &&
                   key(f, "kv").double_or(0) > 0 && key(f, "verdict") == Json("ok"),
               dumps(f));
    const Json t = c.get("/api/modelsx/template", {.params = {{"model", mid}}});
    PY_ASSERT(key(t, "template").truthy() && key(t, "can_override").truthy());
    const Json r = c.post("/api/modelsx/template/render", body({{"model", Json(mid)}}));
    PY_ASSERT(has(key(r, "text").str(), "Paris"));
    Json lo = c.get("/api/modelsx/lora", {.params = {{"model", mid}}});
    PY_ASSERT(key(lo, "files") == J(R"([{"file": "fake-adapter.gguf", "size": 36}])") && key(lo, "attached") == Json::array());
    lo = c.put("/api/modelsx/lora", body({{"model", Json(mid)}, {"adapters", J(R"([{"file": "fake-adapter.gguf", "scale": 0.5}])")}}));
    PY_ASSERT(key(nth(key(lo, "attached"), 0), "scale") == Json(0.5));
    PY_ASSERT(py_in(key(c.get("/api/preset", {.params = {{"model", mid}}}), "values"), "lora-scaled"));
    (void)c.put("/api/modelsx/lora", body({{"model", Json(mid)}, {"adapters", Json::array()}}));
    PY_ASSERT(!py_in(key(c.get("/api/preset", {.params = {{"model", mid}}}), "values"), "lora-scaled"));
    PY_ASSERT(c.http().post("/api/modelsx/bench", {.json = body({{"model", Json(mid)}})}).status_code == 200);
    auto done = [&]() -> Json {
        const Json j = c.get("/api/modelsx/bench")["job"];
        return j.truthy() && j["state"] != Json("running") ? j : Json();
    };
    Json job;
    (void)wait_for([&] { job = done(); return job.truthy(); }, 300, 1);
    ASSERT_MSG(job["state"] == Json("done"), dumps(job));
    const Json res = job["result"];
    std::printf("bench %s\n", dumps(res).c_str());
    PY_ASSERT(res["load_s"].double_or(0) > 0 && res["tg_short"].double_or(0) > 1 && res["pp_long"].double_or(0) > 1 &&
              res["peak_bytes"].double_or(0) > 1e9);
    PY_ASSERT(res["prompt_tokens_long"].double_or(0) > 1000);
    (void)wait_for([&] { return !c.get("/api/modelsx/events").is_null(); }, 5);
    // the monitor records a measured load (every 5 s) while the model is loaded: load it and wait
    (void)c.post("/api/models/load", body({{"model", Json(mid)}}));
    (void)wait_for([&] { return c.get("/api/status", {.params = {{"model", mid}}})["state"] == Json("ready"); }, 120);
    sleep_s(7);
    const Json f2 = c.get("/api/modelsx/fit", {.params = {{"model", mid}}});
    std::printf("fit %s calibrated %s factor %s\n", dumps(f["total"]).c_str(), dumps(f2["total"]).c_str(),
                dumps(f2["factor"]).c_str());
    ASSERT_MSG(f2["samples"].double_or(0) >= 1 && f2["factor"] != Json(1.0), dumps(f2));
    (void)c.post("/api/models/unload", Json::object());
    const Json tbl = c.get("/api/modelsx/bench")["table"];
    PY_ASSERT(tbl.truthy() && key(nth(tbl, 0), "model") == Json(mid));
    srv.stop();
}

}   // namespace

KIT_MAIN
