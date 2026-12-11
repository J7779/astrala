// Test entry point of feat_workspace.
#include <csignal>

#include "test.hpp"

#if !ASTRALA_WINDOWS   // no SIGPIPE on Windows
namespace {
[[maybe_unused]] const bool kNoSigpipe = [] {
    std::signal(SIGPIPE, SIG_IGN);
    return true;
}();
}   // namespace
#endif

ASTRALA_TEST_MAIN
