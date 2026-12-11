// Port of the pure tests of tests/unit/test_videogen.py with the Python test's own inputs (builder port-u1b,
// 2026-12-10): the classification table, the LTX-2.5 recipe, other repos left alone, companions, bundle status, the
// request validation table, rounding and defaults, and the sd-cli video arguments. (Registered by the *_test.cpp glob.)
#include <fstream>

#include "families.hpp"
#include "igsupport.hpp"
#include "requests.hpp"

using namespace igt;
namespace lm = astrala::feat_localmodels;

namespace {

constexpr std::string_view kTi2v = "Wan2.2-TI2V-5B-Q8_0.gguf";
constexpr std::string_view kT2v13 = "split_files/diffusion_models/wan2.1_t2v_1.3B_fp16.safetensors";

Json pj(std::string_view s) {
    auto r = Json::parse(s);
    return r ? *r : Json();
}

Json classify(const std::vector<std::string>& files, std::string_view repo, std::optional<std::string> pipeline = std::nullopt) {
    IG::register_classifiers();
    return lm::classify(files, lm::RepoMeta{nullptr, {}, std::nullopt, std::move(pipeline), std::string(repo)});
}

Json snap(const stdfs::path& root, std::string_view repo, const std::vector<std::string>& files) {
    std::string dir = "models--" + std::string(repo);
    for (auto p = dir.find('/'); p != std::string::npos; p = dir.find('/')) dir.replace(p, 1, "--");
    const stdfs::path s = root / dir / "snapshots" / "abc";
    for (const auto& rel : files) {
        stdfs::create_directories((s / rel).parent_path());
        std::ofstream(s / rel, std::ios::binary) << "w";
    }
    const Json k = classify(files, repo);
    return Json::object({{"repo", Json(std::string(repo))}, {"snapshot", Json(s.string())}, {"type", k["type"]}, {"task", k["task"]}});
}

Json library(const stdfs::path& root, bool encoder = true, bool vae22 = true) {
    std::error_code ec;
    stdfs::remove_all(root, ec);
    Json items = arr({snap(root, "QuantStack/Wan2.2-TI2V-5B-GGUF", {std::string(kTi2v)}),
                      snap(root, "Comfy-Org/Wan-2.1", {std::string(kT2v13), "split_files/vae/wan_2.1_vae.safetensors"})});
    if (vae22) items.push_back(snap(root, "Comfy-Org/Wan-2.2", {"split_files/vae/wan2.2_vae.safetensors"}));
    if (encoder) items.push_back(snap(root, "city96/umt5-xxl-encoder-gguf", {"umt5-xxl-encoder-Q8_0.gguf"}));
    return items;
}

std::string after(const std::vector<std::string>& a, std::string_view flag) {
    for (std::size_t i = 0; i + 1 < a.size(); ++i)
        if (a[i] == flag) return a[i + 1];
    return "<absent>";
}
bool has(const std::vector<std::string>& a, std::string_view flag) { return std::ranges::find(a, flag) != a.end(); }

Json family_model(std::size_t i, std::optional<std::int64_t> frame_step = std::nullopt) {
    Json m = Json::object({{"defaults", IG::video_families().at(i).defaults}});
    if (frame_step) m.set("frame_step", Json(static_cast<long long>(*frame_step)));
    return m;
}

}   // namespace

