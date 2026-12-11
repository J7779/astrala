// Tests of astrala/platform/paths.hpp. Every file the tests make lives under ASTRALA_PLATFORM_SCRATCH; the real
// data folder and ~/.cache/huggingface are never touched (HOME, ASTRALA_DATA and HF_* are pointed at scratch).
#include "astrala/platform/paths.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <map>

#include "test.hpp"

namespace stdfs = std::filesystem;
using namespace astrala::platform;

namespace {

class EnvVar {
public:
    EnvVar(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) old_ = std::string(old);   // NOLINT(concurrency-mt-unsafe)
        if (value != nullptr) ::setenv(name, value, 1);
        else ::unsetenv(name);
    }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    ~EnvVar() {
        if (old_) ::setenv(name_, old_->c_str(), 1);
        else ::unsetenv(name_);
    }

private:
    const char* name_;
    std::optional<std::string> old_;
};

stdfs::path scratch(std::string_view name) {
    const stdfs::path p = stdfs::path(ASTRALA_PLATFORM_SCRATCH) / std::string(name);
    std::error_code ec;
    stdfs::remove_all(p, ec);
    stdfs::create_directories(p, ec);
    ::chmod(p.c_str(), 0755);
    return p;
}

void write(const stdfs::path& p, std::string_view text, mode_t mode = 0644) {
    std::error_code ec;
    stdfs::create_directories(p.parent_path(), ec);
    std::ofstream(p, std::ios::binary) << text;
    ::chmod(p.c_str(), mode);
}

void program(const stdfs::path& p) { write(p, "#!/bin/sh\nexit 0\n", 0755); }

// One repository of a fake hub cache: blobs/<etag> and snapshots/<commit>/<name> -> ../../blobs/<etag>.
void repo(const stdfs::path& hub, std::string_view folder, const std::map<std::string, std::string>& files) {
    const stdfs::path r = hub / std::string(folder);
    std::error_code ec;
    stdfs::create_directories(r / "blobs", ec);
    stdfs::create_directories(r / "refs", ec);
    write(r / "refs" / "main", "abc123");
    int n = 0;
    for (const auto& [name, content] : files) {
        const std::string etag = "etag" + std::to_string(n++);
        write(r / "blobs" / etag, content);
        const stdfs::path link = r / "snapshots" / "abc123" / name;
        stdfs::create_directories(link.parent_path(), ec);
        const stdfs::path rel(name);
        stdfs::path back = "..";
        for ([[maybe_unused]] const auto& part : rel) back /= "..";
        stdfs::create_symlink(back / "blobs" / etag, link, ec);
    }
}

}   // namespace

TEST(data_dir_follows_astrala_data) {
    const auto base = scratch("datadir");
    {
        EnvVar d("ASTRALA_DATA", (base / "x" / ".." / "data").c_str());
        CHECK_EQ(data_dir(), base / "data");
        CHECK_EQ(models_dir(), base / "data" / "models");
        CHECK_EQ(hf_hub_dir(), base / "data" / "models" / "hub");
        CHECK_EQ(child_hf_home(), (base / "data" / "models").string());
        CHECK_EQ(child_hf_hub_cache(), (base / "data" / "models" / "hub").string());
        CHECK_EQ(child_llama_cache(), (base / "data" / "models" / "llama.cpp").string());
    }
    {
        EnvVar h("HOME", base.c_str());
        EnvVar d("ASTRALA_DATA", "~/elsewhere");
        CHECK_EQ(data_dir(), base / "elsewhere");
    }
    {
        EnvVar d("ASTRALA_DATA", "relative/data");
        CHECK(data_dir().is_absolute());
        CHECK_EQ(data_dir(), (stdfs::current_path() / "relative" / "data").lexically_normal());
    }
    {
        EnvVar h("HOME", base.c_str());
        EnvVar d("ASTRALA_DATA", nullptr);
        EnvVar o("ORRERY_DATA", (base / "old").c_str());   // the legacy name, used only when ASTRALA_DATA is unset
        CHECK_EQ(data_dir(), base / "old");
        EnvVar n("ASTRALA_DATA", (base / "new").c_str());
        CHECK_EQ(data_dir(), base / "new");
    }
    {
        EnvVar h("HOME", base.c_str());
        EnvVar d("ASTRALA_DATA", nullptr);
        EnvVar o("ORRERY_DATA", nullptr);
#if ASTRALA_MACOS
        CHECK_EQ(data_dir(), base / "Library" / "Application Support" / "Astrala");
        EnvVar e("ASTRALA_DATA", "");
        CHECK_EQ(data_dir(), base / "Library" / "Application Support" / "Astrala");
#else
        EnvVar x("XDG_DATA_HOME", nullptr);
        CHECK_EQ(data_dir(), base / ".local" / "share" / "Astrala");
        EnvVar e("ASTRALA_DATA", "");
        CHECK_EQ(data_dir(), base / ".local" / "share" / "Astrala");
        EnvVar x2("XDG_DATA_HOME", (base / "xdg" / ".." / "xdgdata").c_str());
        CHECK_EQ(data_dir(), base / "xdgdata" / "Astrala");
        EnvVar x3("XDG_DATA_HOME", "relative/xdg");   // not absolute: ignored, as the XDG specification asks
        CHECK_EQ(data_dir(), base / ".local" / "share" / "Astrala");
#endif
    }
    CHECK(!stdfs::exists(base / "Library"));   // nothing is created
    CHECK(!stdfs::exists(base / ".local"));
}

