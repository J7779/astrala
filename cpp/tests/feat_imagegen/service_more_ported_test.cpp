// Port of the job-queue tests of tests/unit/test_imagegen.py (builder port-u1b, 2026-12-10), on the real ImageGen
// service with the fake sd-cli (tests/feat_imagegen/fake_sdcli.cpp) instead of Python's in-process FakeEngine: a job
// runs, stores per account and keeps the seeds; cancelling queued and running jobs; an engine failure is reported;
// the per-account pending limit; retention purges rows and files; no model / no edit support; an edit-only family
// refuses a plain prompt and an img2img family edits. (Registered by the *_test.cpp glob.)
#include "families.hpp"
#include "igsupport.hpp"
#include "requests.hpp"
#include "service.hpp"

using namespace igt;

namespace {

IG::ImageRequest req(std::string_view body) {
    auto r = IG::parse_image_request(*Json::parse(body));
    if (!r) std::fprintf(stderr, "  request refused: %s\n", r.error().message.c_str());
    return r ? *r : IG::ImageRequest{};
}

std::string submit(Harness& h, std::string_view who, std::string_view body) {
    const auto r = h.post(who, "/api/imagegen/jobs", body);
    if (r.status != 200) return "!" + std::to_string(r.status) + " " + r.body;
    return r.json()["id"].str();
}

// A valid 8x8 PNG through the engine's own fake (any PNG the probe accepts).
std::string png_8x8() {
    const auto dir = stdfs::path(scratch()) / "port-png";
    std::error_code ec;
    stdfs::create_directories(dir, ec);
    Harness h("port-png-maker");
    const std::string jid = submit(h, "alice", R"({"prompt": "a dot", "size": "256x256"})");
    const Json j = wait_job(h, "alice", "/api/imagegen/jobs/" + jid);
    const Json img = h.get("alice", "/api/imagegen/images").json()["images"][0];
    auto hit = IG::find_file(h.data(), "alice", img["file_id"].string_or(""));
    if (!hit) return {};
    std::ifstream in(hit->first, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

}   // namespace

// test_job_runs_stores_per_user_and_frees_memory (freeing the managed chat model is free_memory(), not repeated)
TEST(imagegen_ported_job_runs_stores_per_user) {
    Harness h("port-job");
    const std::string jid = submit(h, "alice", R"({"prompt": "a red square", "n": 2, "seed": 5})");
    REQUIRE(jid[0] != '!');
    const Json j = wait_job(h, "alice", "/api/imagegen/jobs/" + jid);
    CHECK_EQ(j["status"].str(), "done");
    CHECK_EQ(j["n"].int_or(0), 2);
    CHECK(j["steps"].int_or(0) > 0);
    CHECK_EQ(j["step"].int_or(-1), j["steps"].int_or(-2));
    REQUIRE((j["images"].size()) == (2U));
    CHECK_EQ(j["images"][0]["seed"].int_or(0), 5);
    CHECK_EQ(j["images"][1]["seed"].int_or(0), 6);
    const Json mine = h.get("alice", "/api/imagegen/images").json();
    CHECK_EQ(mine["total"].int_or(0), 2);
    for (const auto& i : mine["images"].items()) CHECK(i["url"].str().starts_with("/api/media/files/"));
    CHECK_EQ(h.get("bob", "/api/imagegen/images").json()["total"].int_or(-1), 0);
    const std::string iid = mine["images"][0]["id"].str();
    CHECK_EQ(h.get("bob", "/api/imagegen/images/" + iid).status, 404);     // ownership
    CHECK_EQ(h.del("bob", "/api/imagegen/images/" + iid).status, 404);
    CHECK_EQ(h.get("bob", "/api/imagegen/jobs/" + jid).status, 404);
    CHECK_EQ(h.post("bob", "/api/imagegen/jobs/" + jid + "/cancel", "{}").status, 404);
    CHECK(IG::find_file(h.data(), "alice", mine["images"][0]["file_id"].str()).has_value());
    CHECK_EQ(h.del("alice", "/api/imagegen/images/" + iid).status, 200);
    CHECK_EQ(h.get("alice", "/api/imagegen/images").json()["total"].int_or(-1), 1);
}

// test_cancel_running_and_queued
TEST(imagegen_ported_cancel_running_and_queued) {
    Harness h("port-cancel");
    const std::string a = submit(h, "alice", R"({"prompt": "hang one"})");
    const std::string b = submit(h, "alice", R"({"prompt": "hang two"})");
    REQUIRE(a[0] != '!' && b[0] != '!');
    for (int i = 0; i < 250 && h.get("alice", "/api/imagegen/jobs/" + a).json()["status"].string_or("") != "running"; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(h.get("alice", "/api/imagegen/jobs/" + b).json()["position"].int_or(-1), 1);
    CHECK_EQ(h.post("alice", "/api/imagegen/jobs/" + b + "/cancel", "{}").status, 200);
    CHECK_EQ(std::string(h.get("alice", "/api/imagegen/jobs/" + b).json()["status"].string_or("")), "cancelled");
    CHECK_EQ(h.post("alice", "/api/imagegen/jobs/" + a + "/cancel", "{}").status, 200);
    CHECK_EQ(std::string(wait_job(h, "alice", "/api/imagegen/jobs/" + a)["status"].string_or("")), "cancelled");
    CHECK_EQ(h.get("alice", "/api/imagegen/images").json()["total"].int_or(-1), 0);
}

// test_engine_error_is_reported
TEST(imagegen_ported_engine_error_is_reported) {
    Harness h("port-crash");
    const std::string jid = submit(h, "alice", R"({"prompt": "crash"})");
    REQUIRE(jid[0] != '!');
    const Json j = wait_job(h, "alice", "/api/imagegen/jobs/" + jid);
    CHECK_EQ(std::string(j["status"].string_or("")), "error");
    CHECK(!j["error"].string_or("").empty());
}

// test_quota_and_pending_limit (the daily quota per account: g5_daily_quota_survives_deleting_images)
TEST(imagegen_ported_pending_limit) {
    Harness h("port-pending");
    for (std::size_t i = 0; i < IG::kImageMaxPending; ++i) CHECK(submit(h, "carol", R"({"prompt": "hang z"})")[0] != '!');
    const auto r = h.post("carol", "/api/imagegen/jobs", R"({"prompt": "hang z"})");
    CHECK_EQ(r.status, 429);
    CHECK_EQ(h.post("dave", "/api/imagegen/jobs", R"({"prompt": "y"})").status, 200);   // per account
    for (const auto& j : h.get("carol", "/api/imagegen/jobs").json()["jobs"].items())
        (void)h.post("carol", "/api/imagegen/jobs/" + j["id"].str() + "/cancel", "{}");
}

// test_retention_purges_rows_and_files
TEST(imagegen_ported_retention_purges_rows_and_files) {
    Harness h("port-purge");
    const std::string jid = submit(h, "alice", R"({"prompt": "old"})");
    REQUIRE(jid[0] != '!');
    const Json j = wait_job(h, "alice", "/api/imagegen/jobs/" + jid);
    REQUIRE(j["status"].str() == "done");
    const std::string fid = h.get("alice", "/api/imagegen/images").json()["images"][0]["file_id"].str();
    const double old = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count() - 40 * 86400;
    REQUIRE(h.svc().db().execute("UPDATE imagegen_images SET created=?", {astrala::db::Value(old)}).has_value());
    CHECK_EQ(h.state()->image->purge(0), 0);
    CHECK_EQ(h.state()->image->purge(28), 1);
    CHECK_EQ(h.get("alice", "/api/imagegen/images").json()["total"].int_or(-1), 0);
    CHECK(!IG::find_file(h.data(), "alice", fid).has_value());
}

// test_no_model_and_no_edit_support
TEST(imagegen_ported_no_model_and_no_edit_support) {
    Harness none("port-nomodel", Json::object());
    auto r = none.state()->image->submit("alice", req(R"({"prompt": "x"})"));
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().status, 503);
    // Qwen-Image 2.1 Turbo without the vision projector: no editing
    Harness noedit("port-noedit", Json::object({{"unsloth/Qwen-Image-2.1-Turbo-GGUF", arr({Json("qwen-image-2.1-turbo-Q8_0.gguf")})},
                                                {"Comfy-Org/Qwen-Image-2.1", arr({Json("vae/qwen_image_2.1_vae_bf16.safetensors")})},
                                                {"Qwen/Qwen3-VL-8B-Instruct-GGUF", arr({Json("Qwen3VL-8B-Instruct-Q8_0.gguf")})}}));
    const std::string png = png_8x8();
    REQUIRE(!png.empty());
    auto e = IG::parse_image_request(*Json::parse(R"({"prompt": "x"})"), png);
    REQUIRE(e.has_value());
    auto s = noedit.state()->image->submit("alice", *e);
    REQUIRE(!s.has_value());
    CHECK(s.error().message.find("cannot edit") != std::string::npos);
}

// test_strength_and_edit_only (the job half)
TEST(imagegen_ported_edit_only_and_img2img) {
    Harness h("port-editonly", Json::object({{"QuantStack/FLUX.1-Kontext-dev-GGUF", arr({Json("flux1-kontext-dev-Q4_K_M.gguf")})},
                                             {"Comfy-Org/z_image_turbo", arr({Json("split_files/vae/ae.safetensors")})},
                                             {"comfyanonymous/flux_text_encoders", arr({Json("clip_l.safetensors"), Json("t5xxl_fp8_e4m3fn.safetensors")})},
                                             {"stable-diffusion-v1-5/stable-diffusion-v1-5", arr({Json("v1-5-pruned-emaonly.safetensors")})}}));
    std::string kon, sd1;
    for (const auto& m : h.state()->image->local().items()) {
        if (m["family"].string_or("") == "flux-kontext") kon = m["id"].str();
        if (m["family"].string_or("") == "sd1") sd1 = m["id"].str();
    }
    REQUIRE(!kon.empty() && !sd1.empty());
    auto k = h.state()->image->submit("alice", req(R"({"prompt": "x", "model": ")" + kon + R"("})"));
    REQUIRE(!k.has_value());
    CHECK(k.error().message.find("edits images") != std::string::npos);
    const std::string png = png_8x8();
    REQUIRE(!png.empty());
    auto e = IG::parse_image_request(*Json::parse(R"({"prompt": "x", "model": ")" + sd1 + R"(", "size": "512x512"})"), png);
    REQUIRE(e.has_value());
    auto job = h.state()->image->submit("alice", *e);
    REQUIRE(job.has_value());
    REQUIRE(h.state()->image->wait(*job, 20).has_value());
    const Json pj = h.state()->image->public_job(**job);
    CHECK_EQ(std::string(pj["status"].string_or("")), "done");
    CHECK_EQ(std::string(pj["images"][0]["kind"].string_or("")), "edit");
}

// Found by the real-model suite (test_real_image_invalid_requests): a request naming an image or video model that does
// not exist answered "No image model is ready. Download one ..." while models were installed and ready. The status
// stays 503 (Python parity, test_imagegen_server), the message now names the missing model.
TEST(imagegen_unknown_named_model_is_named_not_no_model_ready) {
    Harness h("named-missing");   // the default library has ready image models
    auto r = h.state()->image->submit("alice", req(R"({"prompt": "x", "model": "local::nope:nope.gguf"})"));
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().status, 503);
    CHECK(r.error().message.find("local::nope:nope.gguf") != std::string::npos);
    CHECK(r.error().message.find("No image model is ready") == std::string::npos);
    Harness none("named-missing-none", Json::object());
    auto n = none.state()->image->submit("alice", req(R"({"prompt": "x", "model": "local::nope:nope.gguf"})"));
    REQUIRE(!n.has_value());
    CHECK_EQ(n.error().status, 503);
    CHECK(n.error().message.find("local::nope:nope.gguf") != std::string::npos);
    n = none.state()->image->submit("alice", req(R"({"prompt": "x"})"));
    REQUIRE(!n.has_value());
    CHECK_EQ(n.error().status, 503);
    IG::VideoRequest v;
    v.prompt = "x";
    v.model = "local::nope:nope.safetensors";
    auto vr = h.state()->video->submit("alice", v);
    REQUIRE(!vr.has_value());
    CHECK_EQ(vr.error().status, 503);
    CHECK(vr.error().message.find("nope.safetensors") != std::string::npos);
}