// test_classify (parametrized)
TEST(videogen_ported_classify_table) {
    struct Row {
        std::string repo;
        std::vector<std::string> files;
        std::optional<std::string> pipeline;
        std::string type;
        bool runnable;
    };
    const std::vector<Row> rows = {
        {"QuantStack/Wan2.2-TI2V-5B-GGUF", {std::string(kTi2v), "Wan2.2-TI2V-5B-Q4_K_M.gguf"}, "text-to-video", "video", true},
        {"Comfy-Org/Wan-2.1", {std::string(kT2v13), "split_files/vae/wan_2.1_vae.safetensors", "split_files/diffusion_models/wan2.1_t2v_14B_fp16.safetensors"}, {}, "video", true},
        {"Comfy-Org/Wan-2.2", {"split_files/vae/wan2.2_vae.safetensors"}, {}, "unsupported", false},
        {"city96/umt5-xxl-encoder-gguf", {"umt5-xxl-encoder-Q8_0.gguf"}, {}, "unsupported", false},
        {"city96/Wan2.1-I2V-14B-480P-gguf", {"wan2.1-i2v-14b-480p-Q4_K_M.gguf"}, "image-to-video", "video", true},   // deliberate: C++ has a tested Wan 2.1 I2V 14B recipe (Python: unsupported)
        {"unsloth/LTX-2.3-GGUF", {"ltx-2.3-22b-dev-Q4_K_M.gguf"}, {}, "unsupported", false},
        {"Lightricks/LTX-Video", {"model_index.json", "transformer/x.safetensors"}, "text-to-video", "unsupported", false},
        {"Wan-AI/Wan2.2-T2V-A14B", {"config.json", "model.safetensors"}, "text-to-video", "unsupported", false},
        {"tencent/HunyuanVideo", {"hunyuan-video-t2v-720p/transformers/mp_rank_00_model_states.pt"}, {}, "unsupported", false},
    };
    for (const auto& r : rows) {
        const Json k = classify(r.files, r.repo, r.pipeline);
        if (k["task"].string_or("") != "video" || k["type"].string_or("") != r.type || k["runnable"].truthy() != r.runnable)
            ::astrala::test::report("classify", r.repo + ": " + k.dump(), std::source_location::current());
        if (!r.runnable && r.repo.find("umt5") == std::string::npos && r.repo != "Comfy-Org/Wan-2.2") {
            const std::string reason(k["reason"].string_or(""));
            if (reason.find("not tested") == std::string::npos && reason.find("Recognised") == std::string::npos)
                ::astrala::test::report("reason", r.repo + ": " + reason, std::source_location::current());
        }
    }
}

// test_ltx25_recipe
TEST(videogen_ported_ltx25_recipe) {
    const Json k = classify({"ltx-2.5-22b-dev-Q4_K_M.gguf", "vae/ltx-2.5-video-vae-conv-bf16.safetensors",
                             "text_encoders/gemma4-12b-with-proj-ltx-2.5-bf16.safetensors"},
                            "unsloth/LTX-2.5-GGUF");
    CHECK_EQ(std::string(k["type"].string_or("")), "video");
    CHECK_EQ(std::string(k["family"].string_or("")), "ltx-2.5");
    CHECK(k["runnable"].truthy());
    const stdfs::path root = stdfs::path(scratch()) / "ported-ltx";
    std::error_code ec;
    stdfs::remove_all(root, ec);
    Json lib = arr({snap(root, "unsloth/LTX-2.5-GGUF",
                         {"ltx-2.5-22b-dev-Q4_K_M.gguf", "distilled/ltx-2.5-22b-distilled-Q4_K_M.gguf", "vae/ltx-2.5-video-vae-conv-bf16.safetensors",
                          "vae/ltx-2.5-video-vae-bf16.safetensors", "vae/ltx-2.5-audio-vae-bf16.safetensors",
                          "text_encoders/gemma4-12b-with-proj-ltx-2.5-bf16.safetensors"})});
    const std::string no_conv = (root / "no-converted").string();
    const Json ms = IG::video_local_models(lib, no_conv);
    REQUIRE((ms.size()) == (1U));   // the distilled variant has no recipe
    const Json& m = ms[0];
    CHECK_EQ(std::string(m["file"].string_or("")), "ltx-2.5-22b-dev-Q4_K_M.gguf");
    CHECK(m["ready"].truthy() && m["audio"].truthy());
    CHECK(m["vae"].string_or("").ends_with("video-vae-conv-bf16.safetensors"));
    auto r = IG::parse_video_request(pj(R"({"prompt": "waves"})"));
    REQUIRE(r.has_value());
    auto a = IG::video_args("/bin/sd-cli", m, *r, IG::resolve_video(*r, m), (root / "o.webm").string(), 1, "");
    REQUIRE(a.has_value());
    CHECK(after(*a, "--llm").ends_with("ltx-2.5-bf16.safetensors"));
    CHECK(!has(*a, "--t5xxl"));
    CHECK(after(*a, "--audio-vae").ends_with("audio-vae-bf16.safetensors"));
    CHECK(!has(*a, "--flow-shift"));
    CHECK_EQ(after(*a, "--cfg-scale"), "3");
    CHECK_EQ(after(*a, "--video-frames"), "49");
    CHECK(has(*a, "--offload-to-cpu"));
    const stdfs::path conv = root / "conv";
    stdfs::create_directories(conv);
    std::ofstream(conv / "gemma4-12b-with-proj-ltx-2.5-Q8_0.gguf", std::ios::binary) << "q8";
    const Json withconv = IG::video_local_models(lib, conv.string());   // a locally converted encoder wins over the bf16
    REQUIRE((withconv.size()) == (1U));
    CHECK_EQ(std::string(withconv[0]["t5"].string_or("")), (conv / "gemma4-12b-with-proj-ltx-2.5-Q8_0.gguf").string());
    Json nosnap = lib;
    Json item = nosnap[0];
    item.erase("snapshot");
    CHECK_EQ(IG::video_local_models(arr({item}), no_conv).size(), 0U);
}