TEST(legacy_hub_precedence) {
    const auto base = scratch("legacy");
    EnvVar h("HOME", base.c_str());
    EnvVar xc("XDG_CACHE_HOME", nullptr);
    {
        EnvVar a("HF_HUB_CACHE", nullptr), b("HF_HOME", nullptr);
        CHECK_EQ(legacy_hf_hub_dir(), base / ".cache" / "huggingface" / "hub");
    }
#if !ASTRALA_MACOS
    {
        EnvVar a("HF_HUB_CACHE", nullptr), b("HF_HOME", nullptr), x("XDG_CACHE_HOME", (base / "xc").c_str());
        CHECK_EQ(legacy_hf_hub_dir(), base / "xc" / "huggingface" / "hub");
    }
#endif
    {
        EnvVar a("HF_HUB_CACHE", nullptr), b("HF_HOME", (base / "hfh").c_str());
        CHECK_EQ(legacy_hf_hub_dir(), base / "hfh" / "hub");
    }
    {
        EnvVar a("HF_HUB_CACHE", (base / "c").c_str()), b("HF_HOME", (base / "hfh").c_str());
        CHECK_EQ(legacy_hf_hub_dir(), base / "c");
    }
}

TEST(program_names_and_tools) {
    for (std::string_view ok : {"llama-server", "llama-bench", "whisper-server", "whisper-cli", "sd-cli", "sd-server",
                                "ace-server", "ace-lm", "ace-synth", "sd", "a_b.c+1", "astrala-engine"})
        CHECK(valid_program_name(ok));
    for (std::string_view bad : std::initializer_list<std::string_view>{"", ".hidden", "-x", "../llama-server", "a/b", "a b", "llama;rm", "..", std::string_view("x\0y", 3),
                                 "\xc3\xa9"})
        CHECK(!valid_program_name(bad));
    CHECK(!valid_program_name(std::string(65, 'a')));
    // llama-fit-params: the memory fit (feat_localmodels::fit_memory) runs it; without it every load went unestimated.
    for (std::string_view t : {"llama-server", "llama-bench", "llama-fit-params", "whisper-cli", "whisper-server", "sd-cli", "sd-server", "ace-lm",
                               "ace-synth", "ace-server", "ace-understand"})
        CHECK(engine_tool_known(t));
    for (std::string_view t : {"", "llama-cli", "ffmpeg", "../llama-server", "sd", "astrala-engine", "LLAMA-SERVER"}) {
        CHECK(!engine_tool_known(t));
        CHECK(!engine_command(t).has_value());
    }
}

