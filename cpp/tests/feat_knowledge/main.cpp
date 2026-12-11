#include <csignal>

#include "test.hpp"

namespace {
[[maybe_unused]] const bool kNoSigpipe = [] {
#ifdef SIGPIPE   // Windows has no SIGPIPE (a write to a closed socket fails instead)
    std::signal(SIGPIPE, SIG_IGN);
#endif
    return true;
}();
}   // namespace

ASTRALA_TEST_MAIN
