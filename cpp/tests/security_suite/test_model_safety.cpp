// Port of tests/security/test_model_safety.py (slice X1). Model files are data, never code: safetensors / GGUF only,
// no pickle, no trust_remote_code (astrala/modelsafety.py -> astrala::feat_localmodels modelsafety, proc::Environment).
//
// Python-runtime tests that have no C++ counterpart are kept as named tests that skip with the reason: the pickle,
// numpy and transformers import guards (modelsafety.loading(), block_remote_code()) guarded Python's own unpicklers;
// the C++ product contains no unpickler and no dynamic-module loader to guard. The source-text guards look at the C++
// sources that replaced the Python files they read.
#include <filesystem>
#include <format>
#include <regex>
#include <string>
#include <vector>

#include "astrala/feat_localmodels/modelsafety.hpp"
#include "astrala/proc/process.hpp"
#include "kit/kit.hpp"

using namespace astrala::kit;
namespace M = astrala::feat_localmodels;

namespace {

stdfs::path make(const stdfs::path& folder, const std::vector<std::pair<std::string, Json>>& files) {
    for (const auto& [rel, content] : files) {
        const auto f = folder / rel;
        stdfs::create_directories(f.parent_path());
        write_file(f, content.is_string() ? content.str() : dumps(content));
    }
    return folder;
}

using Files = std::vector<std::pair<std::string, Json>>;

Files with(Files base, const Files& extra) {   // {**base, **extra}
    for (const auto& [k, v] : extra) {
        bool replaced = false;
        for (auto& [bk, bv] : base)
            if (bk == k) {
                bv = v;
                replaced = true;
            }
        if (!replaced) base.emplace_back(k, v);
    }
    return base;
}

std::string_view kind(std::string_view name) { return M::kind_name(M::kind_of(name)); }

}   // namespace

using KindCase = std::pair<std::string, std::string>;
using StrictCase = std::pair<Files, std::string>;

PARAM_TEST(test_file_kinds, KindCase,
           {{"model.safetensors-weights", {"model.safetensors", "weights"}},
            {"x/Model-Q4_K_M.GGUF-weights", {"x/Model-Q4_K_M.GGUF", "weights"}},
            {"pytorch_model.bin-pickle", {"pytorch_model.bin", "pickle"}},
            {"v1-5-pruned.ckpt-pickle", {"v1-5-pruned.ckpt", "pickle"}},
            {"voices/af.pt-pickle", {"voices/af.pt", "pickle"}},
            {"vae.pth-pickle", {"vae.pth", "pickle"}},
            {"conds.pkl-pickle", {"conds.pkl", "pickle"}},
            {"weights.npy-pickle", {"weights.npy", "pickle"}},
            {"model.h5-pickle", {"model.h5", "pickle"}},
            {"modeling_custom.py-code", {"modeling_custom.py", "code"}},
            {"setup.sh-code", {"setup.sh", "code"}},
            {"lib.so-code", {"lib.so", "code"}},
            {"config.json-other", {"config.json", "other"}},
            {"tokenizer.model-other", {"tokenizer.model", "other"}},
            {"weights.npz-other", {"weights.npz", "other"}},
            {"chat_template.jinja-other", {"chat_template.jinja", "other"}}}) {
    const auto& [name, k] = param;
    CHECK_EQ(kind(name), k);
    CHECK_EQ(M::downloadable(name), (k == "weights" || k == "other"));
}

TEST(test_clean_folder_passes) {
    const auto d = make(tmp_path() / "m", {{"model.safetensors", "x"},
                                           {"config.json", J(R"({"model_type": "qwen"})")},
                                           {"tokenizer.json", J("{}")}});
    const auto r = M::require_safe_dir(d);
    REQUIRE(r.has_value());
    CHECK(r->ok);
}

PARAM_TEST(test_strict_refuses_pickle_code_and_remote_code, StrictCase,
           {{"extra0-pickle", {{{"pytorch_model.bin", "x"}}, "pickle"}},
            {"extra1-pickle", {{{"voices/a.pt", "x"}}, "pickle"}},
            {"extra2-pickle", {{{"sd.ckpt", "x"}}, "pickle"}},
            {"extra3-code", {{{"modeling_x.py", "print(1)"}}, "code"}},
            {"extra4-custom code", {{{"config.json", J(R"({"auto_map": {"AutoModel": "modeling_x.X"}})")}}, "custom code"}},
            {"extra5-custom code", {{{"config.json", J(R"({"model_file": "arch.py"})")}}, "custom code"}},
            {"extra6-custom code", {{{"model_index.json", J(R"({"custom_pipeline": "evil"})")}}, "custom code"}}}) {
    const auto& [extra, word] = param;
    const auto d = make(tmp_path() / "m",
                        with({{"model.safetensors", "x"}, {"config.json", J(R"({"model_type": "t"})")}}, extra));
    const auto r = M::require_safe_dir(d);
    REQUIRE(!r.has_value());   // UnsafeModel
    const std::string msg = r.error().message;
    ASSERT_MSG(msg.find(word) != std::string::npos && msg.find("safetensors") != std::string::npos, msg);
}

