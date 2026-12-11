// Real-model image, video, speech and music through the server's routes (what the Create pages send), on
// stable-diffusion.cpp in astrala-engine: Qwen-Image 2.1 Turbo and Z-Image Turbo at 512x512, invalid requests, a
// render cancelled mid-way, the generate_image agent tool, one tiny Wan 2.1 1.3B clip (slow: ASTRALA_REAL_SKIP_SLOW=1
// skips it) and LTX-2.5 refused by the memory check (or skipped when it would actually fit and run). No whisper.cpp
// or ACE-Step model exists on this Mac: speech-to-text and music must say so clearly.
// The weights are APFS clones of the owner's Hugging Face cache files in the scratch library (rm::clone_repo).
// Skips unless ASTRALA_REAL_MODEL=1 (cpp/tests/run_real_models.sh).
#include <atomic>

#include "rm_util.hpp"

using namespace rm;

namespace {

const std::string Q4 = "llamacpp::qwen3-4b";
const std::string PNG_SIG("\x89PNG\r\n\x1a\n", 8);

std::uint32_t be32(std::string_view s, std::size_t at) {
    if (s.size() < at + 4) return 0;
    return (std::uint32_t{static_cast<unsigned char>(s[at])} << 24) | (std::uint32_t{static_cast<unsigned char>(s[at + 1])} << 16) |
           (std::uint32_t{static_cast<unsigned char>(s[at + 2])} << 8) | std::uint32_t{static_cast<unsigned char>(s[at + 3])};
}

struct Repo {
    std::string repo;
    std::vector<std::string> files;
};
const std::vector<Repo> QWEN_IMAGE{{"unsloth/Qwen-Image-2.1-Turbo-GGUF", {"qwen-image-2.1-turbo-Q8_0.gguf"}},
                                   {"Comfy-Org/Qwen-Image-2.1", {"vae/qwen_image_2.1_vae_bf16.safetensors"}},
                                   {"Qwen/Qwen3-VL-8B-Instruct-GGUF", {"Qwen3VL-8B-Instruct-Q8_0.gguf"}}};
const std::vector<Repo> Z_IMAGE{{"leejet/Z-Image-Turbo-GGUF", {"z_image_turbo-Q3_K.gguf"}},
                                {"unsloth/Qwen3-4B-GGUF", {"Qwen3-4B-Q4_K_M.gguf"}},
                                {"Comfy-Org/z_image_turbo", {"split_files/vae/ae.safetensors"}}};
const std::vector<Repo> WAN21{{"Comfy-Org/Wan-2.1", {"split_files/diffusion_models/wan2.1_t2v_1.3B_fp16.safetensors", "split_files/vae/wan_2.1_vae.safetensors"}},
                              {"city96/umt5-xxl-encoder-gguf", {"umt5-xxl-encoder-Q8_0.gguf"}}};
const std::vector<Repo> LTX{{"unsloth/LTX-2.5-GGUF", {"ltx-2.5-22b-dev-Q4_K_M.gguf", "vae/ltx-2.5-video-vae-conv-bf16.safetensors",
                                                      "vae/ltx-2.5-audio-vae-bf16.safetensors",
                                                      "text_encoders/gemma4-12b-with-proj-ltx-2.5-bf16.safetensors"}}};

bool have(const std::vector<Repo>& rs) {
    for (const auto& r : rs)
        for (const auto& f : r.files)
            if (hub_file(r.repo, f).empty()) return false;
    return true;
}
std::uint64_t bytes_of(const std::vector<Repo>& rs) {
    std::uint64_t n = 0;
    for (const auto& r : rs)
        for (const auto& f : r.files) n += file_size_or0(hub_file(r.repo, f));
    return n;
}

struct Site {
    RealSite site;
    std::unique_ptr<Server> srv;
    std::unique_ptr<Http> h;
    std::unique_ptr<Client> c;
    std::map<std::string, bool> bundles;
    ~Site() {
        c.reset();
        h.reset();
        if (srv) srv->stop();
    }
};

Site& site() {
    return fixture<Site>("site", [] {
        require_real();
        require_engine();
        auto s = std::make_shared<Site>();
        const auto& g = gguf();
        std::string ini;
        if (!g.qwen3_4b.empty()) ini += section("qwen3-4b", {{"model", g.qwen3_4b}, {"ctx-size", "8192"}});
        s->site = make_site("real-media", ini, obj({{"default_model", Json(Q4)}}));
        const std::vector<std::pair<std::string, const std::vector<Repo>*>> all{
            {"qwen-image", &QWEN_IMAGE}, {"z-image", &Z_IMAGE}, {"wan21", &WAN21}, {"ltx", &LTX}};
        for (const auto& [name, repos] : all) {
            bool ok = have(*repos);
            for (const auto& r : *repos)
                if (ok) ok = clone_repo(s->site, r.repo, r.files);
            s->bundles[name] = ok;
        }
        s->srv = std::make_unique<Server>(s->site.data, real_options(s->site));
        s->srv->start();
        s->h = std::make_unique<Http>(s->srv->base(), HttpOptions{.timeout = 120});
        s->c = std::make_unique<Client>(s->srv->base(), HttpOptions{.timeout = 900});
        return s;
    });
}

// The image model whose id ends with `:file` (status lists library models).
Json image_model(Http& h, std::string_view file) {
    const Json st = h.get("/api/imagegen/status").json();
    for (const auto& x : st["models"].items())
        if (x["id"].str().ends_with(std::string(":") + std::string(file))) return x;
    return Json();
}
Json video_model(Http& h, std::string_view needle) {
    const Json st = h.get("/api/videogen/status").json();
    for (const auto& x : st["models"].items())
        if (has(lower(x["id"].str() + " " + x["label"].str()), needle)) return x;
    return Json();
}

Json wait_job(Http& h, const std::string& kind, const std::string& jid, double timeout, const std::function<void(const Json&)>& on = {}) {
    const double t0 = now_s();
    Json j;
    while (now_s() - t0 < timeout) {
        j = h.get("/api/" + kind + "/jobs/" + jid).json();
        if (on) on(j);
        const auto s = j["status"].str();
        if (s == "done" || s == "error" || s == "cancelled") return j;
        sleep_s(0.5);
    }
    return j;
}

// No engine program of this server's data folder is running (sd-cli children are descendants of the server).
bool engine_children(Server& srv) {
    for (int pid : descendants(srv.pid())) {
        auto r = run_command({"/bin/ps", "-o", "command=", "-p", std::to_string(pid)}, environ_pairs());
        if (has(r.output, "astrala-engine") && (has(r.output, "sd-cli") || has(r.output, "sd-server"))) return true;
    }
    return false;
}

void one_image(Site& s, const std::string& family, const std::vector<Repo>& repos, const std::string& file, int expect_steps) {
    if (!s.bundles[family]) skip(family + ": its weights are not all in the Hugging Face cache");
    unload_all(*s.c);
    require_memory(bytes_of(repos) + bytes_of(repos) / 10 + 2 * kGiB, family);
    Http& h = *s.h;
    const Json m = image_model(h, file);
    ASSERT_MSG(!m.is_null(), h.get("/api/imagegen/status").text.substr(0, 1500));
    ASSERT_MSG(m["ready"].truthy(), m.dump());
    const double t0 = now_s();
    auto r = h.post("/api/imagegen/jobs", {.json = obj({{"prompt", Json("a red apple on a white plate, studio photo")}, {"size", Json("512x512")},
                                                         {"seed", Json(7)}, {"model", m["id"]}})});
    ASSERT_MSG(r.status_code == 200, r.text);
    std::set<std::int64_t> steps;
    const Json j = wait_job(h, "imagegen", r.json()["id"].str(), 900, [&](const Json& x) {
        if (x["phase"].str() == "sampling") steps.insert(x["step"].int_or(-1));
    });
    const double secs = now_s() - t0;
    ASSERT_MSG(j["status"] == Json("done"), j.dump().substr(0, 1500));
    metric(family + "_512_seconds", secs);
    metric(family + "_steps", to_text(j["steps"]));
    if (j["peak_rss_gb"].is_number()) metric(family + "_peak_rss_gb", j["peak_rss_gb"].double_or(0));
    CHECK(j["steps"].int_or(0) == expect_steps);
    CHECK(steps.size() >= 2);   // progress came step by step
    const std::string img = h.get(j["images"][0]["url"].str()).text;
    ASSERT_MSG(img.substr(0, 8) == PNG_SIG && be32(img, 16) == 512 && be32(img, 20) == 512, std::format("{} bytes", img.size()));
    CHECK(img.size() > 50'000);   // a picture, not a flat frame
    const auto out = s.site.data.parent_path() / "outputs";
    stdfs::create_directories(out);
    write_file(out / (family + "-512.png"), img);
    CHECK(wait_for([&] { return !engine_children(*s.srv); }, 15));   // the engine exited: its memory is back
}

}   // namespace

TEST(test_real_image_qwen_image_turbo_512) {
    auto& s = site();
    one_image(s, "qwen-image", QWEN_IMAGE, "qwen-image-2.1-turbo-Q8_0.gguf", 8);
}

TEST(test_real_image_z_image_turbo_512) {
    auto& s = site();
    one_image(s, "z-image", Z_IMAGE, "z_image_turbo-Q3_K.gguf", 8);
}

TEST(test_real_image_invalid_requests) {
    auto& s = site();
    Http& h = *s.h;
    if (!s.bundles["z-image"]) skip("z-image weights absent");
    const Json m = image_model(h, "z_image_turbo-Q3_K.gguf");
    REQUIRE(!m.is_null());
    auto job = [&](Json extra) {
        Json b = obj({{"prompt", Json("a cat")}, {"model", m["id"]}, {"size", Json("512x512")}});
        for (const auto& [k, v] : extra.members()) b.set(k, v);
        return h.post("/api/imagegen/jobs", {.json = b});
    };
    for (const Json& bad : {J(R"({"size": "100x100"})"), J(R"({"size": "99999x99999"})"), J(R"({"size": "abc"})"), J(R"({"steps": 0})"),
                            J(R"({"steps": 101})"), J(R"({"steps": "many"})"), J(R"({"prompt": ""})"), J(R"({"prompt": "   "})"),
                            J(R"({"n": 9})"), J(R"({"seed": "x"})"), J(R"({"cfg_scale": 99})"), J(R"({"model": "local::nope:nope.gguf"})")}) {
        auto r = job(bad);
        ASSERT_MSG(r.status_code >= 400 && (r.status_code < 500 || (r.status_code == 503 && bad.contains("model") && has(r.text, "nope"))), bad.dump() + " -> " + std::to_string(r.status_code) + " " + r.text.substr(0, 300));
    }
    // a very long prompt: refused or accepted, never a 5xx
    auto r = job(obj({{"prompt", Json(std::string(200'000, 'a'))}, {"steps", Json(1)}}));
    CHECK(r.status_code < 500);
    if (r.status_code == 200) {
        auto j = wait_job(h, "imagegen", r.json()["id"].str(), 600);
        CHECK(j["status"].str() == "done" || j["status"].str() == "error");
        metric("long_prompt_outcome", j["status"].str() + " " + to_text(j["error"]).substr(0, 200));
    }
    // unknown job ids
    CHECK(h.get("/api/imagegen/jobs/nope").status_code == 404);
    CHECK(h.post("/api/imagegen/jobs/nope/cancel").status_code == 404);
    REQUIRE(h.get("/healthz").status_code == 200);
}

TEST(test_real_image_cancel_mid_render) {
    auto& s = site();
    Http& h = *s.h;
    if (!s.bundles["z-image"]) skip("z-image weights absent");
    unload_all(*s.c);
    require_memory(bytes_of(Z_IMAGE) + 3 * kGiB, "Z-Image Turbo");
    const Json m = image_model(h, "z_image_turbo-Q3_K.gguf");
    auto r = h.post("/api/imagegen/jobs", {.json = obj({{"prompt", Json("a mountain lake at dawn")}, {"size", Json("1024x1024")}, {"model", m["id"]},
                                                         {"steps", Json(20)}})});
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string jid = r.json()["id"].str();
    bool cancelled = false;
    double t_cancel = 0;
    const Json j = wait_job(h, "imagegen", jid, 900, [&](const Json& x) {
        if (!cancelled && x["phase"].str() == "sampling" && x["step"].int_or(0) >= 1) {
            cancelled = true;
            t_cancel = now_s();
            auto c = h.post("/api/imagegen/jobs/" + jid + "/cancel");
            CHECK(c.status_code == 200);
        }
    });
    REQUIRE(cancelled);
    metric("cancel_to_stopped_seconds", now_s() - t_cancel);
    ASSERT_MSG(j["status"] == Json("cancelled"), j.dump().substr(0, 800));
    CHECK(now_s() - t_cancel < 20);
    CHECK(wait_for([&] { return !engine_children(*s.srv); }, 15));
    // the next job runs normally
    r = h.post("/api/imagegen/jobs", {.json = obj({{"prompt", Json("a blue cube")}, {"size", Json("256x256")}, {"model", m["id"]}})});
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json j2 = wait_job(h, "imagegen", r.json()["id"].str(), 600);
    ASSERT_MSG(j2["status"] == Json("done"), j2.dump().substr(0, 800));
}

TEST(test_real_image_as_an_agent_tool) {
    auto& s = site();
    Http& h = *s.h;
    Client& c = *s.c;
    if (!s.bundles["z-image"] || gguf().qwen3_4b.empty()) skip("z-image weights or Qwen3-4B absent");
    unload_all(c);
    require_memory(bytes_of(Z_IMAGE) + file_size_or0(gguf().qwen3_4b) + 3 * kGiB, "Qwen3-4B chat + Z-Image Turbo");
    const Json m = image_model(h, "z_image_turbo-Q3_K.gguf");
    auto put = h.put("/api/settings", {.json = obj({{"media_image_model", m["id"]}})});
    ASSERT_MSG(put.status_code == 200, put.text);
    (void)c.load(Q4);
    const Json a = c.post("/api/agents", obj({{"name", Json("Painter")}, {"model", Json(Q4)}, {"tools", arr({Json("generate_image")})},
                                              {"instructions", Json("When asked for a picture, call generate_image. Be brief.")}}));
    const double t0 = now_s();
    auto r = c.chat(user_msg("Make a picture of a red apple on a table."),
                    obj({{"agent_id", a["id"]}, {"model", Json(Q4)}, {"settings", J(R"({"reasoning": "off", "max_tokens": 300})")}}));
    metric("agent_image_seconds", now_s() - t0);
    ASSERT_MSG(r.errors.empty() && !r.calls.empty() && r.calls[0]["name"] == Json("generate_image"), r.text + " " + join(r.errors));
    REQUIRE(!r.results.empty());
    const std::string res = to_text(r.results[0]["content"]);
    ASSERT_MSG(has(res, "/api/media/files/"), res);
    const auto at = res.find("/api/media/files/");
    std::string url = res.substr(at);
    url = url.substr(0, url.find_first_of(" \n)\"'"));
    const std::string img = h.get(url).text;
    CHECK(img.substr(0, 8) == PNG_SIG);
    unload_all(c);
}

TEST(test_real_video_wan21_tiny_clip) {
    require_not_slow("Wan 2.1 video");
    auto& s = site();
    Http& h = *s.h;
    if (!s.bundles["wan21"]) skip("Wan 2.1 1.3B, its VAE or the umt5 encoder is not in the cache");
    unload_all(*s.c);
    require_memory(bytes_of(WAN21) + bytes_of(WAN21) / 10 + 3 * kGiB, "Wan 2.1 1.3B");
    const Json m = video_model(h, "1.3b");
    ASSERT_MSG(!m.is_null(), h.get("/api/videogen/status").text.substr(0, 1500));
    ASSERT_MSG(m["ready"].truthy(), m.dump());
    // invalid requests first (cheap)
    for (const Json& bad : {J(R"({"frames": 2})"), J(R"({"frames": 1000})"), J(R"({"width": 100, "height": 100})"), J(R"({"steps": 0})"),
                            J(R"({"fps": 1})"), J(R"({"width": 512})")}) {
        Json b = obj({{"prompt", Json("a boat")}, {"model", m["id"]}});
        for (const auto& [k, v] : bad.members()) b.set(k, v);
        auto r = h.post("/api/videogen/jobs", {.json = b});
        CHECK(r.status_code >= 400 && r.status_code < 500);
    }
    const double t0 = now_s();
    auto r = h.post("/api/videogen/jobs", {.json = obj({{"prompt", Json("a small sailing boat on a calm sea, sunny")}, {"model", m["id"]},
                                                         {"width", Json(320)}, {"height", Json(256)}, {"frames", Json(9)}, {"steps", Json(4)},
                                                         {"seed", Json(5)}})});
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json j = wait_job(h, "videogen", r.json()["id"].str(), 1800);
    metric("wan21_seconds", now_s() - t0);
    ASSERT_MSG(j["status"] == Json("done"), j.dump().substr(0, 1500));
    std::string url;
    for (const char* k : {"videos", "outputs"})
        if (j[k].is_array() && j[k].size() > 0) url = j[k][0]["url"].str();
    if (url.empty() && j["video"].is_object()) url = j["video"]["url"].str();
    if (url.empty()) url = j["url"].str();
    ASSERT_MSG(!url.empty(), j.dump().substr(0, 1500));
    const std::string vid = h.get(url).text;
    const bool mp4 = vid.size() > 12 && vid.substr(4, 4) == "ftyp";
    const bool webp_or_avi = vid.size() > 12 && vid.substr(0, 4) == "RIFF";
    const bool gif = vid.substr(0, 3) == "GIF";
    const bool webm = vid.substr(0, 4) == std::string("\x1a\x45\xdf\xa3", 4) && has(vid.substr(0, 64), "webm");
    metric("wan21_container", mp4 ? "mp4" : webm ? "webm" : gif ? "gif" : "riff");
    ASSERT_MSG(mp4 || webp_or_avi || gif || webm, std::format("{} bytes, head {}", vid.size(), vid.substr(0, 16)));
    CHECK(vid.size() > 10'000);
    write_file(s.site.data.parent_path() / "outputs" / (std::string("wan21-tiny") + (mp4 ? ".mp4" : webm ? ".webm" : gif ? ".gif" : ".riff")), vid);
    CHECK(wait_for([&] { return !engine_children(*s.srv); }, 15));
}

TEST(test_real_video_ltx25_refused_by_the_memory_check) {
    auto& s = site();
    Http& h = *s.h;
    if (!s.bundles["ltx"]) skip("LTX-2.5 weights absent");
    unload_all(*s.c);
    const std::uint64_t weights = bytes_of(LTX);
    const std::uint64_t avail = available_bytes();
    metric("ltx_weights_gb", gb(weights));
    metric("available_gb", gb(avail));
    // The engine check needs weights + 10% + working memory with 1 GiB kept free. When this Mac could hold that right
    // now, the job would really run a 22B video model: not something this suite does.
    if (avail > weights + weights / 10 + kGiB)
        skip(std::format("LTX-2.5 ({:.1f} GB of weights) would fit in the {:.1f} GB available now and really run; not started",
                         gb(weights), gb(avail)));
    const Json m = video_model(h, "ltx");
    ASSERT_MSG(!m.is_null(), h.get("/api/videogen/status").text.substr(0, 1500));
    auto r = h.post("/api/videogen/jobs", {.json = obj({{"prompt", Json("a boat")}, {"model", m["id"]}, {"frames", Json(9)}, {"steps", Json(2)}})});
    if (r.status_code != 200) {
        metric("ltx_outcome", std::format("{} {}", r.status_code, r.text.substr(0, 300)));
        CHECK(r.status_code < 500);
        return;
    }
    const std::string jid = r.json()["id"].str();
    Json j = wait_job(h, "videogen", jid, 120, [&](const Json& x) {
        // never let it render: if it got past the check, stop it at once
        if (x["phase"].str() == "sampling") (void)h.post("/api/videogen/jobs/" + jid + "/cancel");
    });
    metric("ltx_outcome", j["status"].str() + ": " + to_text(j["error"]).substr(0, 300));
    ASSERT_MSG(j["status"] == Json("error") && has(lower(to_text(j["error"])), "memory"), j.dump().substr(0, 1000));
    CHECK(wait_for([&] { return !engine_children(*s.srv); }, 30));
}

TEST(test_real_speech_to_text_and_music_without_models) {
    auto& s = site();
    Http& h = *s.h;
    const Json ain = h.get("/api/audioin/status").json();
    const Json agen = h.get("/api/audiogen/status").json();
    metric("audioin_status", ain.dump().substr(0, 200));
    metric("audiogen_status", agen.dump().substr(0, 200));
    // a 1 s silent 16 kHz WAV
    std::string wav = "RIFF";
    auto le32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) wav.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    };
    auto le16 = [&](std::uint16_t v) {
        wav.push_back(static_cast<char>(v & 0xFF));
        wav.push_back(static_cast<char>(v >> 8));
    };
    le32(36 + 32000);
    wav += "WAVEfmt ";
    le32(16);
    le16(1);
    le16(1);
    le32(16000);
    le32(32000);
    le16(2);
    le16(16);
    wav += "data";
    le32(32000);
    wav.append(32000, '\0');
    auto t = h.post("/v1/audio/transcriptions", {.data = {{"model", "whisper-1"}}, .files = {{"file", "a.wav", wav, "audio/wav"}}});
    metric("transcription_without_model", std::format("{} {}", t.status_code, t.text.substr(0, 200)));
    CHECK(t.status_code >= 400 && t.status_code < 600 && t.status_code != 500);
    CHECK(has(lower(t.text), "model") || has(lower(t.text), "whisper") || has(lower(t.text), "speech"));
    auto sp = h.post("/v1/audio/speech", {.json = J(R"({"model": "tts-1", "input": "hello", "voice": "alloy"})")});
    metric("speech_without_model", std::format("{} {}", sp.status_code, sp.text.substr(0, 200)));
    CHECK(sp.status_code >= 400 && sp.status_code != 500);
    auto mu = h.post("/api/audiogen/jobs", {.json = J(R"({"kind": "music", "prompt": "calm piano music", "seconds": 5})")});
    metric("music_without_model", std::format("{} {}", mu.status_code, mu.text.substr(0, 200)));
    if (mu.status_code == 200) {
        const Json j = wait_job(h, "audiogen", mu.json()["id"].str(), 60);
        metric("music_job", j["status"].str() + ": " + to_text(j["error"]).substr(0, 200));
        CHECK(j["status"] == Json("error") && !to_text(j["error"]).empty());
    } else {
        CHECK(mu.status_code >= 400 && mu.status_code != 500);
        CHECK(has(lower(mu.text), "model") || has(lower(mu.text), "ace"));
    }
    REQUIRE(h.get("/healthz").status_code == 200);
}

KIT_MAIN