// test_classify_leaves_others_alone
TEST(videogen_ported_classify_leaves_others_alone) {
    CHECK(IG::classify_video({"qwen-image-2.1-turbo-Q8_0.gguf"}, {}, std::nullopt, "unsloth/Qwen-Image-2.1-Turbo-GGUF").is_null());
    CHECK(IG::classify_video({"model.gguf"}, {}, std::nullopt, "ggml-org/LFM3-Omni-2B-GGUF").is_null());
    CHECK_EQ(std::string(classify({"qwen-image-2.1-turbo-Q8_0.gguf"}, "unsloth/Qwen-Image-2.1-Turbo-GGUF")["task"].string_or("")), "image");
}

// test_local_models_resolve_companions
TEST(videogen_ported_local_models_resolve_companions) {
    const stdfs::path root = stdfs::path(scratch()) / "ported-vlib";
    const std::string no_conv = (root / "no-converted").string();
    const Json ms = IG::video_local_models(library(root), no_conv);
    REQUIRE((ms.size()) == (2U));
    CHECK_EQ(std::string(ms[0]["family"].string_or("")), "wan-2.2-ti2v-5b");
    CHECK_EQ(std::string(ms[1]["family"].string_or("")), "wan-2.1-t2v-1.3b");
    CHECK(ms[0]["ready"].truthy() && ms[0]["i2v"].truthy());
    CHECK(ms[0]["vae"].string_or("").ends_with("wan2.2_vae.safetensors"));
    CHECK(ms[0]["t5"].string_or("").ends_with("Q8_0.gguf"));
    CHECK(ms[1]["ready"].truthy() && !ms[1]["i2v"].truthy());
    CHECK(ms[1]["vae"].string_or("").ends_with("wan_2.1_vae.safetensors"));
    const Json bare = IG::video_local_models(library(root / "x", false, false), no_conv);
    REQUIRE(bare.size() >= 1U);
    CHECK(!bare[0]["ready"].truthy());
    std::set<std::string> missing;
    for (const auto& x : bare[0]["missing"].items()) missing.insert(x.str());
    CHECK(missing == (std::set<std::string>{"VAE", "text encoder"}));
}

// test_bundle_status
TEST(videogen_ported_bundle_status) {
    const stdfs::path root = stdfs::path(scratch()) / "ported-vbundle";
    const Json st = IG::video_bundle_status(library(root));
    std::vector<Json> ltx;
    for (const auto& b : st.items()) {
        if ((b["family"].str() == "wan-2.2-ti2v-5b" || b["family"].str() == "wan-2.1-t2v-1.3b") && !b["installed"].truthy())
            ::astrala::test::report("wan", "not installed: " + b.dump(), std::source_location::current());
        if (b["family"].string_or("") == "ltx-2.5") ltx.push_back(b);
        CHECK_EQ(b["revision"].string_or("").size(), 40U);
    }
    REQUIRE((ltx.size()) == (4U));
    for (const auto& b : ltx) CHECK(!b["installed"].truthy());
    CHECK(ltx[0]["path"].string_or("").find("Q4_K_M") != std::string::npos);
    for (const auto& b : IG::video_bundle_status(Json::array()).items()) CHECK(!b["installed"].truthy());
}

