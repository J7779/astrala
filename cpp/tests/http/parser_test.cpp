// Request head, path, query, chunked, date parsing: valid and hostile inputs, truncation, mutation loop.
#include <format>
#include <string>
#include <vector>

#include "astrala/http/parser.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::http;

namespace {

int status_of(std::string_view head) {
    auto r = parse_request_head(head);
    return r ? 200 : r.error().status;
}

struct Rng {
    std::uint64_t s;
    std::uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
};

std::string mutate(std::string m, Rng& rng) {
    const int edits = 1 + static_cast<int>(rng.next() % 5);
    for (int e = 0; e < edits; ++e) {
        if (m.empty()) {
            m.push_back(static_cast<char>(rng.next() & 0xff));
            continue;
        }
        const auto pos = static_cast<std::size_t>(rng.next() % m.size());
        switch (rng.next() % 5) {
            case 0: m[pos] = static_cast<char>(rng.next() & 0xff); break;
            case 1: m.insert(pos, 1, static_cast<char>(rng.next() & 0xff)); break;
            case 2: m.erase(pos, 1 + rng.next() % 4); break;
            case 3: m.insert(pos, std::string(1 + rng.next() % 8, "\r\n :%;\"\0"[rng.next() % 8])); break;
            default: m.insert(pos, m.substr(pos, rng.next() % 16)); break;
        }
    }
    return m;
}

}   // namespace

TEST(parse_valid_heads) {
    auto r = parse_request_head("GET /a/b?x=1&y=%20 HTTP/1.1\r\nHost: example.com:8080\r\nAccept: */*\r\nX-Multi: 1\r\nx-multi: 2\r\n\r\n");
    REQUIRE(r.has_value());
    CHECK_EQ(r->method, std::string("GET"));
    CHECK_EQ(r->raw_path, std::string("/a/b"));
    CHECK_EQ(r->raw_query, std::string("x=1&y=%20"));
    CHECK_EQ(r->minor_version, 1);
    CHECK(r->keep_alive);
    CHECK(r->framing == BodyFraming::none);
    CHECK_EQ(r->headers.get_all("X-MULTI").size(), 2u);
    CHECK_EQ(r->headers.get_or("accept", "-"), std::string_view("*/*"));

    r = parse_request_head("POST /u HTTP/1.1\r\nHost: h\r\nContent-Length: 42\r\nExpect: 100-Continue\r\nConnection: close\r\n\r\n");
    REQUIRE(r.has_value());
    CHECK(r->framing == BodyFraming::length);
    CHECK_EQ(r->content_length, 42u);
    CHECK(r->expect_continue);
    CHECK(!r->keep_alive);

    r = parse_request_head("POST /u HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: Chunked\r\n\r\n");
    REQUIRE(r.has_value());
    CHECK(r->framing == BodyFraming::chunked);

    r = parse_request_head("GET / HTTP/1.0\r\n\r\n");
    REQUIRE(r.has_value());
    CHECK(!r->keep_alive);
    r = parse_request_head("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n");
    REQUIRE(r.has_value());
    CHECK(r->keep_alive);

    r = parse_request_head("OPTIONS * HTTP/1.1\r\nHost: h\r\n\r\n");
    REQUIRE(r.has_value());
    CHECK(r->asterisk);
    CHECK_EQ(status_of("GET * HTTP/1.1\r\nHost: h\r\n\r\n"), 400);
    // OWS around values is trimmed; Content-Length: 0 means no body
    r = parse_request_head("PUT /x HTTP/1.1\r\nHost:h\r\nContent-Length: \t0 \t\r\nX-Empty:\r\n\r\n");
    REQUIRE(r.has_value());
    CHECK(r->framing == BodyFraming::none);
    CHECK_EQ(r->headers.get_or("x-empty", "-"), std::string_view(""));
    // up to 4 leading CRLFs
    CHECK_EQ(status_of("\r\n\r\nGET / HTTP/1.1\r\nHost: h\r\n\r\n"), 200);
    CHECK_EQ(status_of("\r\n\r\n\r\n\r\n\r\nGET / HTTP/1.1\r\nHost: h\r\n\r\n"), 400);
    // obs-text in values is allowed
    CHECK_EQ(status_of("GET / HTTP/1.1\r\nHost: h\r\nX: caf\xC3\xA9\r\n\r\n"), 200);
}

