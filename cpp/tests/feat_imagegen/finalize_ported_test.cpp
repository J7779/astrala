// The last eight rows of tests/unit/test_imagegen.py and tests/unit/test_videogen.py (builder finalize, 2026-12-10):
// the engine process is gone after a job, a cancel and an error; the feature policies and the classifier hook; the
// GGUF reranker's classification (its serving and idle stop are feat_localmodels rerank_test.cpp, the HTTP route is
// integration_suite test_imagegen_server test_v1_rerank_through_the_local_reranker); an image job waits for another
// heavy job; WebM info and poster; AVI (MJPEG + PCM) to WebM + WAV. On the real services with the fake sd-cli
// (tests/feat_imagegen/fake_sdcli.cpp) instead of Python's in-process fakes. (Registered by the *_test.cpp glob.)
#include <signal.h>

#include <cstring>

#include "http/testenv.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/feat_localmodels/library.hpp"
#include "astrala/feat_providers/gpu_jobs.hpp"
#include "astrala/media/image.hpp"
#include "astrala/media/sniff.hpp"
#include "astrala/media/webm.hpp"
#include "engine.hpp"
#include "families.hpp"
#include "igsupport.hpp"
#include "requests.hpp"
#include "service.hpp"

const astrala::app::Feature& astrala_feature_imagegen();
const astrala::app::Feature& astrala_feature_videogen();

using namespace igt;
namespace lm = astrala::feat_localmodels;
namespace media = astrala::media;

