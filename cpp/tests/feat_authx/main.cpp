// WP-18 tests. The process environment is fixed before any test: HOME points at a scratch folder (the Llama import
// must never read the real ~/Library) and the fake provider's client secret is in ASTRALA_TEST_OIDC_SECRET.
#include <cstdlib>
#include <filesystem>

#include "test.hpp"
#include "db/win_posix.hpp"

namespace {
const bool g_env = [] {
    const std::string home = std::string(ASTRALA_AX_SCRATCH) + "/home";
    std::filesystem::create_directories(home);
    ::setenv("HOME", home.c_str(), 1);
#if ASTRALA_WINDOWS
    ::setenv("USERPROFILE", home.c_str(), 1);   // the home folder Windows code reads
#endif
    ::setenv("ASTRALA_TEST_OIDC_SECRET", "mock-client-secret-not-a-real-secret", 1);   // fixed TEST value (mock_oidc.py)
    return true;
}();
}   // namespace

ASTRALA_TEST_MAIN