TEST(parse_refuses_smuggling_and_malformed) {
    const std::vector<std::pair<std::string_view, int>> cases = {
        {"POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\nContent-Length: 1\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1,1\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nContent-Length: -1\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 0x10\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1 2\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 18446744073709551616\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nContent-Length: \r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked, identity\r\n\r\n", 501},
        {"POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: identity\r\n\r\n", 501},
        {"POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding\t: chunked\r\n\r\n", 400},
        {"POST / HTTP/1.1\r\nHost: h\r\n Transfer-Encoding: chunked\r\n\r\n", 400},
        {"POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: h\r\nX: a\r\n\tb\r\n\r\n", 400},
        {"GET / HTTP/1.1\nHost: h\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: h\rX: y\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: h\r\nX: a\x7f\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: h\r\nX: a\x00\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: h\r\n: novalue\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: h\r\nNoColon\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHo(st: h\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: a\r\nhost: a\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: a/b\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: a@b\r\n\r\n", 400},
        {"GET / HTTP/1.2\r\nHost: h\r\n\r\n", 505},
        {"GET / HTTP/0.9\r\n\r\n", 505},
        {"GET / HTTP/1.10\r\nHost: h\r\n\r\n", 400},
        {"GET / http/1.1\r\nHost: h\r\n\r\n", 400},
        {"GET /\r\nHost: h\r\n\r\n", 400},
        {"GET / HTTP/1.1 extra\r\nHost: h\r\n\r\n", 400},
        {"GET\t/ HTTP/1.1\r\nHost: h\r\n\r\n", 400},
        {"G@T / HTTP/1.1\r\nHost: h\r\n\r\n", 400},
        {"GET /a#frag HTTP/1.1\r\nHost: h\r\n\r\n", 400},
        {"GET /a\x80 HTTP/1.1\r\nHost: h\r\n\r\n", 400},
        {"GET http://h/ HTTP/1.1\r\nHost: h\r\n\r\n", 400},
        {"GET h:80 HTTP/1.1\r\nHost: h\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nHost: h\r\nExpect: something\r\n\r\n", 417},
        {"GET / HTTP/1.1\r\nHost: h\r\n\r\nGET", 400},
        {"GET / HTTP/1.1\r\nHost: h\r\n", 400},
        {"", 400},
    };
    for (const auto& [head, want] : cases) {
        const int got = status_of(head);
        CHECK_EQ(got, want);
        if (got != want) std::fputs(std::format("    head: {:?}\n", head).c_str(), stderr);
    }
    CHECK_EQ(status_of(std::format("{} / HTTP/1.1\r\nHost: h\r\n\r\n", std::string(21, 'G'))), 400);
}

TEST(parse_limits) {
    Limits lim;
    CHECK_EQ(status_of(std::format("GET /{} HTTP/1.1\r\nHost: h\r\n\r\n", std::string(kMaxLineBytes, 'a'))), 414);
    CHECK_EQ(status_of(std::format("GET / HTTP/1.1\r\nHost: h\r\nX: {}\r\n\r\n", std::string(kMaxLineBytes, 'a'))), 431);
    std::string h = "GET / HTTP/1.1\r\nHost: h\r\n";
    for (std::size_t i = 0; i < kMaxHeaderCount - 1; ++i) h += std::format("X{}: v\r\n", i);
    CHECK_EQ(status_of(h + "\r\n"), 200);
    CHECK_EQ(status_of(h + "One: more\r\n\r\n"), 431);
    lim.max_header_count = 3;
    CHECK(!parse_request_head("GET / HTTP/1.1\r\nHost: h\r\nA: 1\r\nB: 2\r\nC: 3\r\n\r\n", lim).has_value());
    lim = Limits{};
    lim.max_header_bytes = 64;
    auto r = parse_request_head("GET / HTTP/1.1\r\nHost: h\r\nX-Long-Header: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n\r\n", lim);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().status, 431);
}

