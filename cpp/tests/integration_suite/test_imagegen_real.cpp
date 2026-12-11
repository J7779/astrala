// Port of tests/integration/test_imagegen_real.py: real models end to end through a test server (skipped when the
// weights are absent): Qwen-Image 2.1 Turbo on stable-diffusion.cpp (one 512x512 image in 8 steps, then the engine
// process is gone); Qwen3-Reranker-0.6B through /v1/rerank on llama.cpp, stopped after the idle time; one 1024-class
// image per other tested family, kept in .test-data/images-outputs/. real_model: runs only with ASTRALA_REAL_MODEL=1.
#include "astrala/platform/paths.hpp"
#include "i2_common.hpp"

using namespace i2;

namespace {

stdfs::path hub() {
    if (auto v = getenv_str("HF_HUB_CACHE"); v && !v->empty()) return *v;
    return stdfs::path(getenv_str("HOME").value_or("")) / ".cache" / "huggingface" / "hub";
}

using Need = std::pair<std::string, std::string>;
const std::vector<Need> NEED{{"unsloth/Qwen-Image-2.1-Turbo-GGUF", "qwen-image-2.1-turbo-Q8_0.gguf"},
                             {"Comfy-Org/Qwen-Image-2.1", "vae/qwen_image_2.1_vae_bf16.safetensors"},
                             {"Qwen/Qwen3-VL-8B-Instruct-GGUF", "Qwen3VL-8B-Instruct-Q8_0.gguf"}};
const Need RERANK{"ggml-org/Qwen3-Reranker-0.6B-Q8_0-GGUF", "qwen3-reranker-0.6b-q8_0.gguf"};
// The image engine: the single astrala-engine program found by platform::engine_program() (same search and checks as
// the server; engines/sdcpp is gone). An empty path when none is found: the tests skip.
stdfs::path sdcli() { return astrala::platform::engine_program().value_or(stdfs::path()); }

bool have(const Need& n) {
    std::string dashed = n.first;
    for (std::size_t p; (p = dashed.find('/')) != std::string::npos;) dashed.replace(p, 1, "--");
    const auto snaps = hub() / ("models--" + dashed) / "snapshots";
    std::error_code ec;
    if (!stdfs::is_directory(snaps, ec)) return false;
    for (const auto& s : stdfs::directory_iterator(snaps, ec))
        if (stdfs::exists(s.path() / n.second, ec)) return true;
    return false;
}
bool have_all(const std::vector<Need>& v) {
    for (const auto& n : v)
        if (!have(n)) return false;
    return true;
}

bool pgrep(const std::string& pattern) {
    auto r = run_command({"/usr/bin/pgrep", "-f", pattern}, environ_pairs());
    return r.output.find_first_not_of(" \t\r\n") != std::string::npos;
}
bool sd_running() { return pgrep(sdcli().string()); }

std::vector<std::pair<std::string, std::string>> hub_env() { return {{"HF_HUB_CACHE", hub().string()}, {"HF_HUB_OFFLINE", "1"}}; }

}   // namespace

TEST(test_qwen_image_turbo_generates_and_unloads) {
    require_real_model_stage();
    if (!(path_exists(sdcli()) && have_all(NEED))) skip("Qwen-Image 2.1 Turbo bundle or sd-cli absent");
    const auto data = make_data("imagegen-real", {.settings = J(R"({"idle_unload_seconds": 5, "preload_on_open": false})"), .lfm = false});
    Server srv(data, {.env = hub_env()});
    srv.start();
    Http c(srv.base(), {.timeout = 60});
    const Json st = c.get("/api/imagegen/status").json();
    Json m;
    for (const auto& x : st["models"].items())
        if (x["ready"].truthy() && x["turbo"].truthy()) { m = x; break; }
    REQUIRE(!m.is_null());
    auto r = c.post("/api/imagegen/jobs", {.json = obj({{"prompt", "a red apple on a white plate, studio photo"}, {"size", "512x512"},
                                                        {"seed", 3}, {"model", m["id"]}})});
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string jid = r.json()["id"].str();
    std::set<std::int64_t> seen_steps;
    const double t0 = now_s();
    Json j;
    while (now_s() - t0 < 900) {
        j = c.get("/api/imagegen/jobs/" + jid).json();
        if (j["phase"].str() == "sampling") seen_steps.insert(j["step"].int_or(-1));
        const auto s = j["status"].str();
        if (s == "done" || s == "error" || s == "cancelled") break;
        sleep_s(0.5);
    }
    ASSERT_MSG(j["status"] == Json("done"), j.dump());
    REQUIRE(j["steps"] == Json(8) && seen_steps.size() >= 2);   // progress was reported step by step
    auto img = c.get(j["images"][0]["url"].str());
    REQUIRE(img.text.substr(0, 8) == PNG_SIG && be32(img.text, 16) == 512 && be32(img.text, 20) == 512);
    sleep_s(1);
    REQUIRE(!sd_running());   // the engine process exited: memory is free
}