TEST(engine_file_checks) {
    const auto root = scratch("checks");
    program(root / "good");
    CHECK_EQ(engine_file_problem(root, root / "good"), "");
    // symlink to a good program
    stdfs::create_symlink(root / "good", root / "link");
    CHECK(engine_file_problem(root, root / "link").starts_with("a symlink"));
    // group / world writable files
    program(root / "gw");
    ::chmod((root / "gw").c_str(), 0775);
    CHECK(engine_file_problem(root, root / "gw").starts_with("writable"));
    program(root / "ww");
    ::chmod((root / "ww").c_str(), 0757);
    CHECK(engine_file_problem(root, root / "ww").starts_with("writable"));
    // not executable, missing, a folder
    write(root / "plain", "x", 0644);
    CHECK(engine_file_problem(root, root / "plain").starts_with("not executable"));
    CHECK(engine_file_problem(root, root / "nothing").starts_with("missing"));
    stdfs::create_directories(root / "adir");
    ::chmod((root / "adir").c_str(), 0755);
    CHECK(engine_file_problem(root, root / "adir").starts_with("not a regular file"));
    // writable folder on the way
    program(root / "open" / "prog");
    ::chmod((root / "open").c_str(), 0777);
    CHECK(engine_file_problem(root, root / "open" / "prog").starts_with("writable"));
    ::chmod((root / "open").c_str(), 0755);
    CHECK_EQ(engine_file_problem(root, root / "open" / "prog"), "");
    // symlinked folder below the root
    stdfs::create_directory_symlink(root / "open", root / "via");
    CHECK(engine_file_problem(root, root / "via" / "prog").starts_with("a symlink"));
    // outside the root
    CHECK(engine_file_problem(root / "open", root / "open" / ".." / "good").starts_with("not below"));
    CHECK(engine_file_problem(root / "open", root / "good").starts_with("not below"));
    CHECK(engine_file_problem(root, root).starts_with("not below"));
    // a writable root
    const auto wroot = scratch("checks-wroot");
    program(wroot / "p");
    ::chmod(wroot.c_str(), 0777);
    CHECK(engine_file_problem(wroot, wroot / "p").starts_with("writable"));
    ::chmod(wroot.c_str(), 0755);
    // the root itself may be a symlink (it is resolved): only what lies below it must be real
    const auto lroot = scratch("checks-lroot") / "rootlink";
    stdfs::create_directory_symlink(root, lroot);
    CHECK_EQ(engine_file_problem(lroot, lroot / "good"), "");
    // first_acceptable skips bad candidates
    const std::vector<EngineCandidate> c{{root, root / "link"}, {root, root / "gw"}, {root, root / "good"}};
    CHECK(first_acceptable(c) == std::optional<stdfs::path>(root / "good"));
    const std::vector<EngineCandidate> none{{root, root / "link"}};
    CHECK(!first_acceptable(none));
}

