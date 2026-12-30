// HelperHost tests that need no helper program: where the C++ helper programs are looked up, what is refused before
// a child starts (missing or non-executable program, bad names, secrets in the environment, reserved variables), and
// the Seatbelt profile. The helper programs themselves run in customtool_test.cpp; the protocol (restarts, heartbeats,
// hostile peers) in cpp/tests/proc/helper_test.cpp. The Python fake helper these tests used went with cpp/helpers/.
#include <cstdlib>
#include <fstream>

#include "http/testenv.hpp"
#include "common.hpp"
#include "test.hpp"

using namespace astrala;
using feat_helpers::ProcessHelperHost;

namespace {
#if ASTRALA_WINDOWS
constexpr const char* kExe = ".exe";
constexpr const char* kOptHelpers = "C:\\opt\\astrala-helpers";
std::string real_program() {
    const char* c = std::getenv("ComSpec");
    return c != nullptr ? c : "C:\\Windows\\System32\\cmd.exe";
}
#else
constexpr const char* kExe = "";
constexpr const char* kOptHelpers = "/opt/astrala-helpers";
std::string real_program() { return "/bin/sh"; }
#endif
}   // namespace

TEST(host_program_lookup_and_refusals) {
    auto o = wp25::host_options("choice", false);
    o.helpers_dir = wp25::scratch("choice") / "helpers";
    ProcessHelperHost host(o);
    CHECK_EQ(host.helpers_dir(), o.helpers_dir);
    CHECK_EQ(host.program("browser"), (o.helpers_dir / (std::string("browser") + kExe)).string());   // a program, no interpreter, no .py
    auto s = wp25::fake_spec();
    s.program = "/nonexistent/helper";
    CHECK_EQ(std::string(host.shared(s).error().code), std::string("unavailable"));
    const auto plain = wp25::scratch("choice-plain") / "helper";
    std::ofstream(plain) << "not a program\n";
    s.program = plain.string();                                        // a file, but not executable
    CHECK_EQ(std::string(host.shared(s).error().code), std::string("unavailable"));
    s.program = "relative/helper";
    CHECK_EQ(std::string(host.shared(s).error().code), std::string("unavailable"));
    auto s2 = wp25::fake_spec("../evil");
    s2.program = real_program();
    CHECK_EQ(std::string(host.shared(s2).error().code), std::string("invalid"));
    auto s3 = wp25::fake_spec();
    s3.program = real_program();
    s3.env = {{"OPENAI_API_KEY", "sk-x"}};
    CHECK_EQ(std::string(host.shared(s3).error().code), std::string("invalid"));
    s3.env = {{"ASTRALA_HELPER_TMP", "/tmp"}};
    CHECK_EQ(std::string(host.shared(s3).error().code), std::string("invalid"));
    // ASTRALA_HELPERS_DIR is read only when the host reads the environment, and only as an absolute path.
    auto o2 = wp25::host_options("choice2", false);
    o2.read_environment = true;
    ::setenv("ASTRALA_HELPERS_DIR", kOptHelpers, 1);
    CHECK_EQ(ProcessHelperHost(o2).helpers_dir(), std::filesystem::path(kOptHelpers));
    ::setenv("ASTRALA_HELPERS_DIR", "relative", 1);
    CHECK(ProcessHelperHost(o2).helpers_dir() != std::filesystem::path("relative"));
    ::unsetenv("ASTRALA_HELPERS_DIR");
}

TEST(host_sandbox_profile_text) {
    const std::string p = ProcessHelperHost::sandbox_profile("/private/tmp/h", std::nullopt, false, false);
    CHECK(p.contains("(deny network*)"));
    CHECK(p.contains("(deny process-fork)"));
    CHECK(p.contains("(deny file-write*)"));
    CHECK(p.contains("/private/tmp/h"));
    const std::string q = ProcessHelperHost::sandbox_profile("/private/tmp/h", std::filesystem::path("/private/tmp/w"), true, true);
    CHECK(!q.contains("(deny network*)"));
    CHECK(!q.contains("process-fork"));
    CHECK(q.contains("/private/tmp/w"));
}
