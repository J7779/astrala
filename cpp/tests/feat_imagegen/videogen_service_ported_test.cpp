// Port of the job-queue tests of tests/unit/test_videogen.py and the child-environment tests of test_imagegen.py /
// test_videogen.py (builder port-u1b, 2026-12-10), on the real VideoGen service with the fake sd-cli
// (tests/feat_imagegen/fake_sdcli.cpp) instead of Python's in-process FakeEngine. (Registered by the *_test.cpp glob.)
#include <cstdlib>

#include "astrala/proc/process.hpp"
#include "families.hpp"
#include "igsupport.hpp"
#include "requests.hpp"
#include "service.hpp"

using namespace igt;
namespace lm = astrala::feat_localmodels;

namespace {

IG::VideoRequest vreq(std::string_view body, std::optional<std::string> init = std::nullopt) {
    auto r = IG::parse_video_request(*Json::parse(body), std::move(init));
    if (!r) std::fprintf(stderr, "  request refused: %s\n", r.error().message.c_str());
    return r ? *r : IG::VideoRequest{};
}

std::string vsubmit(Harness& h, std::string_view who, std::string_view body) {
    const auto r = h.post(who, "/api/videogen/jobs", body);
    if (r.status != 200) return "!" + std::to_string(r.status) + " " + r.body;
    return r.json()["id"].str();
}

std::string last_part(const std::string& url) { return url.substr(url.rfind('/') + 1); }

// An 8x8 PNG made by the fake engine through the image service.
std::string png_8x8() {
    Harness h("port-vpng");
    const auto r = h.post("alice", "/api/imagegen/jobs", R"({"prompt": "a dot", "size": "256x256"})");
    if (r.status != 200) return {};
    (void)wait_job(h, "alice", "/api/imagegen/jobs/" + r.json()["id"].str());
    const Json img = h.get("alice", "/api/imagegen/images").json()["images"][0];
    auto hit = IG::find_file(h.data(), "alice", img["file_id"].string_or(""));
    if (!hit) return {};
    std::ifstream in(hit->first, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

}   // namespace

// test_job_runs_stores_per_user_and_frees_memory (video; unloading the chat model is free_memory(), not repeated)
TEST(videogen_ported_job_runs_stores_per_user) {
    Harness h("port-vjob", wan_library());
    const std::string jid = vsubmit(h, "alice", R"({"prompt": "a red ball", "steps": 3, "seed": 5, "frames": 9})");
    REQUIRE(jid[0] != '!');
    const Json j = wait_job(h, "alice", "/api/videogen/jobs/" + jid);
    CHECK_EQ(std::string(j["status"].string_or("")), "done");
    CHECK_EQ(j["step"].int_or(0), 3);
    CHECK_EQ(j["percent"].int_or(0), 100);
    const Json& v = j["video"];
    CHECK(v["url"].string_or("").starts_with("/api/media/files/"));
    CHECK(v["poster"].truthy());
    CHECK_EQ(std::string(v["kind"].string_or("")), "t2v");
    CHECK_EQ(v["seed"].int_or(0), 5);
    auto webm = IG::find_file(h.data(), "alice", last_part(v["url"].str()));
    REQUIRE(webm.has_value());
    CHECK_EQ(webm->second, "video/webm");
    auto poster = IG::find_file(h.data(), "alice", last_part(v["poster"].str()));
    REQUIRE(poster.has_value());
    CHECK_EQ(poster->second, "image/webp");
    CHECK(!IG::find_file(h.data(), "bob", last_part(v["url"].str())).has_value());   // another account cannot read it
    CHECK_EQ(h.get("bob", "/api/videogen/jobs/" + jid).status, 404);
    CHECK_EQ(h.post("bob", "/api/videogen/jobs/" + jid + "/cancel", "{}").status, 404);
    CHECK_EQ(h.get("alice", "/api/videogen/videos").json()["total"].int_or(-1), 1);
    CHECK_EQ(h.get("bob", "/api/videogen/videos").json()["total"].int_or(-1), 0);
    CHECK_EQ(h.del("bob", "/api/videogen/videos/" + v["id"].str()).status, 404);
    CHECK_EQ(h.del("alice", "/api/videogen/videos/" + v["id"].str()).status, 200);
    CHECK(!IG::find_file(h.data(), "alice", last_part(v["url"].str())).has_value());
}

// test_one_job_per_account_cancel_and_quota (the quota after deleting: g5_daily_quota_survives_deleting_images)
TEST(videogen_ported_one_job_per_account_and_cancel) {
    Harness h("port-vone", wan_library());
    const std::string a = vsubmit(h, "alice", R"({"prompt": "hang one", "frames": 9})");
    REQUIRE(a[0] != '!');
    const auto second = h.post("alice", "/api/videogen/jobs", R"({"prompt": "two", "frames": 9})");
    CHECK(second.status >= 400);
    CHECK(second.body.find("already have a clip") != std::string::npos);
    const std::string b = vsubmit(h, "bob", R"({"prompt": "bob's", "frames": 9})");   // another account queues behind
    REQUIRE(b[0] != '!');
    for (int i = 0; i < 250 && h.get("alice", "/api/videogen/jobs/" + a).json()["status"].string_or("") != "running"; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(std::string(h.get("alice", "/api/videogen/jobs/" + a).json()["status"].string_or("")), "running");
    const Json bj = h.get("bob", "/api/videogen/jobs/" + b).json();
    CHECK_EQ(std::string(bj["status"].string_or("")), "queued");
    CHECK_EQ(bj["position"].int_or(-1), 1);
    CHECK_EQ(h.post("bob", "/api/videogen/jobs/" + b + "/cancel", "{}").status, 200);
    CHECK_EQ(std::string(h.get("bob", "/api/videogen/jobs/" + b).json()["status"].string_or("")), "cancelled");
    CHECK_EQ(h.post("alice", "/api/videogen/jobs/" + a + "/cancel", "{}").status, 200);
    CHECK_EQ(std::string(wait_job(h, "alice", "/api/videogen/jobs/" + a)["status"].string_or("")), "cancelled");
}

// test_errors_no_model_and_no_i2v
TEST(videogen_ported_errors_no_model_and_no_i2v) {
    Harness h("port-verr", wan_library());
    const std::string jid = vsubmit(h, "alice", R"({"prompt": "crash", "steps": 1, "frames": 9})");
    REQUIRE(jid[0] != '!');
    const Json j = wait_job(h, "alice", "/api/videogen/jobs/" + jid);
    CHECK_EQ(std::string(j["status"].string_or("")), "error");
    CHECK(!j["error"].string_or("").empty());
    std::string t2v;
    for (const auto& m : h.state()->video->local().items())
        if (m["family"].string_or("") == "wan-2.1-t2v-1.3b") t2v = m["id"].str();
    REQUIRE(!t2v.empty());
    const std::string png = png_8x8();
    REQUIRE(!png.empty());
    auto r = h.state()->video->submit("alice", vreq(R"({"prompt": "x", "model": ")" + t2v + R"("})", png));
    REQUIRE(!r.has_value());
    CHECK(r.error().message.find("text only") != std::string::npos);
    Harness none("port-vnone", Json::object());
    auto n = none.state()->video->submit("alice", vreq(R"({"prompt": "x"})"));
    REQUIRE(!n.has_value());
    CHECK(n.error().message.find("No video model") != std::string::npos);
}

// test_retention_purges_rows_and_files (video)
TEST(videogen_ported_retention_purges_rows_and_files) {
    Harness h("port-vpurge", wan_library());
    const std::string jid = vsubmit(h, "alice", R"({"prompt": "old", "steps": 1, "frames": 9})");
    REQUIRE(jid[0] != '!');
    const Json j = wait_job(h, "alice", "/api/videogen/jobs/" + jid);
    REQUIRE(j["status"].str() == "done");
    REQUIRE(h.svc().db().execute("UPDATE videogen_videos SET created=created-40*86400").has_value());
    CHECK_EQ(h.state()->video->purge(28), 1);
    CHECK_EQ(h.get("alice", "/api/videogen/videos").json()["total"].int_or(-1), 0);
    CHECK(!IG::find_file(h.data(), "alice", last_part(j["video"]["url"].str())).has_value());
}

// test_child_env_has_no_secrets (imagegen and videogen: both engines start with proc::Environment::engine())
TEST(generation_ported_child_env_has_no_secrets) {
    ::setenv("OPENAI_API_KEY", "sk-test", 1);
    ::setenv("HF_TOKEN", "hf_x", 1);
    const auto env = astrala::proc::Environment::engine();
    CHECK(!env.contains("OPENAI_API_KEY"));
    CHECK(!env.contains("HF_TOKEN"));
    CHECK(env.contains("PATH"));
    ::unsetenv("OPENAI_API_KEY");
    ::unsetenv("HF_TOKEN");
}

// test_unsafe_weights_refused (videogen)
TEST(videogen_ported_unsafe_weights_refused) {
    const Json m = Json::object({{"path", "/m/wan.gguf"}, {"vae", "/m/vae.pt"}, {"t5", "/m/t5.gguf"}, {"family", "wan-2.2-ti2v-5b"}});
    const auto r = vreq(R"({"prompt": "a"})");
    const Json s = IG::resolve_video(r, Json::object({{"defaults", IG::video_families().at(0).defaults}}));
    auto a = IG::video_args("/bin/sd-cli", m, r, s, (stdfs::path(scratch()) / "o.webm").string(), 1, "");
    REQUIRE(!a.has_value());
    CHECK(a.error().message.find("vae.pt") != std::string::npos);
    IG::register_classifiers();
    const Json k = lm::classify({"wan2.1_t2v_1.3B.pth", "config.json"}, lm::RepoMeta{nullptr, {}, std::nullopt, std::nullopt, "someone/Wan2.1-T2V-1.3B-pickle"});
    CHECK_EQ(std::string(k["task"].string_or("")), "video");
    CHECK(!k["runnable"].truthy());
    CHECK(k["reason"].string_or("").find("pickle") != std::string::npos);
}
