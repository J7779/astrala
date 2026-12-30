// HTTP tests of the three features with two accounts (alice, bob) and an admin: ownership on every route, file
// headers and ranges, hostile uploads, and the round-6 fixes (G1 G4 G7 G9 G11 X7 X8, speak not kept, one heavy job
// at a time in FIFO order, admin list and cancel).
#include "astrala/base/encoding.hpp"
#include "a3support.hpp"

namespace {
using namespace a3t;

void set_settings(Harness& h, const Json& patch) {
    Json s = h.svc().settings().config()["settings"];
    if (!s.is_object()) s = Json::object();
    for (const auto& [k, v] : patch.members()) s.set(k, v);
    REQUIRE(h.svc().settings().set_config("settings", s).has_value());
}

std::string speech_job(Harness& h, std::string_view who, std::string_view text = "hello there") {   // a music job now
    auto r = h.post(who, "/api/audiogen/jobs",
                    python_json_dumps(Json::object({{"kind", Json("music")}, {"caption", Json(text)}})));
    return r.status == 200 ? r.jstr("id") : std::format("status {} {}", r.status, r.body);
}

struct Made {
    std::string job, item, clip;
};

Made make_everything(Harness& h, std::string_view who) {
    Made m;
    h.engines->release();
    m.job = speech_job(h, who);
    Json j = wait_job(h, who, "/api/audiogen/jobs/" + m.job);
    REQUIRE(j["status"].str() == "done");
    m.item = j["item"]["id"].str();
    auto c = h.raw(who, "POST", "/api/audioin/clips?name=memo", wav_tone(2.0, 16000), "Content-Type: audio/wav\r\n");
    REQUIRE(c.status == 200);
    m.clip = c.jstr("id");
    return m;
}
}   // namespace

TEST(ownership_table_two_accounts) {
    Harness h;
    REQUIRE(h.app->ok());
    const Made a = make_everything(h, "alice");
    struct Row {
        std::string method, url, body;
        int bob;          // what bob gets for alice's object
    };
    const std::vector<Row> rows = {
        {"GET", "/api/audiogen/jobs/" + a.job, "", 404},
        {"POST", "/api/audiogen/jobs/" + a.job + "/cancel", "{}", 404},
        {"GET", "/api/audiogen/items/" + a.item, "", 404},
        {"GET", "/api/audiogen/items/" + a.item + "/audio", "", 404},
        {"GET", "/api/audiogen/items/" + a.item + "/audio?fmt=m4a", "", 404},
        {"DELETE", "/api/audiogen/items/" + a.item, "", 404},
        {"PATCH", "/api/audiogen/voices/abcdefgh", R"({"name":"x"})", 410},   // voice cloning removed
        {"GET", "/api/audiogen/voices/abcdefgh/audio", "", 410},
        {"DELETE", "/api/audiogen/voices/abcdefgh", "", 410},
        {"POST", "/api/audiogen/voices", R"({"name":"x"})", 410},
        {"GET", "/api/audioin/clips/" + a.clip, "", 404},
        {"GET", "/api/audioin/clips/" + a.clip + "/audio", "", 404},
        {"DELETE", "/api/audioin/clips/" + a.clip, "", 404},
    };
    for (const auto& r : rows) {
        const std::string head = r.body.empty() ? "" : "Content-Type: application/json\r\n";
        auto bob = h.raw("bob", r.method, r.url, r.body, head);
        if (bob.status != r.bob) std::println("bob {} {} -> {} {}", r.method, r.url, bob.status, bob.body);
        CHECK_EQ(bob.status, r.bob);
        auto anon = h.raw("", r.method, r.url, r.body, head);
        CHECK_EQ(anon.status, 401);
    }
    // Lists never show the other account's objects.
    CHECK_EQ(h.get("bob", "/api/audiogen/items").json()["total"].int_or(-1), 0);
    CHECK_EQ(h.get("bob", "/api/audiogen/jobs").json()["jobs"].size(), 0u);
    // And alice still has everything, unchanged.
    CHECK_EQ(h.get("alice", "/api/audiogen/items/" + a.item).status, 200);
    CHECK_EQ(h.get("alice", "/api/audioin/clips/" + a.clip).status, 200);
    // Admin-only setup routes: a user is refused by the policy.
    CHECK_EQ(h.post("alice", "/api/audiogen/setup", R"({"model":"ace-step-1.5-turbo"})").status, 403);
    CHECK(h.post("admin", "/api/threed/setup", R"({"what":"x"})").status >= 400);
    CHECK_EQ(h.post("admin", "/api/audiogen/setup", R"({"model":"nope"})").status, 404);
    // Ids that are not ids never reach a path.
    const int traversal = h.get("alice", "/api/audiogen/items/..%2f..%2fx/audio").status;   // policy refuses (403)
    CHECK(traversal == 403 || traversal == 404);
    CHECK_EQ(h.get("alice", "/api/audioin/clips/..%2f..%2fastrala.db/audio").status, 404);
}

