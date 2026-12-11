// Port of tests/unit/test_redact.py test_logging_filter onto astrala::log (see cpp/tests/PORTED_UNIT_UI.md): every
// line that reaches a log sink is redacted, including the formatted arguments and an exception's message.
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

#include "astrala/base/fs.hpp"
#include "astrala/base/log.hpp"
#include "test.hpp"

using namespace astrala;

TEST(log_ported_logging_filter) {
    const auto base = std::filesystem::path(ASTRALA_BASE_TEST_DATA) / "log-ported";
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    fs::TempDir t(base);
    REQUIRE(t.ok());
    const auto file = t.path() / "server.log";
    log::configure({.min_level = log::Level::info, .format = log::Format::text, .to_stderr = false, .file = file});
    log::info("calling {} with {}", "https://api.example.com", "Authorization: Bearer abcdefghijklmnopqrstu");
    try {
        throw std::invalid_argument("bad key sk-proj-abcdefghijklmnopqrstuvwxyz");
    } catch (const std::exception& e) {
        log::error("failed: ValueError: {}", e.what());
    }
    log::configure({});
    std::ifstream f(file);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    const auto nl = text.find('\n');
    REQUIRE(nl != std::string::npos);
    const std::string first = text.substr(0, nl), second = text.substr(nl + 1);
    CHECK(!first.contains("abcdefghijklmnopqrstu") && first.contains("https://api.example.com"));
    CHECK(!second.contains("sk-proj-abcdefghijklmnopqrstuvwxyz") && second.contains("ValueError"));
}