TEST(parse_truncated_at_every_offset) {
    const std::string full = "POST /p?q=1 HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\nX: y\r\n\r\n";
    for (std::size_t i = 0; i < full.size(); ++i) {
        auto r = parse_request_head(std::string_view(full).substr(0, i));
        CHECK(!r.has_value());
    }
    CHECK(parse_request_head(full).has_value());
}

TEST(normalize_path_rules) {
    auto ok = [](std::string_view in, std::string_view want) {
        auto r = normalize_path(in);
        CHECK(r.has_value());
        if (r) {
            CHECK_EQ(*r, std::string(want));
            if (*r != want) std::fputs(std::format("    path: {:?}\n", in).c_str(), stderr);
        }
    };
    auto bad = [](std::string_view in) {
        auto r = normalize_path(in);
        CHECK(!r.has_value());
        if (r) std::fputs(std::format("    accepted: {:?} -> {:?}\n", in, *r).c_str(), stderr);
        if (!r) CHECK_EQ(r.error().status / 100, 4);
    };
    ok("/", "/");
    ok("//", "/");
    ok("/a/b", "/a/b");
    ok("/a/b/", "/a/b/");
    ok("/a//b", "/a/b");
    ok("///a", "/a");
    ok("/a/./b", "/a/b");
    ok("/a/.", "/a/");
    ok("/a/b/..", "/a/");
    ok("/a/b/../c", "/a/c");
    ok("/a/%2e%2E/c", "/c");
    ok("/a/%2e/c", "/a/c");
    ok("/static/css/..//index.html", "/static/index.html");
    ok("/%41%42", "/AB");
    ok("/a%20b", "/a b");
    ok("/caf%C3%A9", "/caf\xC3\xA9");
    ok("/a+b", "/a+b");
    ok("/..a/b..", "/..a/b..");
    ok("/a/...", "/a/...");
    bad("");
    bad("a");
    bad("/..");
    bad("/../a");
    bad("/a/../..");
    bad("/%2e%2e/a");
    bad("/a/%2e%2e/%2e%2e");
    bad("/a%2fb");
    bad("/a%2Fb");
    bad("/a%5cb");
    bad("/a\\b");
    bad("/a%00b");
    bad("/a%0d%0aSet-Cookie:x");
    bad("/a%7f");
    bad("/a%");
    bad("/a%4");
    bad("/a%g0");
    bad("/a%C3");
    bad("/%ED%A0%80");   // surrogate
    bad("/%C0%AF");      // overlong '/'
    std::string deep;
    for (std::size_t i = 0; i <= kMaxPathSegments; ++i) deep += "/x";
    bad(deep);
}

TEST(query_parsing_matches_parse_qsl) {
    auto q = parse_query("a=1&b=&c&a=2&d=x+y&e=%41%zz&&f=%E2%82%AC&g=%FF&=v");
    REQUIRE(q.has_value());
    const Params want = {{"a", "1"}, {"b", ""}, {"c", ""}, {"a", "2"}, {"d", "x y"}, {"e", "A%zz"},
                         {"f", "\xE2\x82\xAC"}, {"g", "\xEF\xBF\xBD"}, {"", "v"}};
    CHECK(*q == want);
    CHECK(!parse_query("a=%00").has_value());
    std::string many;
    for (int i = 0; i < 300; ++i) many += "x=1&";
    CHECK(!parse_query(many).has_value());
    CHECK(parse_query(many, 400).has_value());
    CHECK(parse_query("")->empty());
}

