// WP-19 tests (feat_modelsx). HOME and HF_HOME point at a scratch folder: nothing reads the real home or the real
// Hugging Face cache.
#include <cstdlib>
#include <filesystem>

#include "http/testenv.hpp"
#include "test.hpp"

namespace {
const bool g_env = [] {
    const std::string base = std::string(WP19_SCRATCH);
    std::filesystem::create_directories(base + "/home");
    std::filesystem::create_directories(base + "/hf");
    ::setenv("HOME", (base + "/home").c_str(), 1);
#if ASTRALA_WINDOWS
    ::setenv("USERPROFILE", (base + "/home").c_str(), 1);   // the home folder on Windows
#endif
    ::setenv("HF_HOME", (base + "/hf").c_str(), 1);
    ::setenv("HF_HUB_CACHE", (base + "/hf/hub").c_str(), 1);
    ::unsetenv("OLLAMA_MODELS");
    return true;
}();
}   // namespace

ASTRALA_TEST_MAIN