TEST(test_rerank_orders_by_relevance_and_stops_when_idle) {
    require_real_model_stage();
    if (!have(RERANK) || sdcli().empty()) skip("Qwen3-Reranker GGUF or astrala-engine absent");
    const auto data = make_data("imagegen-rerank-real", {.settings = J(R"({"idle_unload_seconds": 3, "preload_on_open": false})"), .lfm = false});
    Server srv(data, {.env = hub_env()});
    srv.start();
    Http c(srv.base(), {.timeout = 300});
    const Json docs = J(R"(["Bananas are rich in potassium.", "Paris is the capital and largest city of France.",
                "The Eiffel Tower was finished in 1889.", "Python is a programming language."])");
    auto r = c.post("/v1/rerank", {.json = obj({{"query", "What is the capital of France?"}, {"documents", docs}, {"top_n", 3}})});
    ASSERT_MSG(r.status_code == 200, r.text);
    const Json res = r.json()["results"];
    ASSERT_MSG(res.size() == 3 && res[0]["index"] == Json(1), res.dump());
    REQUIRE(res[0]["relevance_score"].double_or(0) > res[res.size() - 1]["relevance_score"].double_or(0));
    REQUIRE(c.post("/v1/rerank", {.json = J(R"({"query": "x", "documents": []})")}).status_code == 400);
    auto running = [] { return pgrep("llama-server -m .*[Qq]wen3-[Rr]eranker.* --rerank"); };   // the reranker child
    const double t0 = now_s();
    while (running() && now_s() - t0 < 20) sleep_s(0.5);
    REQUIRE(!running());
}

namespace {

const std::string SIGN = R"(a wooden sign in a sunny park that says "ASTRALA" in large painted letters, photo)";

struct FamilyRun {
    std::string name;
    std::vector<Need> need;
    std::string model_file, prompt, size;
    int steps;
};

}   // namespace

