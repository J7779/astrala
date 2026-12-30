// llama_binary goes through platform::engine_command only: astrala-engine from the app bundle, or
// ASTRALA_ENGINES_DIR when set (then only there), or the dev build, run as `astrala-engine llama-server`; a llama-server on PATH is never used, and a symlinked or
// writable program is refused.
#include <sys/stat.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "http/testenv.hpp"
#include "astrala/feat_localmodels/llamacpp.hpp"
#include "astrala/platform/paths.hpp"
#include "programs.hpp"
#include "test.hpp"

namespace stdfs = std::filesystem;
using astrala::feat_localmodels::LlamaRuntimeConfig;
using astrala::feat_localmodels::llama_binary;

namespace {
stdfs::path fresh(std::string_view name) {
    const stdfs::path p = stdfs::path(WP05_SCRATCH) / "engine-lookup" / std::string(name);
    std::error_code ec;
    stdfs::remove_all(p, ec);
    stdfs::create_directories(p, ec);
    test_chmod(p, 0755);
    return p;
}
void program(const stdfs::path& p) {
    std::ofstream(p) << "#!/bin/sh\nexit 0\n";
    test_chmod(p, 0755);
}
}   // namespace

TEST(llama_binary_uses_the_audited_lookup_only) {
    const auto onpath = fresh("onpath");
    const auto engines = fresh("engines");
    program(onpath / "llama-server");
    const std::string old_path = std::getenv("PATH") ? std::getenv("PATH") : "";   // NOLINT(concurrency-mt-unsafe)
    const char* old_engines_env = std::getenv("ASTRALA_ENGINES_DIR");   // NOLINT(concurrency-mt-unsafe)
    const std::optional<std::string> old_engines = old_engines_env ? std::optional<std::string>(old_engines_env) : std::nullopt;
    ::setenv("PATH", (onpath.string() + ":" + old_path).c_str(), 1);
    LlamaRuntimeConfig cfg;
    auto none = llama_binary(cfg);
    CHECK(!none || none->prefix.front() != (onpath / "llama-server").string());
    ::setenv("ASTRALA_ENGINES_DIR", engines.string().c_str(), 1);
    program(engines / "llama-server");   // a separate llama-server is not an engine any more
    auto separate = llama_binary(cfg);
    CHECK(!separate.has_value());   // ASTRALA_ENGINES_DIR set: only there, no fallback to a real engine
    const std::string engine = std::string("astrala-engine") + astrala::testing::kExe;
    program(engines / engine);
    auto found = llama_binary(cfg);
    REQUIRE(found.has_value());
    CHECK_EQ(found->prefix.size(), std::size_t{2});
    CHECK_EQ(found->prefix.front(), (engines / engine).make_preferred().string());
    CHECK_EQ(found->prefix.back(), std::string("llama-server"));
    std::error_code ec;
    stdfs::remove(engines / engine, ec);
    program(onpath / engine);
    stdfs::create_symlink(onpath / engine, engines / engine, ec);
    auto linked = llama_binary(cfg);
    CHECK(!linked.has_value());
    // the test seam still wins
    cfg.command_override = astrala::feat_localmodels::LlamaCommand{{"/bin/echo"}, "fake"};
    CHECK_EQ(llama_binary(cfg)->label, std::string("fake"));
    if (old_engines) ::setenv("ASTRALA_ENGINES_DIR", old_engines->c_str(), 1);   // the runner's value (ctest sets one)
    else ::unsetenv("ASTRALA_ENGINES_DIR");
    ::setenv("PATH", old_path.c_str(), 1);
}

TEST(model_cache_is_in_the_data_folder) {
    const auto hub = astrala::platform::hf_hub_dir();
    CHECK(hub.generic_string().starts_with(std::filesystem::path(WP05_SCRATCH).generic_string()));
    CHECK(hub.generic_string().find(".cache/huggingface") == std::string::npos);
}
