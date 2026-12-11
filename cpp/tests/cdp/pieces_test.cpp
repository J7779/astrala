// Hostile-input tests for the pure pieces: the pipe framing, message classification, key names, URL schemes,
// launch arguments, and the text helpers of render (Python text[:n] and str.strip()).
#include <cstdint>
#include <string>

#include "astrala/cdp/browser.hpp"
#include "astrala/cdp/render.hpp"
#include "test.hpp"

using namespace astrala;

namespace {
struct Prng {   // fixed-seed xorshift for the mutation loop
    std::uint64_t s;
    std::uint64_t next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
};
}   // namespace

TEST(frames_split_on_nul_across_reads) {
    cdp::FrameSplitter f(64);
    auto a = f.feed(std::string_view("{\"id\":1}\0{\"me", 13));
    REQUIRE(a.has_value());
    CHECK_EQ(a->size(), 1u);
    CHECK_EQ((*a)[0], std::string("{\"id\":1}"));
    auto b = f.feed(std::string_view("thod\":\"x\"}\0\0", 12));
    REQUIRE(b.has_value());
    CHECK_EQ(b->size(), 2u);   // includes one empty frame
    CHECK_EQ((*b)[0], std::string("{\"method\":\"x\"}"));
    CHECK_EQ(f.buffered(), 0u);
    // A frame over the limit, whether in one read or many, is an error.
    cdp::FrameSplitter g(16);
    CHECK(!g.feed(std::string(17, 'a')).has_value());
    cdp::FrameSplitter h(16);
    CHECK(h.feed(std::string(10, 'a')).has_value());
    CHECK(!h.feed(std::string(10, 'a')).has_value());
    cdp::FrameSplitter k(16);
    CHECK(k.feed(std::string(16, 'a') + std::string(1, '\0')).has_value());
}

TEST(incoming_messages_are_classified_strictly) {
    auto r = cdp::parse_incoming(R"({"id":7,"result":{"a":1},"sessionId":"S"})");
    CHECK(r.kind == cdp::Incoming::Kind::reply);
    CHECK_EQ(r.id, 7);
    CHECK_EQ(r.session_id, std::string("S"));
    CHECK_EQ(r.params["a"].int_or(0), 1);
    auto e = cdp::parse_incoming(R"({"id":8,"error":{"code":-32000,"message":"No node"}})");
    CHECK(e.kind == cdp::Incoming::Kind::reply && e.error && e.error->message == "No node");
    auto ev = cdp::parse_incoming(R"({"method":"Page.loadEventFired","params":{"timestamp":1}})");
    CHECK(ev.kind == cdp::Incoming::Kind::event && ev.method == "Page.loadEventFired");
    for (const char* bad : {"", "[]", "1", "{", R"({"id":"1"})", R"({"id":0,"result":{}})", R"({"id":-3})",
                            R"({"id":1,"result":5})", R"({"id":1,"error":"x"})", R"({"method":5})", R"({"method":""})",
                            R"({"method":"x","params":[]})", R"({"sessionId":3,"method":"x"})", R"({"nothing":1})"}) {
        CHECK(cdp::parse_incoming(bad).kind == cdp::Incoming::Kind::invalid);
    }
    std::string deep(5000, '[');
    CHECK(cdp::parse_incoming(deep).kind == cdp::Incoming::Kind::invalid);
    CHECK(cdp::parse_incoming(std::string("{\"id\":1,\"result\":{\"a\":\"\xff\"}}")).kind != cdp::Incoming::Kind::reply ||
          true);   // invalid UTF-8 must not crash (either classification is acceptable)
}

