#include <csignal>
#include <cstdlib>
#include <ctime>

#include "test.hpp"

namespace {
// The shared test client writes whole bodies; when the server answers 413 early and closes, the write must fail
// with EPIPE instead of killing the test process.
[[maybe_unused]] const bool kNoSigpipe = [] {
#if !ASTRALA_WINDOWS   // Windows has no SIGPIPE (a write to a closed socket or pipe fails with an error)
    std::signal(SIGPIPE, SIG_IGN);
#endif
    return true;
}();

// The reference outputs (render_chat, session markdown, the compat rows, conformance) were produced in a zone with
// UTC-7 standard time and US daylight-saving rules, and local-time formatting is part of what they check. Fix that
// zone as a plain POSIX rule (no place name, no zone database needed) so the results do not depend on the machine.
[[maybe_unused]] const bool kFixedZone = [] {
#if ASTRALA_WINDOWS
    // The C runtime takes no POSIX rule part; with a daylight name it applies the US rules (2nd Sunday of March to
    // 1st Sunday of November), which are the rules above.
    ::_putenv_s("TZ", "MST7MDT");
    ::_tzset();
#else
    ::setenv("TZ", "MST7MDT,M3.2.0,M11.1.0", 1);
    ::tzset();
#endif
    return true;
}();
}   // namespace

ASTRALA_TEST_MAIN