TEST(file_headers_and_ranges_match_python) {
    Harness h;
    REQUIRE(h.app->ok());
    const Made a = make_everything(h, "alice");
    auto r = h.get("alice", "/api/audiogen/items/" + a.item + "/audio");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.header("content-type"), "audio/wav");
    CHECK_EQ(r.header("x-content-type-options"), "nosniff");
    CHECK_EQ(r.header("cache-control"), "private, max-age=3600");
    CHECK_EQ(r.header("content-security-policy"), "default-src 'none'; sandbox");
    CHECK_EQ(r.header("content-disposition"), std::format("inline; filename=\"astrala-{}.wav\"", a.item.substr(0, 8)));
    CHECK(r.body.starts_with("RIFF"));
    auto m = h.get("alice", "/api/audiogen/items/" + a.item + "/audio?fmt=m4a&download=1");
    CHECK_EQ(m.status, 200);
    CHECK_EQ(m.header("content-type"), "audio/mp4");
    CHECK_EQ(m.header("content-disposition"), std::format("attachment; filename=\"astrala-{}.m4a\"", a.item.substr(0, 8)));
    CHECK_EQ(h.get("alice", "/api/audiogen/items/" + a.item + "/audio?fmt=ogg").status, 400);
    auto part = h.get("alice", "/api/audiogen/items/" + a.item + "/audio", "Range: bytes=0-3\r\n");
    CHECK_EQ(part.status, 206);
    CHECK_EQ(part.body, "RIFF");
    auto c = h.get("alice", "/api/audioin/clips/" + a.clip + "/audio");
    CHECK_EQ(c.header("cache-control"), "private, max-age=86400");
    CHECK_EQ(c.header("content-disposition"), "inline; filename=\"audio.wav\"");
}

