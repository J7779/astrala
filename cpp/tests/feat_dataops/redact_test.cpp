// Tests of the redaction port (astrala/redact.py; tests/unit/test_redact.py ported, plus a byte-for-byte comparison
// with Python's output on 4,028 texts, a planted-secret property test and a linear-time check).
#include <chrono>
#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <vector>

#include "astrala/feat_dataops/redact.hpp"
#include "test.hpp"

using namespace astrala;
using astrala::feat_dataops::kMask;
using astrala::feat_dataops::redact;

namespace {

std::vector<Json> fixture_lines(const std::string& name) {
    std::vector<Json> out;
    std::ifstream in(std::string(ASTRALA_DATAOPS_FIXTURES) + "/" + name);
    std::string line;
    while (std::getline(in, line)) {
        auto j = Json::parse(line);
        if (j) out.push_back(std::move(*j));
    }
    return out;
}

struct Xorshift {
    std::uint64_t s;
    std::uint64_t next() noexcept {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    std::size_t below(std::size_t n) noexcept { return static_cast<std::size_t>(next() % n); }
};

}   // namespace

TEST(redact_patterns_compile) {
    const auto p = feat_dataops::redact_problem();
    if (p) std::println("{}", *p);
    CHECK(!p.has_value());
}

TEST(redact_matches_python_byte_for_byte) {
    const auto cases = fixture_lines("redact_cases.jsonl");
    REQUIRE(cases.size() > 4000);
    std::size_t texts = 0, keys = 0, objs = 0, bad = 0;
    for (const Json& c : cases) {
        if (c.contains("in")) {
            ++texts;
            const std::string got = redact(c["in"].str());
            const std::string got_url = feat_dataops::redact_urls(c["in"].str());
            if (got != c["out"].str() || got_url != c["url"].str()) {
                if (++bad <= 10) {
                    std::println("MISMATCH in:  {}\n  py:  {}\n  c++: {}\n  pyurl: {}\n  c++url: {}", c["in"].str(),
                                 c["out"].str(), got, c["url"].str(), got_url);
                }
            }
        } else if (c.contains("key")) {
            ++keys;
            CHECK_EQ(feat_dataops::is_secret_key(c["key"].str()), c["secret"].bool_or(false));
        } else if (c.contains("obj")) {
            ++objs;
            CHECK(feat_dataops::redact_obj(c["obj"]) == c["redacted"]);
        }
    }
    CHECK_EQ(bad, std::size_t{0});
    CHECK(texts > 4000 && keys > 20 && objs == 3);
}

// tests/unit/test_redact.py POSITIVE
TEST(redact_positive_cases) {
    struct P { const char* text; const char* secret; const char* keep; };
    const P cases[] = {
        {"key: sk-proj-abcdefghijklmnopqrstuvwxyz0123", "sk-proj-abcdefghijklmnopqrstuvwxyz0123", "key"},
        {"ANTHROPIC sk-ant-api03-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "sk-ant-api03-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", "ANTHROPIC"},
        {"Authorization: Bearer abcdef0123456789xyz", "abcdef0123456789xyz", "Authorization"},
        {"curl -H 'authorization: Basic dXNlcjpwYXNz' x", "dXNlcjpwYXNz", "curl"},
        {"sent bearer eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0.dozjgNryP4J3jVmNHl0w5N_XgL0n3I9PlFUP0THsR8U ok",
         "dozjgNryP4J3jVmNHl0w5N_XgL0n3I9PlFUP0THsR8U", "ok"},
        {"db postgres://admin:hunter2pass@db.example.com:5432/x", "hunter2pass", "admin:"},
        {"https://user:p%40ss@example.com/path", "p%40ss", "example.com/path"},
        {"-----BEGIN RSA PRIVATE KEY-----\nMIIEowIBAAKCAQEA\nabc\n-----END RSA PRIVATE KEY-----", "MIIEowIBAAKCAQEA", "BEGIN RSA PRIVATE KEY"},
        {"{\"private_key\": \"-----BEGIN PRIVATE KEY-----\\nMIIEvQIBADAN\\n-----END PRIVATE KEY-----\\n\"}", "MIIEvQIBADAN", "private_key"},
        {"Cookie: astrala_session=abcdef123456; theme=dark", "abcdef123456", "astrala_session="},
        {"Set-Cookie: sid=zzzzyyyyxxxx; Path=/", "zzzzyyyyxxxx", "sid="},
        {"session_id=7f3a9c2b1d0e8f6a", "7f3a9c2b1d0e8f6a", "session_id="},
        {"key wk_0a1b2c3d4e5f_AbCdEfGhIjKlMnOpQrStUvWxYz0123456789", "AbCdEfGhIjKlMnOpQrStUvWxYz0123456789", "wk_0a1b2c3d4e5f_"},
        {"api ak_ZXhhbXBsZWtleWV4YW1wbGVrZXk", "ZXhhbXBsZWtleWV4YW1wbGVrZXk", "api"},
        {"aws AKIAIOSFODNN7EXAMPLE", "AKIAIOSFODNN7EXAMPLE", "aws"},
        {"aws_secret_access_key = wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY", "aws_secret_access_key"},
        {"google AIzaSyA1234567890abcdefghijklmnopqrstuv", "AIzaSyA1234567890abcdefghijklmnopqrstuv", "google"},
        {"gh ghp_abcdefghijklmnopqrstuvwxyz0123456789", "ghp_abcdefghijklmnopqrstuvwxyz0123456789", "gh"},
        {"hf hf_abcdefghijklmnopqrstuvwxyzABCDEFGH", "hf_abcdefghijklmnopqrstuvwxyzABCDEFGH", "hf"},
        {"slack xoxb-123456789012-abcdefghij", "xoxb-123456789012-abcdefghij", "slack"},
        {"stripe sk_live_abcdefghijklmnop1234", "sk_live_abcdefghijklmnop1234", "stripe"},
        {"DefaultEndpointsProtocol=https;AccountName=acct;AccountKey=abc123def456ghi789jkl==;", "abc123def456ghi789jkl==", "AccountName=acct"},
        {"GET /v1/x?api_key=supersecretvalue&q=cats", "supersecretvalue", "q=cats"},
        {"{\"api_key\": \"plain-provider-key-9\"}", "plain-provider-key-9", "\"api_key\""},
        {"password=correcthorse", "correcthorse", "password="},
        {"OIDC client_secret: s3cr3t-value-x", "s3cr3t-value-x", "client_secret"},
        {"x-api-key: k-123456789", "k-123456789", "x-api-key"},
    };
    for (const P& p : cases) {
        const std::string out = redact(p.text);
        CHECK(!out.contains(p.secret));
        CHECK(out.contains(kMask));
        CHECK(out.contains(p.keep));
    }
}

// tests/unit/test_redact.py NEGATIVE and test_idempotent_and_non_strings
TEST(redact_negative_and_idempotent) {
    for (const char* t : {"max_tokens: 512", "prompt_tokens=1234 output_tokens=56", "token_count: 99",
                          "The password field must not be empty.", "Visit https://example.com/docs?q=tokens&page=2",
                          "sk-short", "ordinary text about keys and secrets in general", "model=ollama::fake-native ctx=8192",
                          "def hash_token(raw: str) -> str:", "user@example.com wrote at 12:30", ""}) {
        CHECK_EQ(redact(t), std::string(t));
    }
    const std::string once = redact("password=correcthorse Bearer abcdefghijklmnop");
    CHECK_EQ(redact(once), once);
}

TEST(redact_obj_ports_python_case) {
    auto obj = Json::parse(R"({"providers": {"x": {"url": "http://u:pw12345@h/", "api_key": "abc", "name": "X"}},
        "mcp_servers": [{"name": "m", "headers": {"Authorization": "Bearer q"}}],
        "max_tokens": 10, "settings": {"hf_token": "", "note": "my key is sk-proj-abcdefghijklmnopqrstuvwxyz"}})");
    REQUIRE(obj.has_value());
    const Json out = feat_dataops::redact_obj(*obj);
    CHECK_EQ(out.at_path({"providers", "x", "api_key"}).str(), std::string(kMask));
    CHECK(!out.at_path({"providers", "x", "url"}).str().contains("pw12345"));
    CHECK_EQ(out.at_path({"providers", "x", "name"}).str(), std::string("X"));
    CHECK(out["mcp_servers"][0]["headers"] == Json::object({{"Authorization", Json(kMask)}}));
    CHECK_EQ(out["max_tokens"].int_or(0), 10);
    CHECK_EQ(out.at_path({"settings", "hf_token"}).str(), std::string(""));
    CHECK(!out.at_path({"settings", "note"}).str().contains("sk-proj"));
    CHECK_EQ(obj->at_path({"providers", "x", "api_key"}).str(), std::string("abc"));
}

// Property: known secrets planted at random positions in random text never survive.
TEST(redact_planted_secrets_never_survive) {
    Xorshift rng{0x5eed2026u};
    const std::string alpha = "abcXYZ019 _-.:=;,/\"'[]{}?&#@\n\té名";
    auto rand_word = [&](std::size_t n, std::string_view set) {
        std::string s;
        for (std::size_t i = 0; i < n; ++i) s.push_back(set[rng.below(set.size())]);
        return s;
    };
    const std::string an = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    const std::string up = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::size_t planted = 0;
    for (int it = 0; it < 3000; ++it) {
        std::string body;
        std::string text;
        switch (rng.below(10)) {
            case 0: body = "sk-proj-" + rand_word(24, an); text = body; break;
            case 1: body = "ghp_" + rand_word(36, an); text = body; break;
            case 2: body = "AKIA" + rand_word(16, up); text = body; break;
            case 3: body = "hf_" + rand_word(34, an); text = body; break;
            case 4: body = "xK" + rand_word(14, an); text = "password=" + body; break;
            case 5: body = "Q" + rand_word(20, an); text = "Authorization: Bearer " + body; break;
            case 6: body = rand_word(30, an) + "x"; text = "-----BEGIN RSA PRIVATE KEY-----\n" + body + "\n-----END RSA PRIVATE KEY-----"; break;
            case 7: body = "Pw" + rand_word(12, an); text = "https://user:" + body + "@example.com/"; break;
            case 8: body = "ak_" + rand_word(24, an); text = body; break;
            default: body = "V" + rand_word(10, an); text = "--api-key " + body; break;
        }
        std::string s = rand_word(rng.below(60), alpha);
        // Plant on a line of its own (whitespace boundaries): a token glued to arbitrary text is a different token.
        s += "\n" + text + "\n" + rand_word(rng.below(60), alpha);
        const std::string out = redact(s);
        if (out.contains(body)) std::println("survived: {}", s);
        CHECK(!out.contains(body));
        ++planted;
    }
    CHECK_EQ(planted, std::size_t{3000});
}

// Adversarial inputs of 256 KiB finish in bounded time (no backtracking blow-up), and hostile bytes never throw.
TEST(redact_is_linear_and_total) {
    const std::vector<std::string> unit = {"token=1:", "x-k=[REDACTED]", "-----BEGIN A PRIVATE KEY-----", "-----END ",
                                           "password=" , "aaaaaaaaaa", "Bearer ", "://a:", "?token=[REDACTED]"};
    for (const std::string& u : unit) {
        std::string big;
        while (big.size() < 256 * 1024) big += u;
        const auto t0 = std::chrono::steady_clock::now();
        const std::string out = redact(big);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(!out.empty());
        CHECK(ms < 20000);
    }
    std::string junk;
    for (int i = 0; i < 4096; ++i) junk.push_back(static_cast<char>((i * 151) & 0xff));
    CHECK(!redact(junk).empty());
    CHECK(!redact(std::string_view("\0password=abcdef\0", 18)).contains("abcdef"));
}