TEST(engine_command_search_order_and_no_path) {
    const auto base = scratch("order");
    EnvVar data("ASTRALA_DATA", (base / "data").c_str());
    const auto envdir = base / "envdir";
    const auto datadir = base / "data" / "engines";
    const auto pathdir = base / "onpath";
    program(pathdir / "astrala-engine");
    program(pathdir / "llama-server");
    program(datadir / "astrala-engine");   // the data folder is never looked at
    stdfs::permissions(base / "data", stdfs::perms(0755));
    stdfs::permissions(datadir, stdfs::perms(0755));
    EnvVar path("PATH", (pathdir.string() + ":/usr/bin:/bin").c_str());
    {
        EnvVar e("ASTRALA_ENGINES_DIR", nullptr);
        const auto c = engine_candidates();
        // dev layout: the build folder of this test executable, then engines/build/bin; nothing else
        const std::string exe = current_executable().value_or(stdfs::path()).string();
        // A build folder outside the repository (the Linux Docker build keeps it in a volume) has no dev layout:
        // then there is no candidate at all, never PATH or the data folder.
        bool in_repo = false;
        for (stdfs::path d = stdfs::path(exe).parent_path(); !d.empty() && d != d.root_path(); d = d.parent_path()) {
            std::error_code ec;
            if (stdfs::is_regular_file(d / "cpp" / "CMakeLists.txt", ec)) in_repo = true;
        }
        if (!in_repo) {
            std::fputs("  [note] test executable is not inside the repository: no dev-layout candidates expected\n", stderr);
            CHECK(c.empty());
            CHECK(!engine_program().has_value());
        } else {
        REQUIRE(c.size() == 2u);
        CHECK(c[0].root.filename() == "bin" && exe.starts_with(c[0].root.parent_path().string() + "/"));
        CHECK(c[1].file.string().ends_with("/engines/build/bin/astrala-engine"));
        for (const auto& x : c) CHECK(!x.file.string().starts_with(base.string()));
        // neither PATH nor the data folder
        const auto p = engine_program();
        CHECK(!p || (p->parent_path() != pathdir && p->parent_path() != datadir));
        }
    }
    program(envdir / "astrala-engine");
    {
        EnvVar e("ASTRALA_ENGINES_DIR", envdir.c_str());
        const auto c = engine_candidates();
        REQUIRE(c.size() == 1u);   // set: the only place, no fallback to the build folder or engines/build/bin
        CHECK_EQ(c[0].file, envdir / "astrala-engine");
        CHECK(engine_program() == std::optional<stdfs::path>(envdir / "astrala-engine"));
        const auto cmd = engine_command("sd-cli");
        REQUIRE(cmd.has_value());
        CHECK_EQ(cmd->size(), std::size_t{2});
        CHECK_EQ((*cmd)[0], (envdir / "astrala-engine").string());
        CHECK_EQ((*cmd)[1], std::string("sd-cli"));
        CHECK(!engine_command("not-a-tool"));
        // the memory fit's dry run (LlamaCppProvider::fit_memory -> run_fit_estimate) is found the same way
        const auto fit = engine_command("llama-fit-params");
        REQUIRE(fit.has_value());
        CHECK_EQ((*fit)[1], std::string("llama-fit-params"));
        // a bad copy means no engine at all (no fallback to a real engine)
        ::chmod((envdir / "astrala-engine").c_str(), 0777);
        auto r = engine_program();
        CHECK(!r.has_value());
        CHECK(!engine_command("llama-server").has_value());
        ::chmod((envdir / "astrala-engine").c_str(), 0755);
        // a symlink is refused
        ::unlink((envdir / "astrala-engine").c_str());
        stdfs::create_symlink(pathdir / "astrala-engine", envdir / "astrala-engine");
        r = engine_program();
        CHECK(!r.has_value());
        ::unlink((envdir / "astrala-engine").c_str());
        // a writable search folder disqualifies everything below it
        program(envdir / "astrala-engine");
        ::chmod(envdir.c_str(), 0777);
        CHECK(!engine_program().has_value());
        ::chmod(envdir.c_str(), 0755);
        CHECK(engine_program() == std::optional<stdfs::path>(envdir / "astrala-engine"));
    }
}

#if ASTRALA_MACOS
TEST(app_bundle_runs_only_its_own_engine) {
    const auto base = scratch("bundle");
    const auto macos = base / "Astrala.app" / "Contents" / "MacOS";
    program(macos / "astrala-server");
    program(macos / "astrala-engine");
    const auto envdir = base / "envdir";
    program(envdir / "astrala-engine");
    EnvVar e("ASTRALA_ENGINES_DIR", envdir.c_str());
    EnvVar data("ASTRALA_DATA", (base / "data").c_str());
    const auto c = engine_candidates_for(macos / "astrala-server");
    REQUIRE(c.size() == 1u);   // ASTRALA_ENGINES_DIR, the data folder and repository paths are ignored
    CHECK_EQ(c[0].root, macos);
    CHECK_EQ(c[0].file, macos / "astrala-engine");
    CHECK(first_acceptable(c) == std::optional<stdfs::path>(macos / "astrala-engine"));
    // without the bundled engine there is no engine at all (no fallback to ASTRALA_ENGINES_DIR)
    ::unlink((macos / "astrala-engine").c_str());
    CHECK(!first_acceptable(engine_candidates_for(macos / "astrala-server")));
    // a folder that only looks similar is not a bundle: the dev rules apply (ASTRALA_ENGINES_DIR set: only it)
    const auto c2 = engine_candidates_for(base / "NotAnApp" / "Contents" / "MacOS" / "astrala-server");
    REQUIRE(c2.size() == 1u);
    CHECK_EQ(c2[0].file, envdir / "astrala-engine");
    // unknown executable: only ASTRALA_ENGINES_DIR
    const auto c3 = engine_candidates_for(std::nullopt);
    REQUIRE(c3.size() == 1u);
    CHECK_EQ(c3[0].file, envdir / "astrala-engine");
}
#else
// The app-bundle rule is macOS-only (X.app/Contents/MacOS); off macOS a bundle-shaped folder gets the dev rules.
TEST(app_bundle_shape_is_not_special_off_macos) {
    const auto base = scratch("bundle");
    const auto macos = base / "Astrala.app" / "Contents" / "MacOS";
    program(macos / "astrala-server");
    program(macos / "astrala-engine");
    const auto envdir = base / "envdir";
    program(envdir / "astrala-engine");
    EnvVar e("ASTRALA_ENGINES_DIR", envdir.c_str());
    const auto c = engine_candidates_for(macos / "astrala-server");
    REQUIRE(c.size() == 1u);
    CHECK_EQ(c[0].file, envdir / "astrala-engine");
}

