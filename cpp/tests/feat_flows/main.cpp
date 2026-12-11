#include <csignal>

#include "test.hpp"

// The shared test client writes whole bodies; when the server answers 413 early and closes, the write must fail
// with EPIPE instead of killing the test process.
namespace {
[[maybe_unused]] const bool kNoSigpipe = [] {
#if !ASTRALA_WINDOWS   // Windows has no SIGPIPE (a write to a closed socket or pipe fails with an error)
    std::signal(SIGPIPE, SIG_IGN);
#endif
    return true;
}();
}   // namespace

ASTRALA_TEST_MAIN
