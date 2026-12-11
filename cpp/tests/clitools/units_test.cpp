// Unit tests of the pieces of `astrala` and `astrala-mcp-stdio` that need no server: argument parsing (argparse
// rules of tools/astrala_cli.py), Python str()/strip() compatibility, the URL and loopback rules, terminal-safe
// text, run-id and header checks, and fixed-seed mutation loops over the parsers.
#include <random>

#include "args.hpp"
#include "astrala/clitools/cli.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::clitools;
using astrala::clitools::cli::parse_args;

namespace {
std::expected<cli::Args, std::string> P(std::initializer_list<const char*> a) {
    std::vector<std::string> v;
    for (const char* s : a) v.emplace_back(s);
    return parse_args(v);
}
}   // namespace

TEST(args_defaults_and_intermixed_positionals) {
    auto a = P({"Say", "--no-tools", "hello", "--model", "m1", "there"});
    REQUIRE(a.has_value());
    CHECK_EQ(a->prompt.size(), std::size_t{3});
    CHECK_EQ(a->prompt[2], std::string("there"));
    CHECK(a->no_tools);
    CHECK_EQ(*a->model, std::string("m1"));
    CHECK_EQ(a->output_format, std::string("text"));
    CHECK_EQ(a->mode, std::string("ask"));
    CHECK_EQ(a->limit, 50LL);
    CHECK(a->timeout == 30.0);
}

TEST(args_json_flag_order_and_abbreviations) {
    auto a = P({"--json", "--output-format", "stream-json"});
    REQUIRE(a.has_value());
    CHECK_EQ(a->output_format, std::string("stream-json"));
    a = P({"--output-format=text", "--json"});
    REQUIRE(a.has_value());
    CHECK_EQ(a->output_format, std::string("json"));
    a = P({"--out", "json", "--max", "5", "--det"});
    REQUIRE(a.has_value());
    CHECK_EQ(a->output_format, std::string("json"));
    CHECK_EQ(*a->max_turns, 5LL);
    CHECK(a->detach);
    auto amb = P({"--mo", "x"});
    REQUIRE(!amb.has_value());
    CHECK(amb.error().find("ambiguous option: --mo could match --model, --mode") != std::string::npos);
    a = P({"--mode", "plan"});   // an exact name wins over a longer one it prefixes
    REQUIRE(a.has_value());
    CHECK_EQ(a->mode, std::string("plan"));
}

TEST(args_key_file_cannot_be_abbreviated_and_values_are_not_echoed) {
    auto a = P({"--key", "ak_SECRETVALUE", "status"});
    REQUIRE(!a.has_value());
    CHECK(a.error().starts_with("unrecognized arguments: --key"));
    CHECK(a.error().find("ak_SECRETVALUE") == std::string::npos);
    a = P({"--key=ak_SECRETVALUE"});
    REQUIRE(!a.has_value());
    CHECK(a.error().find("ak_SECRETVALUE") == std::string::npos);
    a = P({"--key-file", "/x/y"});
    REQUIRE(a.has_value());
    CHECK_EQ(*a->key_file, std::string("/x/y"));
}

TEST(args_errors_as_argparse) {
    auto a = P({"--mode", "x"});
    REQUIRE(!a.has_value());
    CHECK_EQ(a.error(), std::string("argument --mode: invalid choice: 'x' (choose from plan, ask, auto)"));
    a = P({"--output-format", "yaml"});
    REQUIRE(!a.has_value());
    CHECK_EQ(a.error(), std::string("argument --output-format: invalid choice: 'yaml' (choose from text, json, stream-json)"));
    a = P({"--max-turns", "many"});
    REQUIRE(!a.has_value());
    CHECK_EQ(a.error(), std::string("argument --max-turns: invalid int value: 'many'"));
    a = P({"--url"});
    REQUIRE(!a.has_value());
    CHECK_EQ(a.error(), std::string("argument --url: expected one argument"));
    a = P({"--url", "--json"});
    REQUIRE(!a.has_value());
    CHECK_EQ(a.error(), std::string("argument --url: expected one argument"));
    a = P({"--json=1"});
    REQUIRE(!a.has_value());
    CHECK(a.error().starts_with("argument --json: ignored explicit argument"));
    a = P({"-x"});
    REQUIRE(!a.has_value());
    CHECK_EQ(a.error(), std::string("unrecognized arguments: -x"));
    a = P({"--timeout", "0"});
    REQUIRE(!a.has_value());
}