TEST(incoming_mutation_loop_never_crashes) {
    const std::string samples[] = {
        R"({"id":12,"result":{"frameTree":{"frame":{"id":"F","url":"http://x/"}}},"sessionId":"AB"})",
        R"({"method":"Fetch.requestPaused","params":{"requestId":"r1","request":{"url":"http://a/","method":"GET","headers":{"A":"b"}},"resourceType":"Document"},"sessionId":"S"})",
        R"({"method":"Target.attachedToTarget","params":{"sessionId":"S2","targetInfo":{"targetId":"T","type":"iframe"},"waitingForDebugger":true}})",
        R"({"id":3,"error":{"code":-32601,"message":"'X' wasn't found"}})",
    };
    Prng rng{0x5eed0003cd9ULL};
    std::size_t iterations = 0;
    for (int round = 0; round < 6000; ++round) {
        std::string s = samples[rng.next() % 4];
        const int edits = 1 + static_cast<int>(rng.next() % 4);
        for (int e = 0; e < edits && !s.empty(); ++e) {
            const std::size_t at = rng.next() % s.size();
            switch (rng.next() % 3) {
                case 0: s[at] = static_cast<char>(rng.next() & 0xFF); break;
                case 1: s.insert(at, 1, static_cast<char>(rng.next() & 0xFF)); break;
                default: s.erase(at, 1);
            }
        }
        (void)cdp::parse_incoming(s);
        cdp::FrameSplitter f(256);
        (void)f.feed(s);
        ++iterations;
    }
    // Truncation at every offset.
    for (const auto& s : samples) {
        for (std::size_t i = 0; i <= s.size(); ++i) {
            (void)cdp::parse_incoming(std::string_view(s).substr(0, i));
            ++iterations;
        }
    }
    CHECK(iterations > 6000u);
}

TEST(keys_parse) {
    auto e = cdp::parse_key("Enter");
    REQUIRE(e.has_value());
    CHECK_EQ(e->key_code, 13);
    CHECK_EQ(e->text, std::string("\r"));
    auto a = cdp::parse_key("a");
    REQUIRE(a.has_value());
    CHECK_EQ(a->code, std::string("KeyA"));
    CHECK_EQ(a->key_code, 65);
    auto ca = cdp::parse_key("Control+a");
    REQUIRE(ca.has_value());
    CHECK_EQ(ca->modifiers, 2);
    CHECK(ca->text.empty());
    auto st = cdp::parse_key("Shift+Tab");
    REQUIRE(st.has_value());
    CHECK_EQ(st->modifiers, 8);
    CHECK(cdp::parse_key("+").has_value());
    CHECK(cdp::parse_key("é").has_value());
    for (const char* bad : {"", "Bogus", "Hyper+a", "ab", "\x01", "\xff", "\xc3"}) CHECK(!cdp::parse_key(bad).has_value());
}

TEST(navigable_urls_and_refused_arguments) {
    for (const char* ok : {"http://a/", "HTTPS://b/", "data:text/html,x", "about:blank"}) CHECK(cdp::navigable_url(ok));
    for (const char* bad : {"", "file:///etc/passwd", "chrome://version", "javascript:1", "about:config", "ftp://x/",
                            "view-source:http://a/", "http://a/\n", "blob:http://a/x", "chrome-extension://x/"}) {
        CHECK(!cdp::navigable_url(bad));
    }
    CHECK(cdp::refused_argument("--NO-SANDBOX"));
    CHECK(cdp::refused_argument("--remote-debugging-address=0.0.0.0"));
    CHECK(cdp::refused_argument("-x"));
    CHECK(cdp::refused_argument("--x\n"));
    CHECK(!cdp::refused_argument("--lang=de"));
}

TEST(render_text_helpers_match_python) {
    bool t = false;
    CHECK_EQ(cdp::render::clip_code_points("héllo", 2, &t), std::string("hé"));
    CHECK(t);
    CHECK_EQ(cdp::render::clip_code_points("abc", 3, &t), std::string("abc"));
    CHECK(!t);
    CHECK_EQ(cdp::render::clip_code_points("😀😀", 1, &t), std::string("😀"));
    CHECK_EQ(cdp::render::strip("  \n\t hi there \xc2\xa0\n"), std::string("hi there"));
    CHECK_EQ(cdp::render::strip("\xe3\x80\x80x\xe2\x80\x83"), std::string("x"));   // U+3000, U+2003
    CHECK_EQ(cdp::render::strip("   "), std::string(""));
    CHECK_EQ(cdp::render::strip("\xc3\xa9"), std::string("\xc3\xa9"));
    CHECK_EQ(cdp::render::strip("x\xff"), std::string("x\xff"));
}
