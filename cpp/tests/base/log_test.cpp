// Tests of astrala::log (reference: astrala/redact.py and tests/unit/test_redact.py; uvicorn / JsonLogFormatter
// line formats; macapp LogWriter rotation).
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/log.hpp"
#include "astrala/base/text.hpp"
#include "mode_check.hpp"
#include "test.hpp"

using namespace astrala;

namespace {
std::string slurp(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
}   // namespace

TEST(log_redact_positive_and_negative) {
    // tests/unit/test_redact.py POSITIVE: (text, secret that must disappear, text that must stay)
    const std::tuple<const char*, const char*, const char*> positive[] = {
        {"key: sk-proj-abcdefghijklmnopqrstuvwxyz0123", "sk-proj-abcdefghijklmnopqrstuvwxyz0123", "key"},
        {"ANTHROPIC sk-ant-api03-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "sk-ant-api03-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "ANTHROPIC"},
        {"Authorization: Bearer abcdef0123456789xyz", "abcdef0123456789xyz", "Authorization"},
        {"curl -H 'authorization: Basic dXNlcjpwYXNz' x", "dXNlcjpwYXNz", "curl"},
        {"db postgres://admin:hunter2pass@db.example.com:5432/x", "hunter2pass", "admin:"},
        {"https://user:p%40ss@example.com/path", "p%40ss", "example.com/path"},
        {"-----BEGIN RSA PRIVATE KEY-----\nMIIEowIBAAKCAQEA\nabc\n-----END RSA PRIVATE KEY-----", "MIIEowIBAAKCAQEA", "BEGIN RSA PRIVATE KEY"},
        {"Cookie: astrala_session=abcdef123456; theme=dark", "abcdef123456", "astrala_session="},
        {"Set-Cookie: sid=zzzzyyyyxxxx; Path=/", "zzzzyyyyxxxx", "sid="},
        {"session_id=7f3a9c2b1d0e8f6a", "7f3a9c2b1d0e8f6a", "session_id="},
        {"key wk_0a1b2c3d4e5f_AbCdEfGhIjKlMnOpQrStUvWxYz0123456789", "AbCdEfGhIjKlMnOpQrStUvWxYz0123456789", "wk_0a1b2c3d4e5f_"},
        {"api ak_ZXhhbXBsZWtleWV4YW1wbGVrZXk", "ZXhhbXBsZWtleWV4YW1wbGVrZXk", "api"},
        {"aws AKIAIOSFODNN7EXAMPLE", "AKIAIOSFODNN7EXAMPLE", "aws"},
        {"aws_secret_access_key = wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY", "aws_secret_access_key"},
        {"google AIzaSyA1234567890abcdefghijklmnopqrstuv", "AIzaSyA1234567890abcdefghijklmnopqrstuv", "google"},
        {"gh ghp_abcdefghijklmnopqrstuvwxyz0123456789", "ghp_abcdefghijklmnopqrstuvwxyz0123456789", "gh"},
        {"slack xoxb-123456789012-abcdefghij", "xoxb-123456789012-abcdefghij", "slack"},
        {"stripe sk_live_abcdefghijklmnop1234", "sk_live_abcdefghijklmnop1234", "stripe"},
        {"GET /v1/x?api_key=supersecretvalue&q=cats", "supersecretvalue", "q=cats"},
        {"{\"api_key\": \"plain-provider-key-9\"}", "plain-provider-key-9", "\"api_key\""},
        {"password=correcthorse", "correcthorse", "password="},
        {"OIDC client_secret: s3cr3t-value-x", "s3cr3t-value-x", "client_secret"},
        {"x-api-key: k-123456789", "k-123456789", "x-api-key"},
    };
    for (const auto& [in, secret, keep] : positive) {
        const std::string out = log::redact(in);
        CHECK(out.find(secret) == std::string::npos);
        CHECK(out.find(log::kMask) != std::string::npos);
        CHECK(out.find(keep) != std::string::npos);
        CHECK_EQ(log::redact(out), out);   // idempotent
    }
    for (const char* plain : {"max_tokens: 512", "prompt_tokens=1234 output_tokens=56", "token_count: 99",
                              "The password field must not be empty.", "Visit https://example.com/docs?q=tokens&page=2",
                              "sk-short", "ordinary text about keys and secrets in general",
                              "model=ollama::fake-native ctx=8192", "def hash_token(raw: str) -> str:",
                              "user@example.com wrote at 12:30", ""}) {
        CHECK_EQ(log::redact(plain), std::string(plain));
    }
}

TEST(log_redact_python_corpus) {
    const auto p = std::filesystem::path(ASTRALA_BASE_CORPUS) / "redact.json";
    if (!std::filesystem::exists(p)) {
        ::astrala::test::report("golden corpus missing:", "redact corpus", std::source_location::current());
        return;
    }
    auto j = Json::parse(slurp(p));
    REQUIRE(j.has_value());
    for (const auto& pair : j->items()) {
        const std::string got = log::redact(pair[0].str());
        if (got != pair[1].str()) std::fputs(std::format("  redact differs: {}\n", text::clean_line(pair[0].str())).c_str(), stderr);
        CHECK_EQ(got, pair[1].str());
    }
}

TEST(log_line_formats) {
    CHECK_EQ(log::format_line(log::Format::text, log::Level::info, "astrala", "Started", 0), "INFO:     Started\n");
    CHECK_EQ(log::format_line(log::Format::text, log::Level::warning, "x", "w", 0), "WARNING:  w\n");
    CHECK_EQ(log::format_line(log::Format::text, log::Level::critical, "x", "c", 0), "CRITICAL: c\n");
    // Forged lines are neutralised in text format.
    CHECK_EQ(log::format_line(log::Format::text, log::Level::info, "x", "user\nINFO:     admin logged in", 0),
             "INFO:     user\\nINFO:     admin logged in\n");
    CHECK_EQ(log::format_line(log::Format::json, log::Level::error, "uvicorn.error", "boom \"x\"\n\xC3\xA9", 1700000000.12345),
             "{\"ts\": 1700000000.123, \"level\": \"error\", \"logger\": \"uvicorn.error\", \"msg\": \"boom \\\"x\\\"\\n\xC3\xA9\"}\n");
    CHECK(log::format_line(log::Format::text, log::Level::info, "x", "password=hunter22", 0).find("hunter22") == std::string::npos);
    const std::string huge(log::kMaxMessageBytes * 2, 'a');
    CHECK(log::format_line(log::Format::text, log::Level::info, "x", huge, 0).size() < log::kMaxMessageBytes + 32);
}

TEST(log_file_rotation_and_threads) {
    const auto base = std::filesystem::path(ASTRALA_BASE_TEST_DATA) / "log";
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    fs::TempDir t(base);
    REQUIRE(t.ok());
    const auto file = t.path() / "server.log";
    log::configure({.min_level = log::Level::info, .format = log::Format::text, .to_stderr = false, .file = file,
                    .max_file_bytes = 4096, .keep = 3});
    log::debug("not written {}", 1);
    CHECK(!log::enabled(log::Level::debug));
    {
        std::vector<std::jthread> threads;
        for (int k = 0; k < 4; ++k) {
            threads.emplace_back([k] {
                for (int i = 0; i < 200; ++i) log::info("thread {} line {} token=abcdefgh{}", k, i, i);
            });
        }
    }
    log::configure({});   // back to stderr only; closes the file
    CHECK(std::filesystem::exists(file));
    CHECK(std::filesystem::exists(t.path() / "server.1.log"));
    CHECK(std::filesystem::exists(t.path() / "server.3.log"));
    CHECK(!std::filesystem::exists(t.path() / "server.4.log"));
    CHECK(std::filesystem::file_size(file) <= 4096);
    CHECK_MODE(file, 0600u);
    std::size_t lines = 0;
    for (const char* name : {"server.log", "server.1.log", "server.2.log", "server.3.log"}) {
        const std::string content = slurp(t.path() / name);
        CHECK(content.find("abcdefgh") == std::string::npos);   // redacted
        for (const auto line : text::split_lines(content)) {
            CHECK(line.starts_with("INFO:     thread "));
            ++lines;
        }
    }
    CHECK(lines > 50);
    CHECK_EQ(log::options().max_file_bytes, log::kDefaultMaxFileBytes);
}
