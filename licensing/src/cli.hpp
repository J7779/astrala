// Entry points of the licence generator (main.cpp only hardens the process and calls run()).
#pragma once

namespace astrala::licensing {

// Runs one command; returns the process exit code (documented in licensing/README.md).
[[nodiscard]] int run(int argc, char** argv);
// Crypto test vectors and a sign/verify round trip; 0 = all passed, 7 = a failure.
[[nodiscard]] int run_selftest(bool json);

}   // namespace astrala::licensing
