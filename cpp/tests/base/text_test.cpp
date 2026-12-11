// Tests of astrala::text (reference: Python str methods, bytes.decode("utf-8", "replace"), html.escape).
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "astrala/base/text.hpp"
#include "test.hpp"

using namespace astrala::text;

namespace {
std::string slurp(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
using SV = std::vector<std::string_view>;
}   // namespace

TEST(text_utf8_validation) {
    CHECK(is_valid_utf8(""));
    CHECK(is_valid_utf8("plain ascii"));
    CHECK(is_valid_utf8("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80\xF4\x8F\xBF\xBF"));
    CHECK(is_valid_utf8(std::string_view("a\0b", 3)));
    for (std::string_view bad : {"\x80", "\xC0\x80", "\xC1\xBF", "\xE0\x9F\xBF", "\xED\xA0\x80", "\xED\xBF\xBF",
                                 "\xF0\x8F\xBF\xBF", "\xF4\x90\x80\x80", "\xF5\x80\x80\x80", "\xFF", "\xC3", "\xE2\x82",
                                 "\xF0\x9F\x98"}) {
        CHECK(!is_valid_utf8(bad));
    }
    auto cp = decode_utf8("\xE2\x82\xAC", 0);
    REQUIRE(cp.has_value());
    CHECK(cp->value == U'€');
    CHECK_EQ(cp->length, 3u);
    CHECK(!decode_utf8("abc", 3).has_value());
    CHECK_EQ(encode_utf8(U'\U0001F600'), "\xF0\x9F\x98\x80");
    CHECK_EQ(encode_utf8(static_cast<char32_t>(0xD800)), "\xEF\xBF\xBD");
    CHECK_EQ(encode_utf8(static_cast<char32_t>(0x110000)), "\xEF\xBF\xBD");
    CHECK_EQ(encode_utf8(U'߿'), "\xDF\xBF");
    auto all = decode_utf8_all("a\xC3\xA9");
    REQUIRE(all.has_value());
    CHECK(*all == U"aé");
    auto bad = decode_utf8_all("ab\xFF");
    REQUIRE(!bad);
    CHECK(bad.error().message.find("byte 2") != std::string::npos);
    CHECK_EQ(utf8_length("a\xC3\xA9\xF0\x9F\x98\x80"), 3u);
    // Round trip every code point.
    for (char32_t c = 0; c <= 0x10FFFF; c += (c < 0x3000 ? 1 : 97)) {
        if (c >= 0xD800 && c <= 0xDFFF) continue;
        const std::string e = encode_utf8(c);
        auto d = decode_utf8(e, 0);
        REQUIRE(d.has_value());
        CHECK(d->value == c);
        CHECK_EQ(d->length, e.size());
    }
}

TEST(text_repair_utf8) {
    CHECK_EQ(repair_utf8("\xE2\x82"), "\xEF\xBF\xBD");
    CHECK_EQ(repair_utf8("\xF0\x80\x80"), "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");
    CHECK_EQ(repair_utf8("\xC0\xAF"), "\xEF\xBF\xBD\xEF\xBF\xBD");
    CHECK_EQ(repair_utf8("\xF1\x80\x80\xE2\x82\xAC"), "\xEF\xBF\xBD\xE2\x82\xAC");
    CHECK_EQ(repair_utf8("ok"), "ok");
    const std::filesystem::path dir = std::filesystem::path(ASTRALA_BASE_CORPUS) / "utf8";
    if (!std::filesystem::exists(dir)) {
        ::astrala::test::report("golden corpus missing:", "utf8 corpus", std::source_location::current());
        return;
    }
    for (int i = 0; i < 300; ++i) {
        const auto base = dir / std::format("{:03}", i);
        const std::string in = slurp(base.string() + ".in");
        const std::string want = slurp(base.string() + ".out");
        CHECK_EQ(repair_utf8(in), want);
        CHECK(is_valid_utf8(repair_utf8(in)));
        CHECK_EQ(is_valid_utf8(in), in == want);
    }
}

TEST(text_truncate_utf8) {
    const std::string s = "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80";   // 1 + 2 + 3 + 4 bytes
    CHECK_EQ(truncate_utf8(s, 100), s);
    CHECK_EQ(truncate_utf8(s, 0), "");
    CHECK_EQ(truncate_utf8(s, 1), "a");
    CHECK_EQ(truncate_utf8(s, 2), "a");
    CHECK_EQ(truncate_utf8(s, 3), "a\xC3\xA9");
    CHECK_EQ(truncate_utf8(s, 4), "a\xC3\xA9");
    CHECK_EQ(truncate_utf8(s, 5), "a\xC3\xA9");
    CHECK_EQ(truncate_utf8(s, 6), "a\xC3\xA9\xE2\x82\xAC");
    CHECK_EQ(truncate_utf8(s, 9), "a\xC3\xA9\xE2\x82\xAC");
    CHECK_EQ(truncate_utf8(s, 10), s);
    CHECK_EQ(truncate_utf8("\x80\x80\x80\x80\x80", 3), "\x80\x80\x80");   // garbage: plain byte cut
    std::mt19937 rng(3);
    for (int it = 0; it < 3000; ++it) {
        std::string r;
        const std::size_t n = rng() % 16;
        for (std::size_t k = 0; k < n; ++k) r += encode_utf8(static_cast<char32_t>(rng() % 0x11000));
        const std::size_t cut = rng() % (r.size() + 2);
        const auto t = truncate_utf8(r, cut);
        CHECK(t.size() <= cut);
        CHECK(is_valid_utf8(t));
        CHECK(cut < 4 || t.size() + 3 >= std::min(cut, r.size()));
    }
}

TEST(text_case_and_trim) {
    CHECK_EQ(to_lower_ascii("HeLLo \xC3\x89"), "hello \xC3\x89");
    CHECK_EQ(to_upper_ascii("abc-xyz"), "ABC-XYZ");
    CHECK(iequals("Content-Type", "content-type"));
    CHECK(!iequals("abc", "abd"));
    CHECK(!iequals("abc", "ab"));
    CHECK(istarts_with("Bearer xyz", "bearer "));
    CHECK(iends_with("file.PNG", ".png"));
    CHECK(icontains("multipart/Form-Data; x", "form-data"));
    CHECK(!icontains("ab", "abc"));
    CHECK_EQ(trim("  \t a b \r\n"), "a b");
    CHECK_EQ(trim(""), "");
    CHECK_EQ(trim(" \n "), "");
    CHECK_EQ(trim_left("  x "), "x ");
    CHECK_EQ(trim_right("  x "), "  x");
    CHECK_EQ(trim_chars("//a/b//", "/"), "a/b");
    CHECK_EQ(trim_chars("///", "/"), "");
}

TEST(text_split_join_replace) {
    CHECK(split("a,b,,c", ',') == (SV{"a", "b", "", "c"}));
    CHECK(split("", ',') == (SV{""}));
    CHECK(split(",", ',') == (SV{"", ""}));
    CHECK(split("a::b::c", "::") == (SV{"a", "b", "c"}));
    CHECK(split("a=b=c", '=', 1) == (SV{"a", "b=c"}));
    CHECK(split("a=b", '=', 0) == (SV{"a=b"}));
    CHECK(split("abc", "") == (SV{"abc"}));
    CHECK(split_whitespace("  a \t b\nc  ") == (SV{"a", "b", "c"}));
    CHECK(split_whitespace("   ").empty());
    CHECK(split_lines("a\nb\r\nc\rd\n") == (SV{"a", "b", "c", "d"}));
    CHECK(split_lines("a\n\nb") == (SV{"a", "", "b"}));
    CHECK(split_lines("").empty());
    auto p = partition("key=value=x", "=");
    CHECK(p.found);
    CHECK_EQ(p.before, "key");
    CHECK_EQ(p.after, "value=x");
    CHECK(!partition("abc", "=").found);
    CHECK_EQ(join(SV{"a", "b", "c"}, ", "), "a, b, c");
    CHECK_EQ(join(std::vector<std::string>{}, ","), "");
    CHECK_EQ(join(std::vector<std::string>{"x"}, ","), "x");
    CHECK_EQ(replace_all("aaaa", "aa", "b"), "bb");
    CHECK_EQ(replace_all("abcabc", "b", ""), "acac");
    CHECK_EQ(replace_all("abc", "", "x"), "abc");
    CHECK_EQ(replace_all("x", "x", "xx"), "xx");
}

TEST(text_clean_line) {
    CHECK_EQ(clean_line("GET /x HTTP/1.1"), "GET /x HTTP/1.1");
    CHECK_EQ(clean_line("a\nb\r\tc\\d"), "a\\nb\\r\\tc\\\\d");
    CHECK_EQ(clean_line(std::string_view("\x00\x1B[31m\x7F", 7)), "\\x00\\x1B[31m\\x7F");
    CHECK_EQ(clean_line("\xFF\xC3"), "\\xFF\\xC3");
    CHECK_EQ(clean_line("x\xE2\x80\xA8y\xC2\x85z\xE2\x80\xAE"), "x\\u2028y\\u0085z\\u202E");
    CHECK_EQ(clean_line("caf\xC3\xA9"), "caf\xC3\xA9");
    // Forged line: the injected newline cannot start a new log record.
    CHECK(clean_line("user\n2026-01-01 INFO admin logged in").find('\n') == std::string::npos);
    const std::string long_in(100, 'x');
    const auto cut = clean_line(long_in, 10);
    CHECK_EQ(cut, "xxxxxxxxxx\xE2\x80\xA6");
    std::mt19937 rng(9);
    for (int it = 0; it < 3000; ++it) {
        std::string r;
        const std::size_t n = rng() % 40;
        for (std::size_t k = 0; k < n; ++k) r.push_back(static_cast<char>(rng() & 0xFF));
        const auto c = clean_line(r, 64);
        CHECK(is_valid_utf8(c));
        CHECK(c.size() <= 64 + 3);
        for (const char ch : c) CHECK(static_cast<unsigned char>(ch) >= 0x20 && ch != 0x7F);
    }
}

TEST(text_parse_numbers) {
    CHECK_EQ(parse_int<int>("42").value_or(0), 42);
    CHECK_EQ(parse_int<int>("-42").value_or(0), -42);
    CHECK_EQ(parse_int<int>("+7").value_or(0), 7);
    CHECK_EQ(parse_int<std::int64_t>("9223372036854775807").value_or(0), std::numeric_limits<std::int64_t>::max());
    CHECK_EQ(parse_int<std::int64_t>("-9223372036854775808").value_or(0), std::numeric_limits<std::int64_t>::min());
    CHECK_EQ(std::string(parse_int<std::int64_t>("9223372036854775808").error().code), "range");
    CHECK_EQ(std::string(parse_int<std::uint8_t>("256").error().code), "range");
    CHECK_EQ(parse_int<std::uint8_t>("255").value_or(0), 255);
    CHECK_EQ(std::string(parse_int<unsigned>("-1").error().code), "invalid");
    CHECK_EQ(parse_int<int>("ff", 16).value_or(0), 255);
    for (const char* bad : {"", " 1", "1 ", "1.0", "0x10", "1_000", "+-1", "-+1", "++1", "-", "+", "1e3", "abc"}) {
        CHECK(!parse_int<int>(bad).has_value());
    }
    CHECK_EQ(parse_int_in<int>("5", 1, 10).value_or(0), 5);
    CHECK_EQ(std::string(parse_int_in<int>("11", 1, 10).error().code), "range");
    CHECK_EQ(parse_double("1.5").value_or(0), 1.5);
    CHECK_EQ(parse_double("-2e3").value_or(0), -2000.0);
    CHECK_EQ(parse_double("+.5").value_or(0), 0.5);
    CHECK_EQ(parse_double("5.").value_or(0), 5.0);
    CHECK_EQ(parse_double("1e-400").value_or(1), 0.0);
    CHECK_EQ(std::string(parse_double("1e400").error().code), "range");
    for (const char* bad : {"", ".", "nan", "inf", "-inf", "0x1p3", " 1", "1 ", "1e", "e5", "--1", "+-1", "1.2.3"}) {
        CHECK(!parse_double(bad).has_value());
    }
}

TEST(text_human_size_and_html) {
    CHECK_EQ(human_size(0), "0 B");
    CHECK_EQ(human_size(999), "999 B");
    CHECK_EQ(human_size(1000), "1.0 KB");
    CHECK_EQ(human_size(1500000), "1.5 MB");
    CHECK_EQ(human_size(999'950), "1.0 MB");
    CHECK_EQ(human_size(20'000'000'000ULL), "20.0 GB");
    CHECK_EQ(human_size(std::numeric_limits<std::uint64_t>::max()), "18.4 EB");
    CHECK_EQ(html_escape("<a href=\"x\">&'</a>"), "&lt;a href=&quot;x&quot;&gt;&amp;&#x27;&lt;/a&gt;");
    CHECK_EQ(html_escape("plain \xC3\xA9"), "plain \xC3\xA9");
}