// test_request_validation (parametrized)
TEST(videogen_ported_request_validation) {
    const std::pair<std::string, std::string> rows[] = {
        {R"({})", "prompt is required"},
        {R"({"prompt": ")" + std::string(2001, 'x') + R"("})", "longer than"},
        {R"({"prompt": "a", "width": 832})", "both width and height"},
        {R"({"prompt": "a", "size": "4000x4000"})", "between"},
        {R"({"prompt": "a", "size": "1280x1280"})", "largest clip"},
        {R"({"prompt": "a", "frames": 500})", "frames must be"},
        {R"({"prompt": "a", "steps": 0})", "steps must be"},
        {R"({"prompt": "a", "fps": 120})", "fps must be"},
        {R"({"prompt": "a", "cfg_scale": 99})", "cfg_scale"},
        {R"({"prompt": "a", "seed": "x"})", "integers"},
    };
    for (const auto& [body, msg] : rows) {
        auto r = IG::parse_video_request(pj(body));
        CHECK(!r.has_value());
        if (!r && r.error().message.find(msg) == std::string::npos)
            ::astrala::test::report("text", msg + " not in: " + r.error().message, std::source_location::current());
    }
}

// test_request_rounding_and_defaults
TEST(videogen_ported_request_rounding_and_defaults) {
    auto r = IG::parse_video_request(pj(R"({"prompt": "a", "size": "850x490", "frames": 50})"));
    REQUIRE(r.has_value());
    CHECK(r->width == 832 && r->height == 480 && r->frames == 50);
    CHECK_EQ(IG::resolve_video(*r, family_model(0, 4))["frames"].int_or(0), 49);   // Wan: 4n+1
    CHECK_EQ(IG::resolve_video(*r, family_model(2, 8))["frames"].int_or(0), 49);   // LTX: 8n+1
    auto r60 = IG::parse_video_request(pj(R"({"prompt": "a", "frames": 60})"));
    REQUIRE(r60.has_value());
    CHECK_EQ(IG::resolve_video(*r60, family_model(2, 8))["frames"].int_or(0), 57);
    auto plain = IG::parse_video_request(pj(R"({"prompt": "a"})"));
    REQUIRE(plain.has_value());
    const Json s = IG::resolve_video(*plain, family_model(0));
    const Json& d = IG::video_families().at(0).defaults;
    Json want = Json::object();
    for (const char* k : {"width", "height", "frames", "fps", "steps", "cfg", "flow_shift"}) want.set(k, d[k]);
    CHECK_EQ(astrala::python_json_dumps(s), astrala::python_json_dumps(want));
    auto svg = IG::parse_video_request(pj(R"({"prompt": "a"})"), std::string("<svg/>"));
    REQUIRE(!svg.has_value());
    CHECK(svg.error().message.find("PNG, JPEG or WebP") != std::string::npos);
}

// test_sdcpp_args (the weights are real safetensors / GGUF files: the C++ argv builder safety-checks every path)
TEST(videogen_ported_sdcpp_args) {
    const stdfs::path root = stdfs::path(scratch()) / "ported-vargs";
    std::error_code ec;
    stdfs::remove_all(root, ec);
    stdfs::create_directories(root);
    const std::string gguf = std::string("GGUF\x03\0\0\0", 8) + std::string(16, '\0');
    const std::string st = std::string("\x02\0\0\0\0\0\0\0{}", 10);
    std::ofstream(root / "wan.gguf", std::ios::binary) << gguf;
    std::ofstream(root / "t5.gguf", std::ios::binary) << gguf;
    std::ofstream(root / "vae.safetensors", std::ios::binary) << st;
    const Json m = Json::object({{"path", (root / "wan.gguf").string()}, {"vae", (root / "vae.safetensors").string()},
                                 {"t5", (root / "t5.gguf").string()}});
    auto r = IG::parse_video_request(pj(R"({"prompt": "a cat", "size": "832x480", "frames": 33, "steps": 10})"));
    REQUIRE(r.has_value());
    const Json s = IG::resolve_video(*r, family_model(0));
    auto a = IG::video_args("/bin/sd-cli", m, *r, s, (root / "o.webm").string(), 7, (root / "f.png").string());
    if (!a) std::fprintf(stderr, "  video_args: %s\n", a.error().message.c_str());
    REQUIRE(a.has_value());
    REQUIRE(a->size() > 3U);
    CHECK_EQ((*a)[1], "-M");
    CHECK_EQ((*a)[2], "vid_gen");
    CHECK_EQ(after(*a, "--t5xxl"), (root / "t5.gguf").string());
    CHECK_EQ(after(*a, "--video-frames"), "33");
    CHECK_EQ(after(*a, "--steps"), "10");
    CHECK(after(*a, "-i").ends_with("f.png"));
    CHECK(after(*a, "-o").ends_with(".webm"));
    CHECK_EQ(after(*a, "-n"), std::string(IG::negative_wan()));
}
