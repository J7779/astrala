// Port of tests/unit/test_imagegen.py's classification / bundle / argument / request tests with the Python test's own
// inputs (builder port-u1, 2026-12-10): Qwen-Image 2.1 Turbo detection and defaults, the local library resolving the
// VAE / text encoder / vision projector (Q8_0 preferred), the bundle status, the turbo sd-cli arguments and the edit
// reference, rounding to a multiple of 32 and an init image that is not a picture. (Registered by the glob.)
#include <fstream>

#include "families.hpp"
#include "igsupport.hpp"
#include "requests.hpp"

using namespace igt;

namespace {

constexpr std::string_view kTurbo = "qwen-image-2.1-turbo-Q8_0.gguf";

Json snap(const stdfs::path& root, std::string_view repo, const std::vector<std::pair<std::string, std::string>>& files,
          std::string_view type, std::string_view task) {
    std::string dir = "models--" + std::string(repo);
    for (auto p = dir.find('/'); p != std::string::npos; p = dir.find('/')) dir.replace(p, 1, "--");
    const stdfs::path s = root / dir / "snapshots" / "abc";
    for (const auto& [rel, data] : files) {
        stdfs::create_directories((s / rel).parent_path());
        std::ofstream(s / rel, std::ios::binary) << data;
    }
    return Json::object({{"repo", Json(std::string(repo))}, {"snapshot", Json(s.string())}, {"type", Json(std::string(type))},
                         {"task", Json(std::string(task))}});
}

// library() of the Python test (type / task as hub.classify gives them).
Json library(const stdfs::path& root, bool encoder = true, bool vision = true) {
    std::error_code ec;
    stdfs::remove_all(root, ec);
    Json items = arr({snap(root, "unsloth/Qwen-Image-2.1-Turbo-GGUF", {{std::string(kTurbo), "gguf"}}, "image", "image"),
                      snap(root, "Comfy-Org/Qwen-Image-2.1", {{"vae/qwen_image_2.1_vae_bf16.safetensors", "vae"}}, "unsupported", "image")});
    std::vector<std::pair<std::string, std::string>> enc;
    if (encoder) {
        enc.emplace_back("Qwen3VL-8B-Instruct-Q8_0.gguf", "llm");
        enc.emplace_back("Qwen3VL-8B-Instruct-Q4_K_M.gguf", "llm4");
    }
    if (vision) enc.emplace_back("mmproj-Qwen3VL-8B-Instruct-F16.gguf", "mm");
    if (!enc.empty()) items.push_back(snap(root, "Qwen/Qwen3-VL-8B-Instruct-GGUF", enc, "gguf", "chat"));
    return items;
}

std::string after(const std::vector<std::string>& args, std::string_view flag) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == flag) return args[i + 1];
    return "<absent>";
}
bool has(const std::vector<std::string>& args, std::string_view flag) { return std::ranges::find(args, flag) != args.end(); }

}   // namespace

// test_turbo_detection_and_defaults
TEST(imagegen_ported_turbo_detection_and_defaults) {
    const Json out = IG::classify_image({std::string(kTurbo)}, Json(), {}, std::nullopt, std::nullopt, "unsloth/Qwen-Image-2.1-Turbo-GGUF");
    CHECK(out["turbo"].truthy() && out["edit"].truthy());
    CHECK_EQ(out["engine"].str(), std::string("sdcpp"));
    const auto* fam = IG::image_family_for("qwen-image-2.1");
    REQUIRE(fam != nullptr);
    CHECK_EQ(IG::defaults_for(*fam, true)["steps"].int_or(0), 8);
    CHECK_EQ(IG::defaults_for(*fam, true)["cfg"].double_or(0), 1.0);
    CHECK_EQ(IG::defaults_for(*fam, false)["steps"].int_or(0), 20);
}

// test_local_models_resolve_companions, test_bundle_status
TEST(imagegen_ported_local_models_and_bundle_status) {
    const stdfs::path root = stdfs::path(scratch()) / "ported-lib";
    const Json ms = IG::image_local_models(library(root / "a"));
    REQUIRE(ms.size() == 1);
    const Json& m = ms[0];
    CHECK_EQ(m["id"].str(), std::format("local::unsloth/Qwen-Image-2.1-Turbo-GGUF:{}", kTurbo));
    CHECK(m["ready"].truthy() && m["turbo"].truthy() && m["edit"].truthy());
    CHECK(m["vae"].str().ends_with("qwen_image_2.1_vae_bf16.safetensors"));
    CHECK(m["llm"].str().ends_with("Qwen3VL-8B-Instruct-Q8_0.gguf"));   // Q8_0 preferred over Q4_K_M
    CHECK(m["llm_vision"].str().ends_with("mmproj-Qwen3VL-8B-Instruct-F16.gguf"));
    const Json missing = IG::image_local_models(library(root / "b", false, false));
    REQUIRE(missing.size() == 1);
    CHECK(!missing[0]["ready"].truthy());
    CHECK_EQ(missing[0]["missing"].dump(), std::string("[\"text encoder\"]"));
    CHECK(!missing[0]["edit"].truthy());
    const Json b = IG::image_bundle_status(library(root / "c", true, false));
    std::map<std::string, bool> got;
    for (const Json& x : b.items()) got[x["path"].str()] = x["installed"].truthy();
    CHECK(got[std::string(kTurbo)]);
    CHECK(got["Qwen3VL-8B-Instruct-Q8_0.gguf"]);
    CHECK(got.contains("mmproj-Qwen3VL-8B-Instruct-F16.gguf") && !got["mmproj-Qwen3VL-8B-Instruct-F16.gguf"]);
}

// test_sdcpp_args_turbo
TEST(imagegen_ported_sdcpp_args_turbo) {
    const stdfs::path root = stdfs::path(scratch()) / "ported-args";
    const Json ms = IG::image_local_models(library(root));
    REQUIRE(ms.size() == 1);
    auto req = IG::parse_image_request(*Json::parse(R"({"prompt": "a cat", "size": "1024x768", "steps": 30, "negative_prompt": "blurry"})"));
    REQUIRE(req.has_value());
    auto args = IG::image_args("/x/sd-cli", ms[0], *req, "/t/out_%02d.png", 7, "", "");
    REQUIRE(args.has_value());
    CHECK_EQ(after(*args, "--steps"), std::string("8"));   // turbo: the shipped 8-step schedule
    CHECK_EQ(after(*args, "--sigmas"), std::string("qwen-image-2.1-turbo"));
    CHECK_EQ(after(*args, "--cfg-scale"), std::string("1"));
    CHECK(!has(*args, "-n"));                              // no negative prompt without guidance
    CHECK_EQ(after(*args, "-W"), std::string("1024"));
    CHECK_EQ(after(*args, "-H"), std::string("768"));
    auto edit = IG::image_args("/x/sd-cli", ms[0], *req, "/t/o.png", 7, "", "/t/ref.png");
    REQUIRE(edit.has_value());
    CHECK(has(*edit, "--llm_vision"));
    CHECK_EQ(after(*edit, "-r"), std::string("/t/ref.png"));
}

// test_request_rounds_to_multiple_of_32 (and a reference that is not a picture)
TEST(imagegen_ported_request_rounding) {
    auto r = IG::parse_image_request(*Json::parse(R"({"prompt": "a", "width": 1000, "height": 777})"));
    REQUIRE(r.has_value());
    CHECK_EQ(r->width, std::int64_t{992});
    CHECK_EQ(r->height, std::int64_t{768});
    CHECK(!IG::parse_image_request(*Json::parse(R"({"prompt": "a"})"), std::string("not an image")).has_value());
}
