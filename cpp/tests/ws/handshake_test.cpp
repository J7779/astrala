// Handshake tests: RFC 6455 section 1.3 / 4 examples, RFC 4648 base64 vectors, Origin policy, client request and
// response verification, hostile response heads.
#include <string>
#include <vector>

#include "astrala/ws/handshake.hpp"
#include "test.hpp"
#include "test_streams.hpp"

using namespace astrala;
using namespace astrala::ws;

namespace {

std::vector<Header> rfc_request() {
    return {{"Host", "server.example.com"},
            {"Upgrade", "websocket"},
            {"Connection", "Upgrade"},
            {"Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ=="},
            {"Origin", "http://example.com"},
            {"Sec-WebSocket-Protocol", "chat, superchat"},
            {"Sec-WebSocket-Version", "13"}};
}

std::vector<Header> with(std::vector<Header> h, std::string_view name, std::string value) {
    for (auto& x : h)
        if (x.name == name) {
            x.value = std::move(value);
            return h;
        }
    h.push_back({std::string(name), std::move(value)});
    return h;
}

std::vector<Header> without(std::vector<Header> h, std::string_view name) {
    std::erase_if(h, [&](const Header& x) { return x.name == name; });
    return h;
}

int status_of(const Result<Accepted>& r) { return r ? 101 : r.error().status; }

}   // namespace