TEST(percent_decode_strict) {
    CHECK_EQ(std::string(percent_decode("a%20b+c").value_or("?")), std::string("a b+c"));
    CHECK_EQ(std::string(percent_decode("a%20b+c", true).value_or("?")), std::string("a b c"));
    CHECK(!percent_decode("%").has_value());
    CHECK(!percent_decode("%2").has_value());
    CHECK(!percent_decode("%x1").has_value());
}

TEST(utf8_validation) {
    CHECK(is_valid_utf8("plain"));
    CHECK(is_valid_utf8("\xF0\x9F\x98\x80"));
    CHECK(!is_valid_utf8("\xF0\x9F\x98"));
    CHECK(!is_valid_utf8("\xF4\x90\x80\x80"));
    CHECK(!is_valid_utf8("\xE0\x80\x80"));
    CHECK_EQ(utf8_replace_invalid("a\xFF" "b"), std::string("a\xEF\xBF\xBD" "b"));
}

namespace {
Result<std::string> dechunk(std::string_view in, std::uint64_t limit = 1 << 20, std::size_t step = SIZE_MAX) {
    ChunkedDecoder d(limit);
    std::string out;
    std::size_t pos = 0;
    while (pos < in.size() && !d.done()) {
        const auto piece = in.substr(pos, std::min(step, in.size() - pos));
        auto p = d.decode(piece, out, 7);
        if (!p) return std::unexpected(p.error());
        pos += p->consumed;
        if (p->consumed == 0 && !p->done && piece.size() > 0 && out.size() == 0) return fail("stuck", "no progress");
    }
    if (!d.done()) return fail("incomplete", "incomplete", 400);
    return out;
}
}   // namespace

TEST(chunked_decoding) {
    const std::string body = "4\r\nWiki\r\n5;ext=1;q=\"x y\"\r\npedia\r\nE\r\n in\r\n\r\nchunks.\r\n0\r\nTrailer: yes\r\nOther: 2\r\n\r\n";
    for (std::size_t step : {std::size_t{1}, std::size_t{2}, std::size_t{3}, std::size_t{7}, std::size_t{1000}}) {
        auto r = dechunk(body, 1 << 20, step);
        REQUIRE(r.has_value());
        CHECK_EQ(*r, std::string("Wikipedia in\r\n\r\nchunks."));
    }
    // decoding stops exactly at the end of the message (pipelined bytes after it are not consumed)
    ChunkedDecoder d(100);
    std::string out;
    auto p = d.decode("1\r\na\r\n0\r\n\r\nGET / HTTP/1.1", out, 100);
    REQUIRE(p.has_value());
    CHECK(p->done);
    CHECK_EQ(p->consumed, std::string_view("1\r\na\r\n0\r\n\r\n").size());

    const std::vector<std::string_view> bad = {
        "g\r\nx\r\n0\r\n\r\n",              // not hex
        "\r\n0\r\n\r\n",                   // empty size
        " 1\r\na\r\n0\r\n\r\n",            // leading space
        "1 \r\na\r\n0\r\n\r\n",            // trailing space
        "1\na\r\n0\r\n\r\n",               // bare LF
        "1\r\nab\r\n0\r\n\r\n",            // data longer than size
        "1\r\na\n0\r\n\r\n",               // no CRLF after data
        "11111111111111111\r\n",           // 17 hex digits
        "1;\r\na\r\n0\r\n\r\n",            // empty extension name
        "1;a=\"x\r\na\r\n0\r\n\r\n",        // unterminated quoted ext
        "1;a b\r\na\r\n0\r\n\r\n",          // space in extension
        "0\r\nBad Trailer\r\n\r\n",         // trailer without colon
        "0\r\n folded: x\r\n\r\n",          // folded trailer
        "0\r\nX: a\x01\r\n\r\n",            // control in trailer
        "+1\r\na\r\n0\r\n\r\n",
        "0x1\r\na\r\n0\r\n\r\n",
    };
    for (auto b : bad) {
        auto r = dechunk(b);
        CHECK(!r.has_value());
        if (r) std::fputs(std::format("    accepted chunked: {:?}\n", b).c_str(), stderr);
    }
    // limits: a chunk over the remaining limit is refused before its data arrives (413)
    auto over = dechunk("FFFFFFFFFFFFFFFF\r\n", 1000);
    REQUIRE(!over.has_value());
    CHECK_EQ(over.error().status, 413);
    auto sum = dechunk("200\r\n" + std::string(0x200, 'a') + "\r\n200\r\n" + std::string(0x200, 'a') + "\r\n0\r\n\r\n", 1000);
    REQUIRE(!sum.has_value());
    CHECK_EQ(sum.error().status, 413);
    // size line and trailer length limits
    CHECK(!dechunk("1;" + std::string(kMaxLineBytes + 10, 'a') + "\r\na\r\n0\r\n\r\n").has_value());
    std::string trailers = "0\r\n";
    for (int i = 0; i < 2000; ++i) trailers += "T: v\r\n";
    CHECK(!dechunk(trailers + "\r\n").has_value());
}

