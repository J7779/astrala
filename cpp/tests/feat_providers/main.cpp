// WP-04 tests (feat_providers). HOME points at a scratch folder so nothing reads or writes the real home.
#include <cstdlib>
#include "http/testenv.hpp"
#include <filesystem>

#include "test.hpp"

namespace {
const bool g_env = [] {
    const std::string home = std::string(ASTRALA_FP_SCRATCH) + "/home";
    std::filesystem::create_directories(home);
    ::setenv("HOME", home.c_str(), 1);
    return true;
}();
}   // namespace

ASTRALA_TEST_MAIN