TEST(hostile_audio_uploads) {
    Harness h;
    REQUIRE(h.app->ok());
    auto clip = [&](const std::string& body, std::string_view q = "") {
        return h.raw("alice", "POST", std::format("/api/audioin/clips{}", q), body, "Content-Type: application/octet-stream\r\n");
    };
    CHECK_EQ(clip("hello, I am text").status, 415);
    CHECK_EQ(clip("").status, 415);
    const int calls_before = h.stt->calls.load();
    // G1: a header that declares hours of audio is refused from the probe, before anything is decoded.
    auto liar = clip(wav_liar(10'000));          // declares hours, carries 4 KB: refused by the probe
    CHECK_EQ(liar.status, 415);
    auto over = clip(wav_tone(301.0, 16000, 0.2));  // a real 301 s file: refused on the probed duration
    CHECK_EQ(over.status, 413);
    CHECK_EQ(over.jstr("detail"), "The audio is longer than the limit of 300 s.");
    CHECK_EQ(h.stt->calls.load(), calls_before);
    const std::string full = wav_tone(1.0, 16000);
    CHECK(clip(full.substr(0, 30)).status >= 400);                      // truncated header
    auto webm = clip(std::string("\x1a\x45\xdf\xa3") + std::string(64, '\0'));
    CHECK_EQ(webm.status, 415);
    CHECK(webm.jstr("detail").contains("WebM/Opus"));
    auto named = clip(full, "?name=..%2F..%2Fetc%2Fpasswd%3Cscript%3E");
    REQUIRE(named.status == 200);
    CHECK_EQ(named.json()["name"].str(), "....etcpasswdscript");
    // X7: speech-to-text is charged 25 tokens per audio second.
    auto row = h.svc().db().one("SELECT prompt_tokens FROM replies WHERE user_id=? ORDER BY ts DESC LIMIT 1", {astrala::db::Value("alice")});
    REQUIRE(row && *row);
    CHECK_EQ(astrala::db::to_json(**row, astrala::db::BlobPolicy::null).value_or(Json())["prompt_tokens"].int_or(-1), 25);
    CHECK_EQ(clip(std::string(26u << 20, 'x')).status, 413);

}

TEST(storage_cap_round6_x8_and_quota) {
    Harness h;
    REQUIRE(h.app->ok());
    const Made a = make_everything(h, "alice");
    set_settings(h, Json::object({{"media_storage_mb", Json(0.001)}}));
    auto r = h.post("alice", "/api/audiogen/jobs", R"({"kind":"music","caption":"more"})");
    CHECK_EQ(r.status, 507);
    CHECK(r.jstr("detail").starts_with("Your stored images, videos, 3D models and audio use more than"));
    CHECK_EQ(speech_job(h, "bob", "fine").size() > 10, true);   // another account is not affected
    set_settings(h, Json::object({{"media_storage_mb", Json(0)}, {"audiogen_daily_seconds", Json(1)}}));
    auto q = h.post("alice", "/api/audiogen/jobs", R"({"kind":"music","caption":"more"})");
    CHECK_EQ(q.status, 429);
    CHECK_EQ(q.jstr("detail"), "Your daily audio quota (1 s) is used up.");
    (void)a;
}

TEST(engine_errors_are_admin_only_round6_g11) {
    Harness h;
    REQUIRE(h.app->ok());
    h.engines->fail_with = "Traceback: /Users/secret/models/x.safetensors: out of memory";
    const std::string id = speech_job(h, "alice", "fails");
    Json j = wait_job(h, "alice", "/api/audiogen/jobs/" + id);
    CHECK_EQ(j["status"].str(), "error");
    CHECK(!j["error"].str().contains("secret"));
    CHECK(!python_json_dumps(j).contains("secret"));
    Json all = h.state()->admin_list();
    bool found = false;
    for (const Json& x : all.items())
        if (x["id"].str() == id) {
            found = true;
            CHECK(x["error_detail"].str().contains("secret"));
            CHECK_EQ(x["kind"].str(), "audio");
            CHECK_EQ(x["user"].str(), "alice");
        }
    CHECK(found);
}

TEST(one_heavy_job_at_a_time_fifo_and_cancel) {
    Harness h;
    REQUIRE(h.app->ok());
    h.engines->hold = true;
    const std::string a1 = speech_job(h, "alice", "first");
    const std::string b1 = speech_job(h, "bob", "second");
    const std::string b2 = speech_job(h, "bob", "third");
    const std::string a4 = speech_job(h, "alice", "fourth");
    for (int i = 0; i < 1000 && h.engines->running.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // time in which a second job must not start
    CHECK_EQ(h.engines->running.load(), 1);
    CHECK_EQ(h.get("alice", "/api/audiogen/jobs/" + a1).json()["status"].str(), "running");
    // Cancel a queued job (owner) and let the admin cancel another account's queued job.
    CHECK_EQ(h.post("alice", "/api/audiogen/jobs/" + a4 + "/cancel", "{}").status, 200);
    CHECK_EQ(h.get("alice", "/api/audiogen/jobs/" + a4).json()["status"].str(), "cancelled");
    CHECK(h.state()->admin_cancel("audio", b2).has_value());
    CHECK_EQ(h.state()->admin_cancel("audio", b2).error().status, 409);
    CHECK_EQ(h.state()->admin_cancel("3d", "nope").error().status, 404);
    h.engines->release();
    Json done = wait_job(h, "alice", "/api/audiogen/jobs/" + a1);
    CHECK_EQ(done["status"].str(), "done");
    Json td = wait_job(h, "bob", "/api/audiogen/jobs/" + b1);
    CHECK_EQ(td["status"].str(), "done");
    CHECK_EQ(h.engines->max_running.load(), 1);
    std::lock_guard lock(h.engines->mu);
    REQUIRE(h.engines->order.size() == 2u);
    CHECK_EQ(h.engines->order[0], "first");
    CHECK_EQ(h.engines->order[1], "second");
}

TEST(cancel_running_job) {
    Harness h;
    REQUIRE(h.app->ok());
    h.engines->hold = true;
    const std::string id = speech_job(h, "alice", "long");
    for (int i = 0; i < 100 && h.engines->running.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(h.post("bob", "/api/audiogen/jobs/" + id + "/cancel", "{}").status, 404);
    CHECK_EQ(h.post("alice", "/api/audiogen/jobs/" + id + "/cancel", "{}").status, 200);
    CHECK_EQ(wait_job(h, "alice", "/api/audiogen/jobs/" + id)["status"].str(), "cancelled");
    CHECK_EQ(h.post("alice", "/api/audiogen/jobs/" + id + "/cancel", "{}").status, 404);
}

TEST(speak_and_voices_are_gone) {
    Harness h;
    REQUIRE(h.app->ok());
    auto wav = h.state()->speak(person("alice"), "anything", "hi there", "", 20);
    REQUIRE(!wav);
    CHECK_EQ(wav.error().status, 410);
    auto r = h.post("alice", "/api/audiogen/jobs", R"({"kind":"speech","text":"hi"})");
    CHECK_EQ(r.status, 410);
    CHECK_EQ(r.jstr("detail"), std::string(A3::audiogen::kSpeechRemoved));
    CHECK_EQ(h.get("alice", "/api/audiogen/voices").status, 410);
    CHECK_EQ(h.get("alice", "/api/audiogen/items").json()["total"].int_or(-1), 0);
}

TEST(pending_job_limits) {
    Harness h;
    REQUIRE(h.app->ok());
    h.engines->hold = true;
    for (int i = 0; i < 3; ++i) CHECK(speech_job(h, "alice", std::format("t{}", i)).size() > 10);
    auto r = h.post("alice", "/api/audiogen/jobs", R"({"kind":"music","caption":"x"})");
    CHECK_EQ(r.status, 429);
    CHECK_EQ(r.jstr("detail"), "You already have 3 audio jobs waiting. Wait for one to finish.");
    h.engines->release();
}

TEST(status_routes_shapes) {
    Harness h;
    REQUIRE(h.app->ok());
    Json a = h.get("alice", "/api/audiogen/status").json();
    CHECK(a["models"].size() == 1u);
    CHECK_EQ(a["models"][0]["ready"].truthy(), true);
    CHECK_EQ(a["speech"].truthy(), false);
    CHECK(!a["models"][0].contains("revision"));
    CHECK(!a["models"][0].contains("_path"));
    CHECK_EQ(a["can_setup"].truthy(), false);
    Json ad = h.get("admin", "/api/audiogen/status").json();
    CHECK(ad["models"][0].contains("revision"));
    Json i = h.get("alice", "/api/audioin/status").json();
    CHECK_EQ(i["max_seconds"].int_or(0), 300);
    CHECK_EQ(i["stt"].truthy(), true);
    const int gone3d = h.get("alice", "/api/threed/status").status;   // 3-D generation was removed: no route, no policy
    CHECK(gone3d == 403 || gone3d == 404);
}

TEST(audioin_attach_and_turn_event) {
    Harness h;
    REQUIRE(h.app->ok());
    auto c = h.raw("alice", "POST", "/api/audioin/clips?name=memo", wav_tone(2.0, 16000), "Content-Type: audio/wav\r\n");
    REQUIRE(c.status == 200);
    auto input = h.svc().find<A3::AudioInput>();
    REQUIRE(input != nullptr);
    Json msg = Json::object({{"role", Json("user")}, {"content", Json("what is this?")}});
    Json ui = Json::object({{"audio", Json::array()}});
    ui.find_mutable("audio")->push_back(Json::object({{"id", Json(c.jstr("id"))}}));
    ui.find_mutable("audio")->push_back(Json::object({{"id", Json("zzzzzzzzzzzzzzzzzzzz")}}));
    Json info = Json::object();
    input->attach(msg, ui, "alice", false, true, info);
    CHECK(msg["content"].str().contains("hello there"));
    CHECK(msg["content"].str().contains("no longer available"));
    CHECK(msg["content"].str().ends_with("what is this?"));
    Json bob_msg = Json::object({{"content", Json("")}});
    Json bob_info = Json::object();
    input->attach(bob_msg, ui, "bob", true, false, bob_info);   // another account's clip is "missing"
    CHECK_EQ(bob_info["audio"][0]["via"].str(), "missing");
    Json heard = Json::object({{"content", Json("")}});
    Json heard_info = Json::object();
    input->attach(heard, ui, "alice", true, false, heard_info);
    CHECK_EQ(heard["audio"].size(), 1u);
    Json ev = input->turn_event(heard_info);
    CHECK_EQ(ev["type"].str(), "audio_input");
    CHECK_EQ(ev["tokens"].int_or(0), 50);
}

TEST(local_mode_owner) {
    Harness h("local");
    REQUIRE(h.app->ok());
    h.engines->release();
    // Local mode: no rate limit call, no storage cap; the owner works without a header.
    auto r = h.app->post("/api/audiogen/jobs", R"({"kind":"music","caption":"local"})");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(h.agent->count("owner"), 0);
}