TEST(rfc6455_accept_value) {
    CHECK_EQ(compute_accept("dGhlIHNhbXBsZSBub25jZQ=="), std::string("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
}

TEST(rfc4648_base64_vectors) {
    const std::vector<std::pair<std::string, std::string>> v = {
        {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"}, {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"}};
    for (const auto& [plain, enc] : v) {
        CHECK_EQ(base64_encode(as_bytes(plain)), enc);
        auto d = base64_decode(enc);
        REQUIRE(d.has_value());
        CHECK_EQ(testing::str(*d), plain);
    }
    for (std::string_view bad : {"Zg=", "Zg", "Z===", "Zm9v=Zg=", "Zh==", "Zm9=", "Zm 9", "Zm9\n", "Zm-v", "=Zm9"})
        CHECK(!base64_decode(bad).has_value());
}

TEST(rfc6455_server_handshake_example) {
    ServerPolicy policy;
    policy.allowed_origins = {"http://example.com"};
    policy.subprotocols = {"chat"};
    auto r = accept_upgrade("GET", rfc_request(), policy);
    REQUIRE(r.has_value());
    CHECK_EQ(r->accept, std::string("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
    CHECK_EQ(r->subprotocol, std::string("chat"));
    CHECK_EQ(r->response, std::string("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                      "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\nSec-WebSocket-Protocol: chat\r\n\r\n"));
    policy.subprotocols = {"superchat", "chat"};
    auto super = accept_upgrade("GET", rfc_request(), policy);
    REQUIRE(super.has_value());
    CHECK_EQ(super->subprotocol, std::string("superchat"));
    policy.subprotocols = {"other"};
    auto none = accept_upgrade("GET", rfc_request(), policy);
    REQUIRE(none.has_value());
    CHECK(none->subprotocol.empty());
    CHECK(none->response.find("Sec-WebSocket-Protocol") == std::string::npos);
}

TEST(origin_check_refuses_cross_origin_by_default) {
    const ServerPolicy def;
    CHECK_EQ(status_of(accept_upgrade("GET", rfc_request(), def)), 403);   // example.com vs server.example.com
    auto same = with(with(rfc_request(), "Host", "localhost:8080"), "Origin", "http://localhost:8080");
    CHECK_EQ(status_of(accept_upgrade("GET", same, def)), 101);
    CHECK_EQ(status_of(accept_upgrade("GET", with(same, "Origin", "http://LOCALHOST:8080"), def)), 101);
    CHECK_EQ(status_of(accept_upgrade("GET", with(same, "Origin", "http://localhost:8081"), def)), 403);
    CHECK_EQ(status_of(accept_upgrade("GET", with(same, "Origin", "null"), def)), 403);
    CHECK_EQ(status_of(accept_upgrade("GET", with(same, "Origin", "http://localhost:8080.evil.com"), def)), 403);
    CHECK_EQ(status_of(accept_upgrade("GET", with(same, "Origin", "file://localhost:8080"), def)), 403);
    CHECK_EQ(status_of(accept_upgrade("GET", with(same, "Origin", "http://user@localhost:8080"), def)), 403);
    // default ports
    auto plain = with(with(rfc_request(), "Host", "astrala.example"), "Origin", "https://astrala.example");
    CHECK_EQ(status_of(accept_upgrade("GET", plain, def)), 101);
    CHECK_EQ(status_of(accept_upgrade("GET", with(plain, "Host", "astrala.example:443"), def)), 101);
    CHECK_EQ(status_of(accept_upgrade("GET", with(plain, "Host", "astrala.example:80"), def)), 403);
    // no Origin (not a browser)
    CHECK_EQ(status_of(accept_upgrade("GET", without(same, "Origin"), def)), 101);
    ServerPolicy strict;
    strict.allow_missing_origin = false;
    CHECK_EQ(status_of(accept_upgrade("GET", without(same, "Origin"), strict)), 403);
    strict.allow_same_origin = false;
    CHECK_EQ(status_of(accept_upgrade("GET", same, strict)), 403);
    // two Origin headers
    auto two = same;
    two.push_back({"Origin", "http://localhost:8080"});
    CHECK_EQ(status_of(accept_upgrade("GET", two, def)), 403);
    // the hook replaces the defaults
    ServerPolicy hook;
    hook.origin_check = [](std::string_view origin, std::string_view host) { return origin == "app://x" && host == "server.example.com"; };
    CHECK_EQ(status_of(accept_upgrade("GET", with(rfc_request(), "Origin", "app://x"), hook)), 101);
    CHECK_EQ(status_of(accept_upgrade("GET", rfc_request(), hook)), 403);
}

TEST(upgrade_request_validation) {
    ServerPolicy p;
    p.allowed_origins = {"http://example.com"};
    CHECK_EQ(status_of(accept_upgrade("POST", rfc_request(), p)), 405);
    CHECK_EQ(status_of(accept_upgrade("get", rfc_request(), p)), 405);
    CHECK_EQ(status_of(accept_upgrade("GET", without(rfc_request(), "Upgrade"), p)), 400);
    CHECK_EQ(status_of(accept_upgrade("GET", with(rfc_request(), "Upgrade", "h2c"), p)), 400);
    CHECK_EQ(status_of(accept_upgrade("GET", with(rfc_request(), "Upgrade", "WebSocket"), p)), 101);
    CHECK_EQ(status_of(accept_upgrade("GET", without(rfc_request(), "Connection"), p)), 400);
    CHECK_EQ(status_of(accept_upgrade("GET", with(rfc_request(), "Connection", "keep-alive, Upgrade"), p)), 101);
    CHECK_EQ(status_of(accept_upgrade("GET", with(rfc_request(), "Connection", "keep-alive"), p)), 400);
    CHECK_EQ(status_of(accept_upgrade("GET", without(rfc_request(), "Host"), p)), 400);
    auto two_hosts = rfc_request();
    two_hosts.push_back({"Host", "other"});
    CHECK_EQ(status_of(accept_upgrade("GET", two_hosts, p)), 400);
    auto v8 = accept_upgrade("GET", with(rfc_request(), "Sec-WebSocket-Version", "8"), p);
    CHECK_EQ(status_of(v8), 426);
    CHECK(refusal_response(v8.error()).find("Sec-WebSocket-Version: 13\r\n") != std::string::npos);
    CHECK(refusal_response(v8.error()).starts_with("HTTP/1.1 426 Upgrade Required\r\n"));
    CHECK_EQ(status_of(accept_upgrade("GET", without(rfc_request(), "Sec-WebSocket-Version"), p)), 426);
    CHECK_EQ(status_of(accept_upgrade("GET", with(rfc_request(), "Sec-WebSocket-Version", "13, 8"), p)), 426);
    for (std::string bad_key : {"", "dGhlIHNhbXBsZSBub25jZQ=", "dGhlIHNhbXBsZSBub25jZQ===", "dGhlIHNhbXBsZSBub25jZ!==",
                                "AAAAAAAAAAAAAAAAAAAAAAAA", "dGhlIHNhbXBsZSBub25jZR=="})
        CHECK_EQ(status_of(accept_upgrade("GET", with(rfc_request(), "Sec-WebSocket-Key", bad_key), p)), 400);
    auto two_keys = rfc_request();
    two_keys.push_back({"sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ=="});
    CHECK_EQ(status_of(accept_upgrade("GET", two_keys, p)), 400);
    CHECK(refusal_response(Error{"forbidden", "x", 403}).starts_with("HTTP/1.1 403 Forbidden\r\n"));
    // header names are case-insensitive
    std::vector<Header> lower;
    for (auto h : rfc_request()) {
        for (char& c : h.name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        lower.push_back(h);
    }
    CHECK_EQ(status_of(accept_upgrade("GET", lower, p)), 101);
}

TEST(url_parsing) {
    auto u = parse_url("ws://127.0.0.1:9222/devtools/browser/abc?x=1");
    REQUIRE(u.has_value());
    CHECK(!u->secure);
    CHECK_EQ(u->host, std::string("127.0.0.1"));
    CHECK_EQ(u->port, std::uint16_t{9222});
    CHECK_EQ(u->target, std::string("/devtools/browser/abc?x=1"));
    CHECK_EQ(u->host_header, std::string("127.0.0.1:9222"));
    auto s = parse_url("WSS://Example.COM");
    REQUIRE(s.has_value());
    CHECK(s->secure);
    CHECK_EQ(s->port, std::uint16_t{443});
    CHECK_EQ(s->target, std::string("/"));
    CHECK_EQ(s->host_header, std::string("example.com"));
    auto v6 = parse_url("ws://[::1]:8080?q");
    REQUIRE(v6.has_value());
    CHECK_EQ(v6->host, std::string("::1"));
    CHECK_EQ(v6->host_header, std::string("[::1]:8080"));
    CHECK_EQ(v6->target, std::string("/?q"));
    auto v6b = parse_url("ws://[::1]");
    REQUIRE(v6b.has_value());
    CHECK_EQ(v6b->host_header, std::string("[::1]"));
    for (std::string_view bad : {"http://x/", "ws:/x", "ws://", "ws://:80/", "ws://x:0/", "ws://x:65536/", "ws://x:/",
                                 "ws://x:8a/", "ws://u@x/", "ws://x/#f", "ws://x/a b", "ws://x/\r\nHost: y", "ws://[::1/",
                                 "ws://[zz]/", "ws://x%41/", "ws://h\xc3\xa9/"})
        CHECK(!parse_url(bad).has_value());
}

TEST(client_request_and_response_verification) {
    auto url = parse_url("ws://127.0.0.1:18200/chat");
    REQUIRE(url.has_value());
    const std::vector<Header> extra = {{"Origin", "http://127.0.0.1:18200"}};
    const std::vector<std::string> protos = {"chat", "superchat"};
    auto hs = build_client_request(*url, extra, protos);
    REQUIRE(hs.has_value());
    CHECK(hs->request.starts_with("GET /chat HTTP/1.1\r\nHost: 127.0.0.1:18200\r\n"));
    CHECK(hs->request.find("Sec-WebSocket-Protocol: chat, superchat\r\n") != std::string::npos);
    CHECK(hs->request.find("Origin: http://127.0.0.1:18200\r\n") != std::string::npos);
    CHECK(hs->request.ends_with("\r\n\r\n"));
    CHECK_EQ(hs->key.size(), kKeyBase64Length);
    CHECK_EQ(base64_decode(hs->key)->size(), kKeyBytes);
    CHECK(build_client_request(*url, extra)->key != hs->key);

    // the server side accepts what the client built
    std::vector<Header> req_headers;
    {
        std::string_view rest = hs->request;
        rest.remove_prefix(rest.find("\r\n") + 2);
        while (rest.find("\r\n") != 0) {
            const auto line = rest.substr(0, rest.find("\r\n"));
            const auto colon = line.find(':');
            req_headers.push_back({std::string(line.substr(0, colon)), std::string(line.substr(colon + 2))});
            rest.remove_prefix(line.size() + 2);
        }
    }
    ServerPolicy sp;
    sp.subprotocols = {"superchat"};
    auto acc = accept_upgrade("GET", req_headers, sp);
    REQUIRE(acc.has_value());
    auto head = parse_response_head(acc->response);
    REQUIRE(head.has_value());
    CHECK_EQ(head->status, 101);
    auto sel = verify_response(*head, *hs);
    REQUIRE(sel.has_value());
    CHECK_EQ(*sel, std::string("superchat"));

    auto bad = *head;
    for (auto& h : bad.headers)
        if (h.name == "Sec-WebSocket-Accept") h.value = compute_accept("dGhlIHNhbXBsZSBub25jZQ==");
    CHECK(!verify_response(bad, *hs).has_value());
    auto ext = *head;
    ext.headers.push_back({"Sec-WebSocket-Extensions", "permessage-deflate"});
    CHECK(!verify_response(ext, *hs).has_value());
    auto proto = *head;
    for (auto& h : proto.headers)
        if (h.name == "Sec-WebSocket-Protocol") h.value = "unoffered";
    CHECK(!verify_response(proto, *hs).has_value());
    auto st = *head;
    st.status = 200;
    CHECK(!verify_response(st, *hs).has_value());
    auto noup = *head;
    std::erase_if(noup.headers, [](const Header& h) { return h.name == "Upgrade"; });
    CHECK(!verify_response(noup, *hs).has_value());

    // reserved / injected extra headers are refused
    CHECK(!build_client_request(*url, std::vector<Header>{{"Host", "evil"}}).has_value());
    CHECK(!build_client_request(*url, std::vector<Header>{{"Sec-WebSocket-Extensions", "x"}}).has_value());
    CHECK(!build_client_request(*url, std::vector<Header>{{"X-A", "1\r\nHost: evil"}}).has_value());
    CHECK(!build_client_request(*url, std::vector<Header>{{"X A", "1"}}).has_value());
    CHECK(!build_client_request(*url, {}, std::vector<std::string>{"bad proto"}).has_value());
}

TEST(response_head_hostile) {
    const std::string good = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
    CHECK(parse_response_head(good).has_value());
    for (std::size_t k = 0; k < good.size(); ++k) CHECK(!parse_response_head(good.substr(0, k)).has_value());
    CHECK(!parse_response_head("HTTP/1.0 101 X\r\n\r\n").has_value());
    CHECK(!parse_response_head("HTTP/1.1 1x1 X\r\n\r\n").has_value());
    CHECK(!parse_response_head("HTTP/1.1 101 X\r\nNoColon\r\n\r\n").has_value());
    CHECK(!parse_response_head("HTTP/1.1 101 X\r\nBad Name: v\r\n\r\n").has_value());
    CHECK(!parse_response_head(std::string("HTTP/1.1 101 X\r\nA: \0b\r\n\r\n", 26)).has_value());
    std::string many = "HTTP/1.1 101 X\r\n";
    for (int i = 0; i < 100; ++i) many += "A: b\r\n";
    CHECK(!parse_response_head(many + "\r\n").has_value());
    CHECK(!parse_response_head("HTTP/1.1 101 X\r\nA: " + std::string(kMaxResponseHead, 'x') + "\r\n\r\n").has_value());
    // mutation loop
    std::uint64_t s = 12345;
    for (int i = 0; i < 3000; ++i) {
        std::string m = good;
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        m[(s >> 33) % m.size()] = static_cast<char>(s >> 56);
        if (auto r = parse_response_head(m); r) CHECK(r->status >= 0 && r->status <= 999);
    }
}