// family, files that must be in the cache, model file (id suffix), prompt, size, steps the job must report
PARAM_TEST(test_family_generates_a_real_image, FamilyRun,
           {{"z-image", {"z-image", {{"leejet/Z-Image-Turbo-GGUF", "z_image_turbo-Q3_K.gguf"}, {"unsloth/Qwen3-4B-GGUF", "Qwen3-4B-Q4_K_M.gguf"},
                                     {"Comfy-Org/z_image_turbo", "split_files/vae/ae.safetensors"}}, "z_image_turbo-Q3_K.gguf", SIGN, "1024x1024", 8}},
            {"flux2-klein", {"flux2-klein", {{"leejet/FLUX.2-klein-4B-GGUF", "flux-2-klein-4b-Q4_0.gguf"}, {"unsloth/Qwen3-4B-GGUF", "Qwen3-4B-Q4_K_M.gguf"},
                                             {"Comfy-Org/flux2-klein-4B", "split_files/vae/flux2-vae.safetensors"}}, "flux-2-klein-4b-Q4_0.gguf", SIGN,
                             "1024x1024", 4}},
            {"sdxl", {"sdxl", {{"stabilityai/stable-diffusion-xl-base-1.0", "sd_xl_base_1.0.safetensors"},
                               {"madebyollin/sdxl-vae-fp16-fix", "sdxl_vae.safetensors"}}, "sd_xl_base_1.0.safetensors",
                      "a red fox sitting in fresh snow, golden hour, photo", "1024x1024", 20}},
            {"sdxl-lightning", {"sdxl-lightning", {{"stabilityai/stable-diffusion-xl-base-1.0", "sd_xl_base_1.0.safetensors"},
                                                   {"madebyollin/sdxl-vae-fp16-fix", "sdxl_vae.safetensors"},
                                                   {"ByteDance/SDXL-Lightning", "sdxl_lightning_4step_lora.safetensors"}},
                                "sd_xl_base_1.0.safetensors#lightning-4step", "a red fox sitting in fresh snow, golden hour, photo", "1024x1024", 4}},
            {"flux1-schnell", {"flux1-schnell", {{"leejet/FLUX.1-schnell-gguf", "flux1-schnell-q4_k.gguf"}, {"comfyanonymous/flux_text_encoders", "clip_l.safetensors"},
                                                 {"comfyanonymous/flux_text_encoders", "t5xxl_fp8_e4m3fn.safetensors"},
                                                 {"Comfy-Org/z_image_turbo", "split_files/vae/ae.safetensors"}}, "flux1-schnell-q4_k.gguf", SIGN, "1024x1024", 4}}}) {
    require_real_model_stage();
    const auto& [name, need, model_file, prompt, size, steps] = param;
    if (!(path_exists(sdcli()) && have_all(need))) skip(name + ": sd-cli or the pinned bundle is absent");
    const auto data = make_data("images-real-" + name, {.settings = J(R"({"preload_on_open": false})"), .lfm = false});
    Server srv(data, {.env = hub_env()});
    srv.start();
    Http c(srv.base(), {.timeout = 60});
    const Json st = c.get("/api/imagegen/status").json();
    Json m;
    for (const auto& x : st["models"].items())
        if (ends_with(x["id"].str(), ":" + model_file)) { m = x; break; }
    REQUIRE(!m.is_null());
    ASSERT_MSG(m["ready"].truthy() && m["tested"].truthy(), m.dump());
    auto r = c.post("/api/imagegen/jobs", {.json = obj({{"prompt", prompt}, {"size", size}, {"seed", 42}, {"model", m["id"]}})});
    ASSERT_MSG(r.status_code == 200, r.text);
    const std::string jid = r.json()["id"].str();
    const double t0 = now_s();
    Json j;
    while (now_s() - t0 < 1500) {
        j = c.get("/api/imagegen/jobs/" + jid).json();
        const auto s = j["status"].str();
        if (s == "done" || s == "error" || s == "cancelled") break;
        sleep_s(1);
    }
    ASSERT_MSG(j["status"] == Json("done"), j.dump());
    REQUIRE(j["steps"] == Json(steps));
    const std::string img = c.get(j["images"][0]["url"].str()).text;
    const auto x = size.find('x');
    const auto w = static_cast<std::uint32_t>(std::stoul(size.substr(0, x))), h = static_cast<std::uint32_t>(std::stoul(size.substr(x + 1)));
    REQUIRE(img.substr(0, 8) == PNG_SIG && be32(img, 16) == w && be32(img, 20) == h);
    REQUIRE(img.size() > 200'000);   // a real picture, not a flat or black frame
    const auto out = repo_root() / ".test-data" / "images-outputs";
    stdfs::create_directories(out);
    write_file(out / (name + "-" + size + ".png"), img);
    write_file(out / (name + "-" + size + ".txt"),
               std::format("model={}\nprompt={}\nsize={} steps={} seed=42\nseconds={} peak_rss_gb={}\n", m["id"].str(), prompt, size,
                           to_text(j["steps"]), to_text(j["seconds"]), to_text(j["peak_rss_gb"])));
    sleep_s(1);
    REQUIRE(!sd_running());
}

KIT_MAIN
