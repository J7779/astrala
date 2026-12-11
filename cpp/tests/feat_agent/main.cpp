#include <csignal>

#include "test.hpp"

// The shared test client writes whole bodies; when the server answers 413 early and closes, the write must fail
// with EPIPE instead of killing the test process.
#if !ASTRALA_WINDOWS   // no SIGPIPE on Windows
namespace {
[[maybe_unused]] const bool kNoSigpipe = [] {
    std::signal(SIGPIPE, SIG_IGN);
    return true;
}();
}   // namespace
#endif

ASTRALA_TEST_MAIN