// The unpacked Linux package: bin/.astrala-package makes bin/astrala-engine the only engine.
TEST(package_runs_only_its_own_engine) {
    const auto base = scratch("package");
    const auto bin = base / "Astrala-4.0.0-linux-x" / "bin";
    program(bin / "astrala-server");
    program(bin / "astrala-engine");
    write(bin / ".astrala-package", "");
    const auto envdir = base / "envdir";
    program(envdir / "astrala-engine");
    EnvVar e("ASTRALA_ENGINES_DIR", envdir.c_str());
    EnvVar data("ASTRALA_DATA", (base / "data").c_str());
    const auto c = engine_candidates_for(bin / "astrala-server");
    REQUIRE(c.size() == 1u);   // ASTRALA_ENGINES_DIR, the data folder and repository paths are ignored
    CHECK_EQ(c[0].root, bin);
    CHECK_EQ(c[0].file, bin / "astrala-engine");
    CHECK(first_acceptable(c) == std::optional<stdfs::path>(bin / "astrala-engine"));
    // the same file checks apply: a group-writable engine is refused, and there is no fallback
    ::chmod((bin / "astrala-engine").c_str(), 0775);
    CHECK(!first_acceptable(engine_candidates_for(bin / "astrala-server")));
    ::chmod((bin / "astrala-engine").c_str(), 0755);
    ::unlink((bin / "astrala-engine").c_str());
    CHECK(!first_acceptable(engine_candidates_for(bin / "astrala-server")));
    // a symlinked engine is refused
    std::error_code ec;
    stdfs::create_symlink(envdir / "astrala-engine", bin / "astrala-engine", ec);
    CHECK(!ec);
    CHECK(!first_acceptable(engine_candidates_for(bin / "astrala-server")));
    // the marker must be a regular file: a symlink or a folder of that name is no package (dev rules apply)
    const auto bin2 = base / "linked" / "bin";
    program(bin2 / "astrala-engine");
    stdfs::create_symlink(bin / ".astrala-package", bin2 / ".astrala-package", ec);
    CHECK(!ec);
    const auto c2 = engine_candidates_for(bin2 / "astrala-server");
    REQUIRE(c2.size() == 1u);
    CHECK_EQ(c2[0].file, envdir / "astrala-engine");
    const auto bin3 = base / "dir" / "bin";
    stdfs::create_directories(bin3 / ".astrala-package", ec);
    const auto c3 = engine_candidates_for(bin3 / "astrala-server");
    REQUIRE(c3.size() == 1u);
    CHECK_EQ(c3[0].file, envdir / "astrala-engine");
}
#endif