TEST(args_negative_numbers_dashdash_and_short_clusters) {
    auto a = P({"--max-turns", "-5"});
    REQUIRE(a.has_value());
    CHECK_EQ(*a->max_turns, -5LL);
    a = P({"-3", "--", "--json", "-q"});
    REQUIRE(a.has_value());
    CHECK_EQ(a->prompt.size(), std::size_t{3});
    CHECK_EQ(a->output_format, std::string("text"));
    a = P({"-q"});
    REQUIRE(a.has_value());
    CHECK(a->quiet);
    a = P({"-qh"});
    REQUIRE(a.has_value());
    CHECK(a->quiet && a->help);
    a = P({"--max-turns", " 1_0 "});
    REQUIRE(a.has_value());
    CHECK_EQ(*a->max_turns, 10LL);
    a = P({"--limit", "99999999999999999999999"});
    REQUIRE(a.has_value());
    CHECK(a->limit > 500);
    a = P({"-", "with space -x"});
    REQUIRE(a.has_value());
    CHECK_EQ(a->prompt.size(), std::size_t{2});
}

TEST(py_str_matches_python) {
    CHECK_EQ(py_str(Json()), std::string("None"));
    CHECK_EQ(py_str(Json(true)), std::string("True"));
    CHECK_EQ(py_str(Json(3)), std::string("3"));
    CHECK_EQ(py_str(Json(1.0)), std::string("1.0"));
    CHECK_EQ(py_str(Json("plain")), std::string("plain"));
    CHECK_EQ(py_str(Json::parse(R"({"a": [1, "x'y", null], "b": {"c": false}})").value()),
             std::string(R"({'a': [1, "x'y", None], 'b': {'c': False}})"));
    CHECK_EQ(py_str(Json::parse(R"(["a\nb", "q\"'"])").value()), std::string(R"(['a\nb', 'q"\''])"));
}

TEST(py_strip_and_code_points) {
    CHECK_EQ(std::string(py_strip("  \t x y \n\r")), std::string("x y"));
    CHECK_EQ(std::string(py_strip("\xc2\xa0" "a" "\xe3\x80\x80")), std::string("a"));
    CHECK_EQ(std::string(py_strip("\x1c" "a" "\x1f")), std::string("a"));
    CHECK_EQ(std::string(py_strip("   ")), std::string());
    CHECK_EQ(std::string(first_code_points("h\xc3\xa9llo", 2)), std::string("h\xc3\xa9"));
    CHECK_EQ(std::string(first_code_points("ab", 10)), std::string("ab"));
}

TEST(url_parts_and_loopback) {
    auto u = parse_url("HTTP://User:pw@LocalHost:8080/x");
    CHECK_EQ(u.scheme, std::string("http"));
    CHECK_EQ(u.hostname, std::string("localhost"));
    CHECK_EQ(u.netloc, std::string("User:pw@LocalHost:8080"));
    u = parse_url("https://[::1]:9/");
    CHECK_EQ(u.hostname, std::string("::1"));
    u = parse_url("127.0.0.1:8080");
    CHECK(u.hostname.empty());
    for (const char* h : {"localhost", "a.localhost", "127.0.0.1", "127.9.9.9", "::1", "[::1]", "::ffff:127.0.0.1"})
        CHECK(is_loopback_host(h));
    for (const char* h : {"", "example.com", "localhost.example", "10.0.0.1", "0.0.0.0", "::", "128.0.0.1", "::2", "127.0.0.1.nip.io"})
        CHECK(!is_loopback_host(h));
    CHECK_EQ(url_for_message("https://u:secret@h:1/p"), std::string("https://h:1/p"));
    CHECK_EQ(url_for_message("http://h/p@x"), std::string("http://h/p@x"));
}

TEST(terminal_safe_replaces_controls) {
    CHECK_EQ(terminal_safe("a\x1b[2Jb\rc\x07\n\td\x7f"), std::string("a?[2Jb?c?\n\td?"));
    CHECK_EQ(terminal_safe("\xc2\x9b" "x"), std::string("?x"));          // C1 CSI
    CHECK_EQ(terminal_safe("\xe2\x80\xae" "x"), std::string("?x"));      // right-to-left override
    CHECK_EQ(terminal_safe("ok \xc3\xa9"), std::string("ok \xc3\xa9"));
    CHECK_EQ(terminal_safe("\xff"), std::string("\xef\xbf\xbd"));
}

TEST(run_ids_and_header_secrets) {
    CHECK(cli::valid_run_id("run_abc-123"));
    for (const char* bad : {"", "../x", "a/b", "a?b", "a b", "a%2F", "a\nb", "a.b"}) CHECK(!cli::valid_run_id(bad));
    CHECK(!cli::valid_run_id(std::string(cli::kMaxRunIdBytes + 1, 'a')));
    CHECK(header_safe_secret("ak_abc"));
    for (const char* bad : {"", "ak_a b", "ak_\r\nX: y", "ak_\x01"}) CHECK(!header_safe_secret(bad));
    CHECK(!header_safe_secret(std::string(5000, 'a')));
}

TEST(secret_is_wiped) {
    Secret s(std::string("ak_wipe-me-please-0123456789"));
    const char* p = s.value().data();
    const std::size_t n = s.value().size();
    s.wipe();
    CHECK(s.empty());
    bool zero = true;
    for (std::size_t i = 0; i < n; ++i) zero = zero && p[i] == '\0';   // heap buffer still owned by the string
    CHECK(zero);
}

TEST(help_text_names_every_option) {
    const std::string h = cli::help_text();
    for (const char* o : {"--url", "--key-file", "--timeout", "--output-format", "--json", "--quiet", "--model", "--agent", "--cwd",
                          "--mode", "--max-turns", "--no-tools", "--allow", "--session", "--detach", "--limit"})
        CHECK(h.find(o) != std::string::npos);
}

// Fixed-seed mutation loops: the parsers return a value or an error, never crash (run under ASan+UBSan).
TEST(mutation_loop_args_and_text_helpers) {
    std::mt19937 rng(0x6e70'3036U);
    const std::vector<std::string> pool{"--url", "--json", "--out", "-q", "-qh", "--", "-5", "--max-turns", "--mode", "auto", "x y",
                                        "--key-file", "--timeout", "1e9", "nan", "--limit", "=", "--allow=a,b", "\xff\xfe", "run"};
    int ok = 0;
    for (int i = 0; i < 5000; ++i) {
        std::vector<std::string> argv;
        const auto n = rng() % 8;
        for (unsigned k = 0; k < n; ++k) {
            std::string w = pool[rng() % pool.size()];
            if (rng() % 3 == 0 && !w.empty()) w[rng() % w.size()] = static_cast<char>(rng() % 256);
            argv.push_back(w);
        }
        auto r = parse_args(argv);
        ok += r.has_value() ? 1 : 0;
        std::string blob;
        const auto len = rng() % 64;
        for (unsigned k = 0; k < len; ++k) blob.push_back(static_cast<char>(rng() % 256));
        (void)terminal_safe(blob);
        (void)py_strip(blob);
        (void)first_code_points(blob, rng() % 70);
        (void)parse_url(blob);
        (void)is_loopback_host(blob);
        (void)url_for_message(blob);
        if (auto j = Json::parse(blob)) (void)py_str(*j);
    }
    CHECK(ok > 0);
}