namespace {

bool gone(pid_t pid) {
    for (int i = 0; i < 200; ++i) {
        if (test_kill0(pid) != 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

std::shared_ptr<IG::ImageJob> image_job(Harness& h, std::string_view body) {
    auto req = IG::parse_image_request(*Json::parse(body));
    if (!req) return nullptr;
    auto j = h.state()->image->submit("alice", *req);
    return j ? *j : nullptr;
}

std::span<const std::uint8_t> bytes_of(std::string_view s) {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};   // byte view of test data
}

// A WebM with `frames` VP8 key frames of w x h (the C++ writer of the engine, as Python's fake_sd_video.webm).
std::string fake_webm(std::uint32_t w, std::uint32_t h, int frames) {
    std::vector<std::string> vp8;
    for (int i = 0; i < frames; ++i) {
        std::string f = std::string("\x10\x02\x00\x9d\x01\x2a", 6);
        f += static_cast<char>(w & 0xff);
        f += static_cast<char>(w >> 8);
        f += static_cast<char>(h & 0xff);
        f += static_cast<char>(h >> 8);
        f += std::string(32, static_cast<char>(i));
        vp8.push_back(std::move(f));
    }
    return IG::webm_from_vp8(vp8, w, h, 8);
}

std::string le16(std::uint16_t v) { return {static_cast<char>(v & 0xff), static_cast<char>(v >> 8)}; }
std::string le32(std::uint32_t v) { return le16(static_cast<std::uint16_t>(v & 0xffff)) + le16(static_cast<std::uint16_t>(v >> 16)); }
std::string ck(std::string_view id, std::string_view body) {
    std::string out = std::string(id) + le32(static_cast<std::uint32_t>(body.size())) + std::string(body);
    if (body.size() % 2 != 0) out += '\0';
    return out;
}
// test_videogen._avi: MJPEG video + 16-bit stereo 48 kHz PCM, the layout sd-cli writes for clips with sound.
std::string avi(const std::vector<std::string>& jpegs, std::string_view pcm) {
    const std::string wfx = le16(1) + le16(2) + le32(48000) + le32(192000) + le16(4) + le16(16);
    const std::string hdrl = std::string("LIST") + le32(4) + "hdrl";
    const std::string strl = ck("LIST", "strl" + ck("strh", "vidsMJPG" + std::string(48, '\0'))) +
                             ck("LIST", "strl" + ck("strh", "auds" + std::string(52, '\0')) + ck("strf", wfx));
    std::string movi;
    for (const auto& j : jpegs) movi += ck("00dc", j);
    movi += ck("01wb", pcm);
    const std::string body = "AVI " + hdrl + strl + ck("LIST", "movi" + movi);
    return "RIFF" + le32(static_cast<std::uint32_t>(body.size())) + body;
}

std::string role_of(const astrala::app::Feature& f, std::string_view pattern) {
    for (const auto& r : f.policy)
        if (r.pattern == pattern) return std::string(astrala::app::role_name(r.role));
    return {};
}

}   // namespace

// test_imagegen.py test_sdcpp_process_exits_after_job_and_on_cancel
TEST(imagegen_ported_sdcpp_process_exits_after_job_and_on_cancel) {
    ::setenv("SECRET_FOR_TEST", "x", 1);
    Harness h("port-exit");
    auto j = image_job(h, R"({"prompt": "a lighthouse", "n": 2, "size": "512x512"})");
    REQUIRE(j != nullptr);
    REQUIRE(h.state()->image->wait(j, 30).has_value());
    Json pj = h.state()->image->public_job(*j);
    CHECK_EQ(std::string(pj["status"].string_or("")), "done");
    CHECK(j->steps > 0 && j->step == j->steps);   // steps reported by the engine
    REQUIRE(pj["images"].size() == 2U);
    CHECK_EQ(pj["images"][0]["width"].int_or(0), 64);   // what the engine wrote, read from the PNG
    REQUIRE(j->pid.load() > 0);
    CHECK(gone(j->pid.load()));                       // unloaded: the engine process is gone
    // cancel while sampling: the process group is killed
    auto k = image_job(h, R"({"prompt": "hang please"})");
    REQUIRE(k != nullptr);
    for (int i = 0; i < 250 && k->pid.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ(std::string(h.state()->image->public_job(*k)["status"].string_or("")), "running");
    const pid_t kp = k->pid.load();
    REQUIRE(kp > 0);
    CHECK(h.state()->image->cancel("alice", k->id));
    REQUIRE(h.state()->image->wait(k, 15).has_value());
    CHECK_EQ(std::string(h.state()->image->public_job(*k)["status"].string_or("")), "cancelled");
    CHECK(gone(kp));
    // an engine error ("out of memory" in its output): reported, and the process is gone
    auto f = image_job(h, R"({"prompt": "crash now"})");
    REQUIRE(f != nullptr);
    REQUIRE(h.state()->image->wait(f, 30).has_value());
    pj = h.state()->image->public_job(*f);
    CHECK_EQ(std::string(pj["status"].string_or("")), "error");
    CHECK(pj["error"].string_or("").find("out of memory") != std::string::npos);
    REQUIRE(f->pid.load() > 0);
    CHECK(gone(f->pid.load()));
    ::unsetenv("SECRET_FOR_TEST");
}

// test_imagegen.py test_feature_policy_and_hook + test_videogen.py test_feature_policy
TEST(imagegen_ported_feature_policy_and_hook) {
    IG::register_classifiers();   // hub.EXTRA_CLASSIFIERS: the library classifies image models through feat_imagegen
    lm::RepoMeta meta;
    meta.repo = "stable-diffusion-v1-5/stable-diffusion-v1-5";
    const Json c = lm::classify({"v1-5-pruned-emaonly.safetensors"}, meta);
    CHECK_EQ(std::string(c["task"].string_or("")), "image");
    for (const auto* f : {&astrala_feature_imagegen(), &astrala_feature_videogen()}) {
        REQUIRE(!f->policy.empty());
        for (const auto& r : f->policy) CHECK(r.role == astrala::app::Role::user || r.role == astrala::app::Role::admin);
    }
    CHECK_EQ(role_of(astrala_feature_imagegen(), R"(^/api/imagegen/setup$)"), "admin");
    CHECK_EQ(role_of(astrala_feature_videogen(), R"(^/api/videogen/setup$)"), "admin");
    CHECK_EQ(std::string(media::mime_type(media::Kind::webm)), "video/webm");   // M.MEDIA_TYPES["webm"]
}

// test_imagegen.py test_reranker_classified_and_served_then_stopped_when_idle (the classification and the library half)
TEST(imagegen_ported_reranker_classified) {
    const Json out = IG::classify_image({"qwen3-reranker-0.6b-q8_0.gguf"}, Json(), {"gguf", "text-ranking"}, std::nullopt,
                                        std::string("text-ranking"), "ggml-org/Qwen3-Reranker-0.6B-Q8_0-GGUF");
    CHECK_EQ(std::string(out["type"].string_or("")), "reranker");
    CHECK_EQ(std::string(out["task"].string_or("")), "reranker");
    Harness h("port-rerank", Json::object({{"ggml-org/Qwen3-Reranker-0.6B-Q8_0-GGUF", arr({Json("qwen3-reranker-0.6b-q8_0.gguf")})}}));
    const Json rr = IG::local_rerankers(IG::library_items(h.svc()));
    REQUIRE(rr.size() == 1U);
    CHECK(rr[0]["path"].string_or("").ends_with(".gguf"));
}

// test_imagegen.py test_image_job_waits_for_other_heavy_job
TEST(imagegen_ported_image_job_waits_for_other_heavy_job) {
    namespace fp = astrala::feat_providers;
    Harness h("port-heavy");
    {
        auto video = fp::heavy("video", "a clip");
        REQUIRE(video.has_value());
        auto j = image_job(h, R"({"prompt": "x"})");
        REQUIRE(j != nullptr);
        Json pj;
        for (int i = 0; i < 100; ++i) {
            pj = h.state()->image->public_job(*j);
            if (pj["phase"].string_or("") == "waiting") break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK_EQ(std::string(pj["status"].string_or("")), "running");
        CHECK_EQ(std::string(pj["phase"].string_or("")), "waiting");
        CHECK(pj["images"].size() == 0U);
        video = astrala::Result<fp::HeavyJob>(fp::HeavyJob());   // release
        REQUIRE(h.state()->image->wait(j, 20).has_value());
        CHECK_EQ(std::string(h.state()->image->public_job(*j)["status"].string_or("")), "done");
        CHECK(!fp::gpu_status()["busy"].truthy());
    }
    {   // cancelled while waiting for the machine: never runs
        auto video = fp::heavy("video", "a clip");
        REQUIRE(video.has_value());
        auto k = image_job(h, R"({"prompt": "y"})");
        REQUIRE(k != nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(h.state()->image->cancel("alice", k->id));
        REQUIRE(h.state()->image->wait(k, 5).has_value());
        CHECK_EQ(std::string(h.state()->image->public_job(*k)["status"].string_or("")), "cancelled");
        CHECK_EQ(k->pid.load(), 0);
    }
}

// test_videogen.py test_webm_info_and_poster
TEST(videogen_ported_webm_info_and_poster) {
    const std::string data = fake_webm(32, 16, 5);
    const auto info = media::webm_info(bytes_of(data));
    REQUIRE(info.has_value());
    CHECK(info->codec == std::optional<std::string>("V_VP8"));
    CHECK(info->width == std::optional<std::uint64_t>(32) && info->height == std::optional<std::uint64_t>(16));
    CHECK_EQ(info->frames, 5U);
    const auto poster = media::poster_from_webm(bytes_of(data));
    REQUIRE(poster.has_value());
    CHECK_EQ(std::string(media::kind_name(media::sniff(*poster))), "webp");
    const auto probed = media::probe_image(*poster);   // the size from the WebP header (Python opened it with PIL)
    REQUIRE(probed.has_value());
    CHECK(probed->width == 32 && probed->height == 16);
    CHECK(!media::webm_info(bytes_of("RIFF....AVI ")).has_value());
    CHECK(!media::poster_from_webm(bytes_of(std::string("\x1a\x45\xdf\xa3\x80", 5))).has_value());
}

// test_videogen.py test_process_exits_after_job_on_cancel_and_on_error
TEST(videogen_ported_process_exits_after_job_on_cancel_and_on_error) {
    Json lib = wan_library();
    lib.set("QuantStack/Wan2.2-TI2V-5B-GGUF", arr({Json("Wan2.2-TI2V-5B-Q8_0.gguf")}));
    lib.set("Comfy-Org/Wan-2.2", arr({Json("split_files/vae/wan2.2_vae.safetensors")}));
    Harness h("port-vexit", lib);
    std::string ti2v;
    for (const auto& m : h.state()->video->local().items())
        if (m["family"].string_or("") == "wan-2.2-ti2v-5b" && m["ready"].truthy()) ti2v = m["id"].str();
    REQUIRE(!ti2v.empty());
    auto canvas = media::RgbaImage::create(64, 32);
    REQUIRE(canvas.has_value());
    for (std::size_t i = 0; i < canvas->pixels().size(); i += 4) {
        canvas->pixels()[i] = 200;
        canvas->pixels()[i + 1] = 10;
        canvas->pixels()[i + 2] = 10;
        canvas->pixels()[i + 3] = 255;
    }
    const auto png = media::encode_png(*canvas);
    REQUIRE(png.has_value());
    auto req = IG::parse_video_request(*Json::parse(R"({"prompt": "a lighthouse", "steps": 4, "frames": 9, "size": "512x256", "model": ")" +
                                                    ti2v + R"("})"),
                                       std::string(png->begin(), png->end()));
    REQUIRE(req.has_value());
    auto j = h.state()->video->submit("alice", *req);
    REQUIRE(j.has_value());
    REQUIRE(h.state()->video->wait(*j, 30).has_value());
    Json pj = h.state()->video->public_job(**j);
    CHECK_EQ(std::string(pj["status"].string_or("")), "done");
    CHECK_EQ((*j)->step, 4);
    CHECK_EQ((*j)->steps, 4);
    CHECK_EQ(pj["video"]["frames"].int_or(0), 9);
    CHECK_EQ(std::string(pj["video"]["kind"].string_or("")), "i2v");
    // read from the WebM the engine wrote (the fake writes the -W x -H it was given)
    auto stored = IG::find_file(h.data(), "alice", pj["video"]["url"].str().substr(pj["video"]["url"].str().rfind('/') + 1));
    REQUIRE(stored.has_value());
    std::ifstream in(stored->first, std::ios::binary);
    const std::string webm((std::istreambuf_iterator<char>(in)), {});
    const auto info = media::webm_info(bytes_of(webm));
    REQUIRE(info.has_value());
    CHECK(info->width == std::optional<std::uint64_t>(static_cast<std::uint64_t>(pj["video"]["width"].int_or(-1))));
    CHECK(info->height == std::optional<std::uint64_t>(static_cast<std::uint64_t>(pj["video"]["height"].int_or(-1))));
    REQUIRE((*j)->pid.load() > 0);
    CHECK(gone((*j)->pid.load()));   // memory returned: the process is gone
    // cancel while sampling
    auto kreq = IG::parse_video_request(*Json::parse(R"({"prompt": "hang please", "steps": 30})"));
    REQUIRE(kreq.has_value());
    auto k = h.state()->video->submit("alice", *kreq);
    REQUIRE(k.has_value());
    for (int i = 0; i < 300 && (*k)->pid.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const pid_t kp = (*k)->pid.load();
    REQUIRE(kp > 0);
    CHECK_EQ(std::string(h.state()->video->public_job(**k)["status"].string_or("")), "running");
    CHECK(h.state()->video->cancel("alice", (*k)->id));
    REQUIRE(h.state()->video->wait(*k, 15).has_value());
    CHECK_EQ(std::string(h.state()->video->public_job(**k)["status"].string_or("")), "cancelled");
    CHECK(gone(kp));
    // an engine error
    auto freq = IG::parse_video_request(*Json::parse(R"({"prompt": "crash now", "steps": 2})"));
    REQUIRE(freq.has_value());
    auto f = h.state()->video->submit("alice", *freq);
    REQUIRE(f.has_value());
    REQUIRE(h.state()->video->wait(*f, 30).has_value());
    pj = h.state()->video->public_job(**f);
    CHECK_EQ(std::string(pj["status"].string_or("")), "error");
    CHECK(pj["error"].string_or("").find("out of memory") != std::string::npos);
    REQUIRE((*f)->pid.load() > 0);
    CHECK(gone((*f)->pid.load()));
}

// test_videogen.py test_avi_to_webm_and_wav
TEST(videogen_ported_avi_to_webm_and_wav) {
    if (!media::webp_encoding_available()) {
        std::fputs("  [skip] this system's ImageIO cannot write WebP\n", stderr);
        return;
    }
    std::vector<std::string> jpegs;
    for (int i = 0; i < 3; ++i) {
        auto im = media::RgbaImage::create(64, 32);
        REQUIRE(im.has_value());
        for (std::size_t p = 0; p < im->pixels().size(); p += 4) {
            im->pixels()[p] = static_cast<std::uint8_t>(40 * i);
            im->pixels()[p + 1] = 90;
            im->pixels()[p + 2] = 160;
            im->pixels()[p + 3] = 255;
        }
        auto jpg = media::encode_jpeg(*im);
        REQUIRE(jpg.has_value());
        jpegs.emplace_back(jpg->begin(), jpg->end());
    }
    std::string pcm;
    for (int i = 0; i < 2400; ++i) pcm += le16(1000) + le16(static_cast<std::uint16_t>(-1000 & 0xffff));
    auto out = IG::avi_to_webm_wav(avi(jpegs, pcm), 24);
    REQUIRE(out.has_value());
    const auto info = media::webm_info(bytes_of(out->first));
    REQUIRE(info.has_value());
    CHECK(info->codec == std::optional<std::string>("V_VP8"));
    CHECK_EQ(info->frames, 3U);
    CHECK(info->width == std::optional<std::uint64_t>(64) && info->height == std::optional<std::uint64_t>(32));
    const auto poster = media::poster_from_webm(bytes_of(out->first));
    REQUIRE(poster.has_value());
    CHECK_EQ(std::string(media::kind_name(media::sniff(*poster))), "webp");
    REQUIRE(out->second.has_value());
    const std::string& wav = *out->second;
    REQUIRE(wav.size() >= 44);
    CHECK(wav.substr(0, 4) == "RIFF" && wav.substr(8, 4) == "WAVE" && wav.substr(44) == pcm);
    CHECK_EQ(static_cast<unsigned char>(wav[22]) | (static_cast<unsigned char>(wav[23]) << 8), 2);   // channels
    CHECK_EQ(static_cast<std::uint32_t>(static_cast<unsigned char>(wav[24])) | (static_cast<std::uint32_t>(static_cast<unsigned char>(wav[25])) << 8) |
                 (static_cast<std::uint32_t>(static_cast<unsigned char>(wav[26])) << 16) |
                 (static_cast<std::uint32_t>(static_cast<unsigned char>(wav[27])) << 24),
             48000U);
    CHECK(!IG::avi_read(std::string("RIFF\0\0\0\0WAVE", 12)).has_value());
}