TEST(http_dates) {
    CHECK_EQ(http_date(784111777), std::string("Sun, 06 Nov 1994 08:49:37 GMT"));
    CHECK_EQ(parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT").value_or(0), 784111777);
    CHECK(!parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT").has_value());
    CHECK(!parse_http_date("Sun, 06 Foo 1994 08:49:37 GMT").has_value());
    CHECK(!parse_http_date("Sun, 06 Nov 1994 25:49:37 GMT").has_value());
    CHECK_EQ(http_date_now().size(), 29u);
}

TEST(json_quote_escapes) {
    CHECK_EQ(json_quote("a\"b\\c\n\x01"), std::string("\"a\\\"b\\\\c\\n\\u0001\""));
    CHECK_EQ(json_quote("caf\xC3\xA9"), std::string("\"caf\xC3\xA9\""));
    CHECK_EQ(json_quote("\xFF"), std::string("\"\xEF\xBF\xBD\""));
}

TEST(parser_mutation_loop) {
    const std::vector<std::string> seeds = {
        "GET /a/b?x=1 HTTP/1.1\r\nHost: h\r\nCookie: a=b; c=d\r\n\r\n",
        "POST /up HTTP/1.1\r\nHost: h\r\nContent-Length: 10\r\nExpect: 100-continue\r\n\r\n",
        "POST /up HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n",
        "GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n",
    };
    const std::vector<std::string> chunk_seeds = {
        "4\r\nWiki\r\n5;e=\"v\"\r\npedia\r\n0\r\nT: v\r\n\r\n",
        "1\r\na\r\n0\r\n\r\n",
    };
    Rng rng{0x1234567887654321ull};
    constexpr int kIterations = 20000;
    int accepted = 0;
    for (int i = 0; i < kIterations; ++i) {
        const std::string m = mutate(seeds[rng.next() % seeds.size()], rng);
        auto r = parse_request_head(m);
        if (r) {
            ++accepted;
            // anything accepted must be self-consistent
            CHECK(r->minor_version == 0 || r->minor_version == 1);
            CHECK(!(r->framing == BodyFraming::chunked && r->headers.contains("content-length")));
            (void)normalize_path(r->raw_path.empty() ? "/" : r->raw_path);
            (void)parse_query(r->raw_query);
        }
        (void)normalize_path(mutate("/a/b/../%2e/c%20d", rng));
        (void)parse_query(mutate("a=1&b=%41+c&d", rng));
        auto c = dechunk(mutate(chunk_seeds[rng.next() % chunk_seeds.size()], rng), 64, 1 + rng.next() % 5);
        (void)c;
    }
    std::fputs(std::format("    parser mutation loop: {} iterations x 4 parsers, {} heads accepted\n", kIterations, accepted).c_str(), stderr);
}