TEST(test_mlx_mode_tolerates_inert_leftovers_but_not_pickles_or_model_file) {
    // Dropped: the lenient (strict=false) scan existed for MLX model folders; MLX is removed (NOPY.md).
    skip("dropped: MLX folder mode (NOPY.md)");
}

TEST(test_single_files) {
    CHECK(M::require_safe_file("/x/flux.gguf").has_value());
    CHECK(M::require_safe_file("/x/vae.safetensors").has_value());
    for (const char* bad : {"/x/model.ckpt", "/x/model.pt", "/x/model.bin", "/x/model"})
        ASSERT_MSG(!M::require_safe_file(bad).has_value(), bad);
}

TEST(test_pickles_raise_while_loading_and_only_there) {
    skip("Python-only: guarded Python's pickle module during a load; the C++ product has no unpickler");
}

TEST(test_numpy_pickle_is_refused_while_loading) {
    skip("Python-only: guarded numpy.load(allow_pickle=True); the C++ product has no numpy and reads no .npy");
}

TEST(test_remote_code_loader_of_transformers_is_off) {
    skip("Python-only: transformers.dynamic_module_utils; the C++ product has no dynamic-module loader");
}

TEST(test_mlx_loaders_refuse_a_folder_that_ships_code_as_its_architecture) {
    // Dropped: the Python test loads a folder with mlx_lm and reads providers/mlx.py; MLX is removed (NOPY.md).
    skip("dropped: MLX loaders are removed (NOPY.md)");
}

// A guard for future edits: these calls must not appear in the app's own code or helper programs.
TEST(test_no_astrala_code_asks_for_remote_code_or_unpickles_models) {
    const std::regex bad(R"(trust_remote_code\s*=\s*True|torch\.load\(|pickle\.loads?\(|allow_pickle\s*=\s*True|joblib\.load\(|weights_only\s*=\s*False)");
    std::vector<std::string> hits;
    const auto root = repo_root() / "cpp";
    for (const auto* dir : {"src", "helpers", "tools"}) {
        if (!path_exists(root / dir)) continue;
        for (const auto& e : stdfs::recursive_directory_iterator(root / dir)) {
            if (!e.is_regular_file()) continue;
            const auto ext = e.path().extension().string();
            if (ext != ".cpp" && ext != ".hpp" && ext != ".mm" && ext != ".h" && ext != ".c") continue;
            if (e.path().stem() == "modelsafety") continue;
            const std::string text = read_file(e.path());
            std::size_t start = 0;
            int line_no = 0;
            while (start <= text.size()) {
                const auto end = text.find('\n', start);
                const std::string line = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
                ++line_no;
                const std::string code = line.substr(0, line.find("//"));
                if (std::regex_search(code, bad))
                    hits.push_back(std::format("{}:{}: {}", stdfs::relative(e.path(), repo_root()).string(), line_no,
                                               line.substr(0, 100)));
                if (end == std::string::npos) break;
                start = end + 1;
            }
        }
    }
    std::string all;
    for (const auto& h : hits) all += h + "\n";
    ASSERT_MSG(hits.empty(), all);
}

TEST(test_downloads_never_fetch_pickles_or_code) {
    const std::string src = read_file(repo_root() / "cpp/src/feat_localmodels/hfhub.cpp");
    CHECK(src.find("downloadable(f.path)") != std::string::npos && src.find("revision") != std::string::npos);
}

TEST(test_image_engine_only_gets_safe_weight_files) {
    const std::string src = read_file(repo_root() / "cpp/src/feat_imagegen/requests.cpp");
    CHECK(src.find("require_safe_file(path") != std::string::npos);
}

TEST(test_child_environment_is_hardened) {
    astrala::proc::Environment env;
    env.set("PATH", "/usr/bin");
    env.set("TORCH_FORCE_NO_WEIGHTS_ONLY_LOAD", "1");
    env.set("HF_HUB_TRUST_REMOTE_CODE", "1");
    env.harden_for_models();
    CHECK(env.get("TORCH_FORCE_WEIGHTS_ONLY_LOAD") == std::optional<std::string>("1") &&
          !env.contains("TORCH_FORCE_NO_WEIGHTS_ONLY_LOAD"));
    CHECK(!env.contains("HF_HUB_TRUST_REMOTE_CODE") && env.get("PATH") == std::optional<std::string>("/usr/bin"));
}

KIT_MAIN