TEST(import_lists_usable_repos_only) {
    const auto base = scratch("import-list");
    const auto hub = base / "src" / "hub";
    const auto dest = base / "dest" / "hub";
    repo(hub, "models--org--Llama-3-GGUF", {{"model-Q4_K_M.gguf", "gguf-bytes"}, {"README.md", "r"}});
    repo(hub, "models--mlx-community--Qwen3-4B-4bit", {{"model.safetensors", "w"}, {"config.json", "{}"}});
    repo(hub, "models--org--Something-MLX-GGUF", {{"m.gguf", "g"}});
    repo(hub, "models--org--quantized", {{"model.gguf", "g"}, {"config.json", R"({"quantization": {"bits": 4}})"}});
    repo(hub, "models--org--mlxlib", {{"x.gguf", "g"}});
    repo(hub, "models--org--tagged", {{"x.gguf", "g"}, {"config.json", R"({"library_name": "MLX"})"}});
    repo(hub, "models--ggerganov--whisper.cpp", {{"ggml-base.en.bin", "w"}});
    repo(hub, "models--city96--FLUX.1-dev-gguf", {{"flux1-dev-Q4_0.gguf", "f"}});
    repo(hub, "models--Comfy-Org--Qwen-Image_ComfyUI", {{"split_files/diffusion_models/qwen_image.safetensors", "q"}});
    repo(hub, "models--Qwen--Qwen-Image", {{"model_index.json", "{}"}, {"transformer/a.safetensors", "t"}});
    repo(hub, "models--org--ACE-Step-1.5-GGUF", {{"ace.gguf", "a"}});
    repo(hub, "models--ACE-Step--ACE-Step-v1-3.5B", {{"model.safetensors", "a"}});
    repo(hub, "models--bert--plain", {{"model.safetensors", "b"}, {"config.json", "{}"}});
    repo(hub, "datasets--org--data", {{"x.gguf", "d"}});
    stdfs::create_directory_symlink(hub / "models--org--Llama-3-GGUF", hub / "models--org--linked-GGUF");
    std::error_code ec;
    stdfs::create_directories(dest / "models--city96--FLUX.1-dev-gguf", ec);

    auto l = list_importable(hub, dest);
    REQUIRE(l.has_value());
    std::map<std::string, ImportCandidate> by;
    for (const auto& c : *l) by[c.folder] = c;
    CHECK_EQ(by.size(), std::size_t{5});
    CHECK_EQ(by["models--org--Llama-3-GGUF"].kind, "gguf");
    CHECK_EQ(by["models--org--Llama-3-GGUF"].repo_id, "org/Llama-3-GGUF");
    CHECK_EQ(by["models--org--Llama-3-GGUF"].bytes, std::uintmax_t{11});
    CHECK_EQ(by["models--ggerganov--whisper.cpp"].kind, "whisper");
    CHECK_EQ(by["models--city96--FLUX.1-dev-gguf"].kind, "sdcpp");
    CHECK(by["models--city96--FLUX.1-dev-gguf"].already_present);
    CHECK(!by["models--org--Llama-3-GGUF"].already_present);
    CHECK_EQ(by["models--Comfy-Org--Qwen-Image_ComfyUI"].kind, "sdcpp");
    CHECK_EQ(by["models--org--ACE-Step-1.5-GGUF"].kind, "acestep");
    // a missing source is an empty list, a file is an error
    auto none = list_importable(base / "nope", dest);
    CHECK(none.has_value() && none->empty());
    write(base / "afile", "x");
    CHECK(!list_importable(base / "afile", dest).has_value());
    // listing changed nothing
    CHECK(stdfs::exists(hub / "models--org--Llama-3-GGUF" / "snapshots" / "abc123" / "model-Q4_K_M.gguf"));
}

namespace {

void check_moved_repo(const stdfs::path& dest, const stdfs::path& src) {
    const auto f = dest / "models--org--Llama-3-GGUF" / "snapshots" / "abc123" / "model-Q4_K_M.gguf";
    CHECK(stdfs::is_symlink(f));
    std::ifstream in(f);
    std::string text;
    std::getline(in, text);
    CHECK_EQ(text, "gguf-bytes");
    CHECK(!stdfs::exists(src / "models--org--Llama-3-GGUF"));
}

}   // namespace

TEST(import_moves_by_rename) {
    const auto base = scratch("import-rename");
    const auto hub = base / "src";
    const auto dest = base / "data" / "models" / "hub";
    repo(hub, "models--org--Llama-3-GGUF", {{"model-Q4_K_M.gguf", "gguf-bytes"}});
    repo(hub, "models--ggerganov--whisper.cpp", {{"ggml-base.en.bin", "w"}});
    repo(hub, "models--mlx-community--x", {{"model.safetensors", "w"}});
    repo(hub, "models--org--Dup-GGUF", {{"a.gguf", "new"}});
    repo(dest, "models--org--Dup-GGUF", {{"a.gguf", "old"}});
    // only: one repo by id
    ImportOptions only;
    only.only = {"ggerganov/whisper.cpp"};
    auto r1 = import_hf_cache(hub, dest, only);
    REQUIRE(r1.has_value());
    REQUIRE(r1->size() == 1);
    CHECK((*r1)[0].moved);
    CHECK_EQ((*r1)[0].method, "rename");
    CHECK(stdfs::exists(dest / "models--ggerganov--whisper.cpp" / "snapshots" / "abc123" / "ggml-base.en.bin"));
    CHECK(stdfs::exists(hub / "models--org--Llama-3-GGUF"));
    // everything else
    auto r2 = import_hf_cache(hub, dest);
    REQUIRE(r2.has_value());
    CHECK_EQ(r2->size(), std::size_t{2});
    for (const auto& o : *r2) {
        if (o.folder == "models--org--Dup-GGUF") {
            CHECK(!o.moved);
            CHECK(!o.error.empty());
        } else {
            CHECK(o.moved);
        }
    }
    check_moved_repo(dest, hub);
    CHECK(stdfs::exists(hub / "models--mlx-community--x"));   // MLX stays where it was
    CHECK(stdfs::exists(hub / "models--org--Dup-GGUF"));       // the existing copy is not replaced
    std::ifstream old(dest / "models--org--Dup-GGUF" / "snapshots" / "abc123" / "a.gguf");
    std::string t;
    std::getline(old, t);
    CHECK_EQ(t, "old");
}

