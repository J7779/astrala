// Port of the remaining pure tests of tests/unit/test_imagegen.py with the Python test's own inputs (builder port-u1b,
// 2026-12-10): the classification table through the library's classify (hub.classify), chat GGUFs left alone, the
// request validation table, every family resolving its companions (FAMILY_LIB), the exact sd-cli arguments per family,
// Qwen-Image 2.1's arguments, the bundles per family, and strength parsing. (Registered by the *_test.cpp glob.)
#include <fstream>

#include "families.hpp"
#include "igsupport.hpp"
#include "requests.hpp"

using namespace igt;
namespace lm = astrala::feat_localmodels;

namespace {

Json pj(std::string_view s) {
    auto r = Json::parse(s);
    return r ? *r : Json();
}

std::string snap_dir(const stdfs::path& root, std::string_view repo) {
    std::string dir = "models--" + std::string(repo);
    for (auto p = dir.find('/'); p != std::string::npos; p = dir.find('/')) dir.replace(p, 1, "--");
    return (root / dir / "snapshots" / "abc").string() + "/";
}

Json snap(const stdfs::path& root, std::string_view repo, const std::vector<std::string>& files) {
    IG::register_classifiers();
    const std::string s = snap_dir(root, repo);
    for (const auto& rel : files) {
        stdfs::create_directories(stdfs::path(s + rel).parent_path());
        std::ofstream(s + rel, std::ios::binary) << "w";
    }
    std::vector<std::string> tags;
    const Json c = lm::classify(files, lm::RepoMeta{nullptr, tags, std::nullopt, std::nullopt, std::string(repo)});
    return Json::object({{"repo", Json(std::string(repo))}, {"snapshot", Json(s.substr(0, s.size() - 1))}, {"type", c["type"]},
                         {"task", c["task"]}});
}

const std::vector<std::pair<std::string, std::vector<std::string>>>& family_lib() {
    static const std::vector<std::pair<std::string, std::vector<std::string>>> lib = {
        {"leejet/Z-Image-Turbo-GGUF", {"z_image_turbo-Q3_K.gguf"}},
        {"unsloth/Qwen3-4B-GGUF", {"Qwen3-4B-Q4_K_M.gguf"}},
        {"Comfy-Org/z_image_turbo", {"split_files/vae/ae.safetensors"}},
        {"leejet/FLUX.1-schnell-gguf", {"flux1-schnell-q4_k.gguf"}},
        {"comfyanonymous/flux_text_encoders", {"clip_l.safetensors", "t5xxl_fp8_e4m3fn.safetensors", "t5xxl_fp8_e4m3fn_scaled.safetensors"}},
        {"leejet/FLUX.2-klein-4B-GGUF", {"flux-2-klein-4b-Q4_0.gguf"}},
        {"Comfy-Org/flux2-klein-4B", {"split_files/vae/flux2-vae.safetensors"}},
        {"stabilityai/stable-diffusion-xl-base-1.0", {"sd_xl_base_1.0.safetensors"}},
        {"madebyollin/sdxl-vae-fp16-fix", {"sdxl_vae.safetensors"}},
        {"ByteDance/SDXL-Lightning", {"sdxl_lightning_4step_lora.safetensors"}},
        {"stable-diffusion-v1-5/stable-diffusion-v1-5", {"v1-5-pruned-emaonly.safetensors"}},
        {"QuantStack/FLUX.1-Kontext-dev-GGUF", {"flux1-kontext-dev-Q4_K_M.gguf"}},
        {"silveroxides/Chroma-GGUF", {"chroma-unlocked-v40/chroma-unlocked-v40-Q4_K_M.gguf"}},
        {"stabilityai/stable-diffusion-3.5-medium", {"sd3.5_medium.safetensors", "text_encoders/clip_g.safetensors"}},
    };
    return lib;
}

Json family_library(const stdfs::path& root) {
    std::error_code ec;
    stdfs::remove_all(root, ec);
    Json items = Json::array();
    for (const auto& [repo, files] : family_lib()) items.push_back(snap(root, repo, files));
    return items;
}

std::map<std::string, Json> by_label(const Json& ms) {
    std::map<std::string, Json> out;
    for (const auto& m : ms.items()) {
        std::string id = m["id"].str();
        std::size_t cut = 0;
        for (int i = 0; i < 3; ++i) {
            const auto p = id.find(':', cut);
            if (p == std::string::npos) break;
            cut = p + 1;
        }
        out[id.substr(cut)] = m;
    }
    return out;
}

std::vector<std::string> args_of(const Json& m, std::string_view body, std::string ref = "") {
    auto req = IG::parse_image_request(pj(body));
    if (!req) {
        std::fprintf(stderr, "  request refused: %s\n", req.error().message.c_str());
        return {};
    }
    auto a = IG::image_args("/x/sd-cli", m, *req, "/t/out_%02d.png", 7, "", ref);
    if (!a) {
        std::fprintf(stderr, "  args refused: %s\n", a.error().message.c_str());
        return {};
    }
    return *a;
}

void same(const std::vector<std::string>& got, const std::vector<std::string>& want, std::string_view what) {
    if (got == want) return;
    std::string g, w;
    for (const auto& x : got) g += x + " ";
    for (const auto& x : want) w += x + " ";
    ::astrala::test::report(std::string(what), "C++ [" + g + "]\n    Python [" + w + "]", std::source_location::current());
}

std::vector<std::string> cat(std::vector<std::string> a, const std::vector<std::string>& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

}   // namespace

// test_classify (parametrized; the 3-D row: 3-D generation is removed, so only the task is required)
TEST(imagegen_ported_classify_table) {
    IG::register_classifiers();
    struct Row {
        std::string repo;
        std::vector<std::string> files, tags;
        std::optional<std::string> library, pipeline;
        std::string task, type;
    };
    const std::vector<Row> rows = {
        {"unsloth/Qwen-Image-2.1-Turbo-GGUF", {"qwen-image-2.1-turbo-Q8_0.gguf", "qwen-image-2.1-turbo-Q4_K_M.gguf", "README.md"}, {"gguf", "text-to-image"}, {}, "text-to-image", "image", "image"},
        {"leejet/Qwen-Image-2.1-GGUF", {"qwen_image_2.1-Q4_K.gguf"}, {}, {}, {}, "image", "image"},
        {"Qwen/Qwen-Image-2.1-Turbo", {"model_index.json", "transformer/a.safetensors", "vae/b.safetensors"}, {}, "diffusers", "text-to-image", "image", "unsupported"},
        {"OsaurusAI/Qwen-Image-2.1-Turbo-mflux-8bit", {"model_index.json", "transformer/0.safetensors"}, {}, "mflux", {}, "image", "unsupported"},
        {"Comfy-Org/Qwen-Image-2.1", {"vae/qwen_image_2.1_vae_bf16.safetensors"}, {}, {}, {}, "image", "unsupported"},
        {"city96/FLUX.1-dev-gguf", {"flux1-dev-Q4_K_S.gguf"}, {"text-to-image", "gguf"}, {}, "text-to-image", "image", "image"},
        {"QuantStack/Qwen-Image-Edit-2509-GGUF", {"Qwen-Image-Edit-2509-Q4_K_M.gguf"}, {"image-to-image"}, {}, {}, "image", "image"},
        {"leejet/Z-Image-Turbo-GGUF", {"z_image_turbo-Q3_K.gguf"}, {"gguf"}, {}, {}, "image", "image"},
        {"leejet/FLUX.1-schnell-gguf", {"flux1-schnell-q4_k.gguf"}, {}, {}, {}, "image", "image"},
        {"leejet/FLUX.2-klein-4B-GGUF", {"flux-2-klein-4b-Q4_0.gguf"}, {}, {}, {}, "image", "image"},
        {"stabilityai/stable-diffusion-xl-base-1.0", {"model_index.json", "sd_xl_base_1.0.safetensors", "unet/diffusion_pytorch_model.safetensors"}, {}, "diffusers", "text-to-image", "image", "image"},
        {"stabilityai/stable-diffusion-xl-base-1.0", {"model_index.json", "unet/diffusion_pytorch_model.safetensors"}, {}, "diffusers", "text-to-image", "image", "unsupported"},
        {"stable-diffusion-v1-5/stable-diffusion-v1-5", {"v1-5-pruned-emaonly.safetensors"}, {}, {}, {}, "image", "image"},
        {"silveroxides/Chroma-GGUF", {"chroma-unlocked-v40/chroma-unlocked-v40-Q4_K_M.gguf"}, {}, {}, {}, "image", "image"},
        {"madebyollin/sdxl-vae-fp16-fix", {"sdxl_vae.safetensors"}, {}, {}, {}, "image", "unsupported"},
        {"comfyanonymous/flux_text_encoders", {"clip_l.safetensors", "t5xxl_fp8_e4m3fn.safetensors"}, {}, {}, {}, "image", "unsupported"},
        {"ByteDance/SDXL-Lightning", {"sdxl_lightning_4step_lora.safetensors", "sdxl_lightning_4step_unet.safetensors"}, {}, {}, {}, "image", "unsupported"},
        {"Wan-AI/Wan2.2-T2V-A14B", {"config.json", "model.safetensors"}, {}, {}, "text-to-video", "video", "unsupported"},
        {"facebook/musicgen-small", {"config.json", "model.safetensors"}, {}, {}, "text-to-audio", "music", "unsupported"},
        {"microsoft/TRELLIS-image-large", {"pipeline.json", "ckpts/a.safetensors"}, {}, {}, "image-to-3d", "3d", ""},
        {"microsoft/trocr-base-printed", {"config.json", "model.safetensors"}, {}, {}, "image-to-text", "ocr", "unsupported"},
        {"facebook/detr-resnet-50", {"config.json", "model.safetensors"}, {}, {}, "object-detection", "detection", "unsupported"},
        {"amazon/chronos-t5-small", {"config.json", "model.safetensors"}, {}, {}, "time-series-forecasting", "timeseries", "unsupported"},
    };
    for (const auto& r : rows) {
        const Json out = lm::classify(r.files, lm::RepoMeta{nullptr, r.tags, r.library, r.pipeline, r.repo});
        const std::string what = r.repo + " " + r.files[0];
        if (out["task"].string_or("") != r.task || !out["reason"].truthy())
            ::astrala::test::report("task", what + ": " + out.dump(), std::source_location::current());
        if (r.type.empty()) continue;
        // another package (video) registered a hook that classifies this repo: its own tests check it (as Python)
        if (!IG::classify_video(r.files, r.tags, r.pipeline, r.repo).is_null()) continue;
        if (out["type"].string_or("") != r.type) ::astrala::test::report("type", what + ": " + out.dump(), std::source_location::current());
        if (r.type == "unsupported" && r.task != "image") {
            const std::string reason(out["reason"].string_or(""));
            if (!reason.starts_with("Recognised:") || reason.find("Not runnable here") == std::string::npos)
                ::astrala::test::report("reason", what + ": " + reason, std::source_location::current());
        }
    }
}

// test_classify_leaves_chat_models_alone
TEST(imagegen_ported_classify_leaves_chat_models_alone) {
    IG::register_classifiers();
    const std::vector<std::pair<std::string, std::vector<std::string>>> rows = {
        {"Qwen/Qwen3-VL-8B-Instruct-GGUF", {"Qwen3VL-8B-Instruct-Q8_0.gguf", "mmproj-Qwen3VL-8B-Instruct-F16.gguf"}},
        {"prithivMLmods/Qwen-Image-2.1-PE-T2I-GGUF", {"Qwen-Image-2.1-PE-T2I.Q4_K_M.gguf"}},
        {"ggml-org/DeepSeek-OCR-GGUF", {"DeepSeek-OCR-Q8_0.gguf", "mmproj-DeepSeek-OCR-F16.gguf"}},
        {"unsloth/Qwen3-8B-GGUF", {"Qwen3-8B-Q4_K_M.gguf"}},
    };
    for (const auto& [repo, files] : rows) {
        const Json out = lm::classify(files, lm::RepoMeta{nullptr, {"gguf"}, std::nullopt, std::nullopt, repo});
        if (out["type"].string_or("") != "gguf" || out["task"].string_or("") != "chat")
            ::astrala::test::report("chat", repo + ": " + out.dump(), std::source_location::current());
    }
}

// test_request_validation (parametrized)
TEST(imagegen_ported_request_validation) {
    const std::pair<std::string, std::string> rows[] = {
        {R"({})", "prompt is required"},
        {R"({"prompt": ")" + std::string(4001, 'x') + R"("})", "longer"},
        {R"({"prompt": "a", "size": "big"})", "size"},
        {R"({"prompt": "a", "width": 100})", "between"},
        {R"({"prompt": "a", "steps": 0})", "steps"},
        {R"({"prompt": "a", "n": 9})", "n must"},
        {R"({"prompt": "a", "seed": "x"})", "integers"},
        {R"({"prompt": "a", "cfg_scale": 99})", "cfg_scale"},
    };
    for (const auto& [body, msg] : rows) {
        auto r = IG::parse_image_request(pj(body));
        CHECK(!r.has_value());
        if (!r && r.error().message.find(msg) == std::string::npos)
            ::astrala::test::report("text", msg + " not in: " + r.error().message, std::source_location::current());
    }
}

// test_every_family_resolves_its_companions
TEST(imagegen_ported_every_family_resolves_its_companions) {
    const stdfs::path root = stdfs::path(scratch()) / "ported-families";
    auto ms = by_label(IG::image_local_models(family_library(root)));
    const Json& z = ms["z_image_turbo-Q3_K.gguf"];
    CHECK_EQ(std::string(z["family"].string_or("")), "z-image");
    CHECK(z["ready"].truthy() && z["turbo"].truthy());
    CHECK_EQ(z["defaults"]["steps"].int_or(0), 8);
    CHECK_EQ(z["defaults"]["cfg"].double_or(0), 1.0);
    CHECK(z["parts"]["llm"].string_or("").ends_with("Qwen3-4B-Q4_K_M.gguf"));
    CHECK(z["parts"]["vae"].string_or("").ends_with("split_files/vae/ae.safetensors"));
    const Json& f = ms["flux1-schnell-q4_k.gguf"];
    CHECK_EQ(std::string(f["family"].string_or("")), "flux1-schnell");
    CHECK(f["ready"].truthy() && f["tested"].truthy());
    CHECK_EQ(std::string(f["edit_mode"].string_or("")), "img2img");
    CHECK(f["parts"]["t5xxl"].string_or("").ends_with("t5xxl_fp8_e4m3fn.safetensors"));   // never the "scaled" fp8 file
    const Json& k = ms["flux-2-klein-4b-Q4_0.gguf"];
    CHECK_EQ(std::string(k["family"].string_or("")), "flux2-klein");
    CHECK(k["ready"].truthy());
    CHECK_EQ(std::string(k["edit_mode"].string_or("")), "ref");
    CHECK(k["parts"]["vae"].string_or("").ends_with("flux2-vae.safetensors"));
    const Json& x = ms["sd_xl_base_1.0.safetensors"];
    CHECK_EQ(std::string(x["family"].string_or("")), "sdxl");
    CHECK(x["ready"].truthy() && !x["turbo"].truthy());
    CHECK_EQ(x["defaults"]["steps"].int_or(0), 20);
    const Json& light = ms["sd_xl_base_1.0.safetensors#lightning-4step"];
    CHECK(light["turbo"].truthy());
    CHECK(light["lora"].string_or("").ends_with("sdxl_lightning_4step_lora.safetensors"));
    CHECK_EQ(light["defaults"]["steps"].int_or(0), 4);
    const Json& sd1 = ms["v1-5-pruned-emaonly.safetensors"];
    CHECK_EQ(std::string(sd1["family"].string_or("")), "sd1");
    CHECK(sd1["ready"].truthy());
    CHECK_EQ(std::string(sd1["sizes"][0].string_or("")), "512x512");
    const Json& kon = ms["flux1-kontext-dev-Q4_K_M.gguf"];
    CHECK_EQ(std::string(kon["family"].string_or("")), "flux-kontext");
    CHECK(kon["ready"].truthy() && kon["edit_only"].truthy() && !kon["tested"].truthy());
    const Json& ch = ms["chroma-unlocked-v40/chroma-unlocked-v40-Q4_K_M.gguf"];
    CHECK_EQ(std::string(ch["family"].string_or("")), "chroma");
    CHECK(ch["ready"].truthy() && !ch["tested"].truthy());
    const Json& sd3 = ms["sd3.5_medium.safetensors"];
    CHECK_EQ(std::string(sd3["family"].string_or("")), "sd3");
    CHECK(sd3["ready"].truthy() && !sd3["tested"].truthy());   // CLIP-L and T5 shared with FLUX
    CHECK(sd3["parts"]["clip_g"].string_or("").ends_with("clip_g.safetensors"));
    CHECK(sd3["parts"]["clip_l"].string_or("").ends_with("clip_l.safetensors"));
    for (const auto& [label, m] : ms) CHECK(m["family_label"].truthy());
    // the picker data never carries server paths
    for (const auto& m : IG::strip_keys(IG::image_local_models(family_library(root / "b")), {"path", "vae", "llm", "llm_vision", "parts", "lora"}).items())
        for (const char* key : {"path", "vae", "llm", "llm_vision", "parts", "lora"}) CHECK(!m.contains(key));
}

// test_exact_sdcpp_arguments_per_family
TEST(imagegen_ported_exact_sdcpp_arguments_per_family) {
    const stdfs::path root = stdfs::path(scratch()) / "ported-argv";
    auto ms = by_label(IG::image_local_models(family_library(root)));
    auto sn = [&](std::string_view repo) { return snap_dir(root, repo); };
    const std::vector<std::string> tail = {"-s", "7", "-b", "1", "-o", "/t/out_%02d.png", "-v"};
    same(args_of(ms["z_image_turbo-Q3_K.gguf"], R"({"prompt": "a cat"})"),
         cat({"/x/sd-cli", "--diffusion-model", sn("leejet/Z-Image-Turbo-GGUF") + "z_image_turbo-Q3_K.gguf",
              "--vae", sn("Comfy-Org/z_image_turbo") + "split_files/vae/ae.safetensors",
              "--llm", sn("unsloth/Qwen3-4B-GGUF") + "Qwen3-4B-Q4_K_M.gguf",
              "-p", "a cat", "-W", "1024", "-H", "1024", "--steps", "8", "--cfg-scale", "1",
              "--sampling-method", "euler", "--scheduler", "discrete"}, tail),
         "z-image");
    same(args_of(ms["flux1-schnell-q4_k.gguf"], R"({"prompt": "a cat", "negative_prompt": "x"})"),
         cat({"/x/sd-cli", "--diffusion-model", sn("leejet/FLUX.1-schnell-gguf") + "flux1-schnell-q4_k.gguf",
              "--vae", sn("Comfy-Org/z_image_turbo") + "split_files/vae/ae.safetensors",
              "--clip_l", sn("comfyanonymous/flux_text_encoders") + "clip_l.safetensors",
              "--t5xxl", sn("comfyanonymous/flux_text_encoders") + "t5xxl_fp8_e4m3fn.safetensors",
              "-p", "a cat", "-W", "1024", "-H", "1024", "--steps", "4", "--cfg-scale", "1",
              "--sampling-method", "euler", "--scheduler", "flux"}, tail),
         "flux1-schnell");
    same(args_of(ms["flux-2-klein-4b-Q4_0.gguf"], R"({"prompt": "a cat", "size": "512x512"})", "/t/ref.png"),
         cat(cat({"/x/sd-cli", "--diffusion-model", sn("leejet/FLUX.2-klein-4B-GGUF") + "flux-2-klein-4b-Q4_0.gguf",
                  "--vae", sn("Comfy-Org/flux2-klein-4B") + "split_files/vae/flux2-vae.safetensors",
                  "--llm", sn("unsloth/Qwen3-4B-GGUF") + "Qwen3-4B-Q4_K_M.gguf",
                  "-p", "a cat", "-W", "512", "-H", "512", "--steps", "4", "--cfg-scale", "1",
                  "--sampling-method", "euler", "--scheduler", "flux2"}, tail), {"-r", "/t/ref.png"}),
         "flux2-klein");
    same(args_of(ms["sd_xl_base_1.0.safetensors"], R"({"prompt": "a cat", "negative_prompt": "blurry", "strength": 0.4})", "/t/ref.png"),
         cat(cat({"/x/sd-cli", "-m", sn("stabilityai/stable-diffusion-xl-base-1.0") + "sd_xl_base_1.0.safetensors",
                  "--vae", sn("madebyollin/sdxl-vae-fp16-fix") + "sdxl_vae.safetensors",
                  "-p", "a cat", "-W", "1024", "-H", "1024", "--steps", "20", "--cfg-scale", "7",
                  "--sampling-method", "euler_a", "--scheduler", "discrete"}, tail),
             {"-n", "blurry", "-i", "/t/ref.png", "--strength", "0.4"}),
         "sdxl");
    std::string lora_dir = sn("ByteDance/SDXL-Lightning");
    lora_dir.pop_back();
    same(args_of(ms["sd_xl_base_1.0.safetensors#lightning-4step"], R"({"prompt": "a cat", "steps": 30})"),
         cat(cat({"/x/sd-cli", "-m", sn("stabilityai/stable-diffusion-xl-base-1.0") + "sd_xl_base_1.0.safetensors",
                  "--vae", sn("madebyollin/sdxl-vae-fp16-fix") + "sdxl_vae.safetensors",
                  "-p", "a cat <lora:sdxl_lightning_4step_lora:1>", "-W", "1024", "-H", "1024", "--steps", "4", "--cfg-scale", "1",
                  "--sampling-method", "euler", "--scheduler", "sgm_uniform"}, tail),
             {"--lora-model-dir", lora_dir}),
         "sdxl lightning");
    same(args_of(ms["v1-5-pruned-emaonly.safetensors"], R"({"prompt": "a cat", "size": "512x512"})"),
         cat({"/x/sd-cli", "-m", sn("stable-diffusion-v1-5/stable-diffusion-v1-5") + "v1-5-pruned-emaonly.safetensors",
              "-p", "a cat", "-W", "512", "-H", "512", "--steps", "20", "--cfg-scale", "7",
              "--sampling-method", "euler_a", "--scheduler", "discrete"}, tail),
         "sd1");
    const auto ch = args_of(ms["chroma-unlocked-v40/chroma-unlocked-v40-Q4_K_M.gguf"], R"({"prompt": "a cat"})");
    REQUIRE(ch.size() > 8U);
    same(std::vector<std::string>(ch.begin() + 3, ch.begin() + 7),
         {"--vae", sn("Comfy-Org/z_image_turbo") + "split_files/vae/ae.safetensors",
          "--t5xxl", sn("comfyanonymous/flux_text_encoders") + "t5xxl_fp8_e4m3fn.safetensors"},
         "chroma parts");
    same(std::vector<std::string>(ch.end() - 2, ch.end()), {"--model-args", "chroma_use_dit_mask=false"}, "chroma tail");
    for (std::size_t i = 0; i + 1 < ch.size(); ++i)
        if (ch[i] == "--cfg-scale") CHECK_EQ(ch[i + 1], std::string("4"));
    const auto kon = args_of(ms["flux1-kontext-dev-Q4_K_M.gguf"], R"({"prompt": "make it red"})", "/t/ref.png");
    REQUIRE(kon.size() > 2U);
    same(std::vector<std::string>(kon.end() - 2, kon.end()), {"-r", "/t/ref.png"}, "kontext ref");
    for (std::size_t i = 0; i + 1 < kon.size(); ++i)
        if (kon[i] == "--steps") CHECK_EQ(kon[i + 1], std::string("20"));
    CHECK(std::ranges::find(kon, "--llm_vision") == kon.end());
}

// test_qwen_image_21_arguments_unchanged (library() of families_ported_test.cpp: the Qwen-Image 2.1 Turbo snapshot)
TEST(imagegen_ported_qwen_image_21_arguments_unchanged) {
    const stdfs::path root = stdfs::path(scratch()) / "ported-qwen21";
    std::error_code ec;
    stdfs::remove_all(root, ec);
    Json items = Json::array();
    items.push_back(snap(root, "unsloth/Qwen-Image-2.1-Turbo-GGUF", {"qwen-image-2.1-turbo-Q8_0.gguf"}));
    items.push_back(snap(root, "Comfy-Org/Qwen-Image-2.1", {"vae/qwen_image_2.1_vae_bf16.safetensors"}));
    items.push_back(snap(root, "Qwen/Qwen3-VL-8B-Instruct-GGUF",
                         {"Qwen3VL-8B-Instruct-Q8_0.gguf", "Qwen3VL-8B-Instruct-Q4_K_M.gguf", "mmproj-Qwen3VL-8B-Instruct-F16.gguf"}));
    const Json ms = IG::image_local_models(items);
    REQUIRE(ms.size() >= 1U);
    const Json& m = ms[0];
    auto req = IG::parse_image_request(pj(R"({"prompt": "a cat", "size": "512x512"})"));
    REQUIRE(req.has_value());
    auto a = IG::image_args("/x/sd-cli", m, *req, "/t/o_%02d.png", 3, "", "");
    REQUIRE(a.has_value());
    same(*a,
         {"/x/sd-cli", "--diffusion-model", m["path"].str(), "--vae", m["vae"].str(), "--llm", m["llm"].str(), "-p", "a cat", "-W", "512",
          "-H", "512", "--steps", "8", "--cfg-scale", "1", "--sampling-method", "euler", "-s", "3", "-b", "1", "-o", "/t/o_%02d.png", "-v",
          "--sigmas", "qwen-image-2.1-turbo"},
         "qwen-image-2.1");
}

// test_bundles_per_family
TEST(imagegen_ported_bundles_per_family) {
    std::map<std::string, Json> fams;
    for (const auto& f : IG::image_bundle_families().items()) fams[f["id"].str()] = f;
    for (const char* id : {"qwen-image-2.1", "z-image", "flux1-schnell", "flux2-klein", "sdxl", "sd1"}) CHECK(fams.contains(id));
    CHECK(fams["flux1-schnell"]["tested"].truthy());
    CHECK(fams["z-image"]["size"].double_or(0) > 5e9);
    for (const auto& f : IG::image_families())
        for (const auto& b : f.bundle) {
            CHECK_EQ(b.revision.size(), 40U);   // pinned
            CHECK(b.path.ends_with(".gguf") || b.path.ends_with(".safetensors"));   // no pickle
        }
    const stdfs::path root = stdfs::path(scratch()) / "ported-bundles";
    const Json st = IG::image_bundle_status(family_library(root), "z-image");
    CHECK(st.size() > 0U);
    for (const auto& b : st.items()) {
        CHECK_EQ(std::string(b["family"].string_or("")), "z-image");
        CHECK(b["installed"].truthy());
    }
    for (const auto& b : IG::image_bundle_status(family_library(root / "b"), "flux1-schnell").items()) CHECK(b["installed"].truthy());
    for (const auto& b : IG::image_bundle_status(Json::array(), "sdxl").items()) CHECK(!b["installed"].truthy());
}

// test_strength_and_edit_only (the parse half; the job half is in service_more_ported_test.cpp)
TEST(imagegen_ported_strength_parse) {
    CHECK(!IG::parse_image_request(pj(R"({"prompt": "a", "strength": 3})")).has_value());
    auto r = IG::parse_image_request(pj(R"({"prompt": "a", "strength": "0.3"})"));
    REQUIRE(r.has_value());
    CHECK(r->strength.has_value() && *r->strength == 0.3);
}
