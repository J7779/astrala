#include <csignal>

#include "test.hpp"

namespace {
[[maybe_unused]] const bool kNoSigpipe = [] {
#if !ASTRALA_WINDOWS   // Windows has no SIGPIPE (a write to a closed socket or pipe fails with an error)
    std::signal(SIGPIPE, SIG_IGN);
#endif
    return true;
}();
}   // namespace

ASTRALA_TEST_MAIN