TEST(import_copy_verify_delete) {
    const auto base = scratch("import-copy");
    const auto hub = base / "src";
    const auto dest = base / "dest";
    repo(hub, "models--org--Llama-3-GGUF", {{"model-Q4_K_M.gguf", "gguf-bytes"}, {"sub/dir/extra.gguf", "e"}});
    write(hub / "models--org--Llama-3-GGUF" / "blobs" / "big", std::string(3 * 1024 * 1024 + 7, 'z'));
    ImportOptions o;
    o.force_copy = true;
    auto r = import_hf_cache(hub, dest, o);
    REQUIRE(r.has_value());
    REQUIRE(r->size() == 1);
    CHECK((*r)[0].moved);
    CHECK_EQ((*r)[0].method, "copy");
    CHECK_EQ((*r)[0].error, "");
    check_moved_repo(dest, hub);
    CHECK_EQ(stdfs::file_size(dest / "models--org--Llama-3-GGUF" / "blobs" / "big"), std::uintmax_t{3 * 1024 * 1024 + 7});
    CHECK(stdfs::exists(dest / "models--org--Llama-3-GGUF" / "snapshots" / "abc123" / "sub" / "dir" / "extra.gguf"));
    CHECK(!stdfs::exists(dest / ".import-models--org--Llama-3-GGUF.partial"));
}

TEST(import_with_nothing_to_do_creates_nothing) {
    const auto base = scratch("import-empty");
    auto r = import_hf_cache(base / "missing", base / "dest");
    REQUIRE(r.has_value());
    CHECK(r->empty());
    CHECK(!stdfs::exists(base / "dest"));
}

TEST(engines_dir_set_is_the_only_place_outside_a_bundle) {
    const auto base = scratch("envonly");
    const auto envdir = base / "empty";
    std::error_code ec;
    stdfs::create_directories(envdir, ec);
    ::chmod(envdir.c_str(), 0755);
    // A repository layout with an engine in its build folder and in engines/build/bin, and the executable inside it.
    const auto repo = base / "repo";
    write(repo / "cpp" / "CMakeLists.txt", "# repo\n", 0644);
    program(repo / "cpp" / "build-x" / "bin" / "astrala-engine");
    program(repo / "engines" / "build" / "bin" / "astrala-engine");
    const auto exe = repo / "cpp" / "build-x" / "src" / "server" / "astrala-server";
    program(exe);
    {
        EnvVar e("ASTRALA_ENGINES_DIR", nullptr);
        const auto dev = engine_candidates_for(exe);
        REQUIRE(dev.size() == 2u);
        CHECK_EQ(dev[0].file, repo / "cpp" / "build-x" / "bin" / "astrala-engine");
        CHECK_EQ(dev[1].file, repo / "engines" / "build" / "bin" / "astrala-engine");
        CHECK(first_acceptable(dev) == std::optional<stdfs::path>(repo / "cpp" / "build-x" / "bin" / "astrala-engine"));
    }
    {
        EnvVar e("ASTRALA_ENGINES_DIR", envdir.c_str());   // set but empty: no engine, the repo ones are not used
        const auto c = engine_candidates_for(exe);
        REQUIRE(c.size() == 1u);
        CHECK_EQ(c[0].file, envdir / "astrala-engine");
        CHECK(!first_acceptable(c).has_value());
        CHECK(!engine_program().has_value());
        CHECK(!engine_command("sd-cli").has_value());
    }
}
