// Ported from tests/unit/test_netguard.py (the fetch half), tests/security/test_findings.py
// (test_safe_fetch_asks_for_uncompressed_bodies, test_knowledge_url_redirect_to_loopback_is_refused),
// tests/security/test_round5_web.py / test_round5_exec.py (own listeners in local mode), tests/unit/test_engines.py
// (allow-list), actions.guarded_request (trusted origin). The fake internet: a FakeResolver plus the loopback
// connection seam; every check of the guard stays in force.
#include <cstdlib>

#include "http/testenv.hpp"
#include <string>
#include <vector>

#include "support.hpp"
#include "test.hpp"

using namespace nt;

namespace {

constexpr std::uint16_t kPort = 18150;          // recorder server
constexpr std::uint16_t kCanaryPort = 18151;    // "own listener"
constexpr std::uint16_t kLocalPort = 18152;     // another local server (allowed in local mode)
constexpr std::uint16_t kClosedPort = 18199;    // nothing listens here

struct Net {
    std::shared_ptr<FakeResolver> dns = std::make_shared<FakeResolver>();
    Recorder rec;
    std::unique_ptr<RawServer> server;
    Seam seam{kPort};
    explicit Net(std::function<std::string(const SeenRequest&)> respond) {
        rec.respond = std::move(respond);
        server = std::make_unique<RawServer>(kPort, rec.handler());
    }
    Client client(Policy p = Policy::public_only()) {
        ClientOptions o;
        o.resolver = dns;
        o.test = seam.seam();
        return Client(std::move(p), std::move(o));
    }
    std::vector<std::pair<std::string, std::uint16_t>> asked() {
        const std::scoped_lock l(*seam.m);
        return *seam.asked;
    }
};

Request get(std::string url) {
    Request r;
    r.url = std::move(url);
    return r;
}

bool has(const astrala::Error& e, std::string_view what) { return e.message.find(what) != std::string::npos; }

}   // namespace

TEST(fetch_pins_the_resolved_address) {
    Net net([](const SeenRequest&) { return http_response(200, {{"Content-Type", "text/plain"}}, "hello"); });
    net.dns->set("example.com", {kPublicV4});
    auto req = get("http://example.com/a/b?q=1&r=%20x");
    req.headers = {{"Accept-Language", "en"}};
    auto r = net.client().fetch(req, Limits{});
    REQUIRE(r.has_value());
    CHECK_EQ(r->url, std::string("http://example.com/a/b?q=1&r=%20x"));
    CHECK_EQ(r->status, 200);
    CHECK_EQ(r->body, std::string("hello"));
    CHECK_EQ(r->header("content-type").value_or(""), std::string("text/plain"));
    CHECK(!r->header("x-astrala-truncated"));
    CHECK_EQ(r->peer, std::string(kPublicV4));
    const auto asked = net.asked();
    REQUIRE(asked.size() == 1);
    CHECK_EQ(asked[0].first, std::string(kPublicV4));   // connects to the checked IP ...
    CHECK_EQ(asked[0].second, std::uint16_t{80});
    const auto sent = net.rec.all();
    REQUIRE(sent.size() == 1);
    CHECK_EQ(sent[0].target, std::string("/a/b?q=1&r=%20x"));
    CHECK_EQ(sent[0].headers.at("host"), std::string("example.com"));   // ... while speaking for the real host
    CHECK_EQ(sent[0].headers.at("accept-language"), std::string("en"));
    CHECK(sent[0].headers.at("user-agent").find("Astrala") != std::string::npos);
    CHECK_EQ(net.dns->seen(), std::vector<std::string>{"example.com"});   // resolved exactly once
}

TEST(fetch_host_header_carries_non_default_port_and_ipv6) {
    Net net([](const SeenRequest&) { return http_response(204, {}, ""); });
    net.dns->set("example.com", {kPublicV6});
    REQUIRE(net.client().fetch(get("http://example.com:8080/"), Limits{}).has_value());
    REQUIRE(net.client().fetch(get("http://8.8.8.8/"), Limits{}).has_value());
    REQUIRE(net.client().fetch(get("http://[2001:4860:4860::8888]/x"), Limits{}).has_value());
    const auto asked = net.asked();
    REQUIRE(asked.size() == 3);
    CHECK_EQ(asked[0].first, std::string(kPublicV6));
    CHECK_EQ(asked[0].second, std::uint16_t{8080});
    const auto sent = net.rec.all();
    CHECK_EQ(sent[0].headers.at("host"), std::string("example.com:8080"));
    CHECK_EQ(sent[1].headers.at("host"), std::string("8.8.8.8"));
    CHECK_EQ(sent[2].headers.at("host"), std::string("[2001:4860:4860::8888]"));
}

TEST(fetch_refuses_before_any_connection) {
    Net net([](const SeenRequest&) { return http_response(200, {}, ""); });
    net.dns->set("example.com", {kPublicV4});
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"ftp://example.com/x", "Only http"}, {"file:///etc/passwd", "Only http"}, {"gopher://example.com", "Only http"},
        {"javascript:alert(1)", "Only http"}, {"//example.com/x", "Only http"}, {"example.com", "Only http"},
        {"http://user:pw@example.com/", "credentials"}, {"http://user@example.com/", "credentials"},
        {"http://example.com@evil.test/", "credentials"}, {"http://example.com:22/", "Port 22"},
        {"http://example.com:6379/", "Port 6379"}, {"https://example.com:9200/", "Port"},
        {"http://127.0.0.1/", "private"}, {"http://127.0.0.1:8080/admin", "private"}, {"http://[::1]/", "private"},
        {"http://169.254.169.254/latest/meta-data/", "private"}, {"http://[::ffff:169.254.169.254]/", "private"},
        {"http://[fd00:ec2::254]/", "private"}, {"http://10.0.0.1/", "private"}, {"http://localhost/", "private"},
        {"http://2130706433/", "Numeric"}, {"http://0x7f000001/", "Numeric"}, {"http://0177.0.0.1/", "Numeric"},
        {"http://127.1/", "Numeric"}, {"http://017700000001/", "Numeric"}, {"http://0/", "Numeric"},
        {"http://exa mple.com/", "not allowed"}, {"http://example.com/\r\nX: y", "not allowed"},
        {"http://example.com\\@127.0.0.1/", "not allowed"}, {"http:///nohost", "no host"}, {"", "missing"},
        {"http://example.com:99999/", "valid URL"}, {"http://[::1/", "valid URL"},
        // IDN and trailing-dot spellings of private hosts
        {"http://１２７.0.0.1/", "Numeric"}, {"http://LOCALHOST./", "private"}, {"http://x.localhost/", "private"},
        {"http://[::ffff:7f00:1]/", "private"}, {"http://[64:ff9b::a9fe:a9fe]/", "private"},
        {"http://[2002:a9fe:a9fe::]/", "private"}, {"http://[fe80::1%25en0]/", "private"}};
    auto client = net.client();
    for (const auto& [url, reason] : cases) {
        auto r = client.fetch(get(url), Limits{});
        REQUIRE(!r.has_value());
        if (!has(r.error(), reason)) std::fputs(std::format("  {} -> {}\n", url, r.error().message).c_str(), stderr);
        CHECK(has(r.error(), reason));
        CHECK_EQ(r.error().code, std::string("blocked"));
    }
    CHECK(net.rec.all().empty());
    CHECK_EQ(net.server->connections(), 0);
}

TEST(fetch_blocks_dns_to_private) {
    Net net([](const SeenRequest&) { return http_response(200, {}, ""); });
    net.dns->set("intranet.attacker.test", {"192.168.1.10"});
    net.dns->set("mixed.attacker.test", {kPublicV4, "127.0.0.1"});
    for (const char* host : {"intranet.attacker.test", "mixed.attacker.test"}) {
        auto r = net.client().fetch(get(std::format("http://{}/", host)), Limits{});
        REQUIRE(!r.has_value());
        CHECK(has(r.error(), "private or reserved"));
    }
    CHECK_EQ(net.server->connections(), 0);
}

TEST(redirect_to_private_or_forbidden_is_blocked) {
    for (const char* location :
         {"http://169.254.169.254/latest/meta-data/iam/", "http://127.0.0.1:8080/api/admin/users", "http://[::1]/",
          "http://[::ffff:10.0.0.1]/", "http://internal.attacker.test/", "//localhost/x", "http://2130706433/",
          "file:///etc/passwd", "ftp://example.com/", "http://example.com:22/", "https://user:pw@example.com/",
          "http://127.0.0.1:8080/api/status", "http://example.com/\x01x"}) {
        Net net([location](const SeenRequest&) { return http_response(302, {{"Location", location}}, ""); });
        net.dns->set("example.com", {kPublicV4});
        net.dns->set("internal.attacker.test", {"10.0.0.7"});
        auto r = net.client().fetch(get("http://example.com/start"), Limits{});
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("blocked"));
        CHECK_EQ(net.rec.all().size(), std::size_t{1});   // only the first, public hop was contacted
    }
}

TEST(redirects_are_followed_and_rechecked) {
    Net net([](const SeenRequest& r) {
        const auto host = r.headers.at("host");
        if (host == "example.com" && r.target == "/start") return http_response(301, {{"Location", "/next"}}, "");
        if (host == "example.com" && r.target == "/next")
            return http_response(307, {{"Location", "http://cdn.example.net:8080/final?x=1"}}, "");
        return http_response(200, {}, "done");
    });
    net.dns->set("example.com", {kPublicV4});
    net.dns->set("cdn.example.net", {"151.101.1.1"});
    auto req = get("http://example.com/start");
    req.headers = {{"Authorization", "Bearer t"}, {"Cookie", "a=b"}};
    auto r = net.client().fetch(req, Limits{});
    REQUIRE(r.has_value());
    CHECK_EQ(r->url, std::string("http://cdn.example.net:8080/final?x=1"));
    CHECK_EQ(r->status, 200);
    CHECK_EQ(r->body, std::string("done"));
    const auto asked = net.asked();
    REQUIRE(asked.size() == 3);
    CHECK_EQ(asked[0].first, std::string(kPublicV4));
    CHECK_EQ(asked[1].first, std::string(kPublicV4));
    CHECK_EQ(asked[2].first, std::string("151.101.1.1"));
    CHECK_EQ(net.dns->seen(), (std::vector<std::string>{"example.com", "example.com", "cdn.example.net"}));
    const auto sent = net.rec.all();
    REQUIRE(sent.size() == 3);
    CHECK(sent[1].headers.contains("authorization"));   // same origin keeps credentials
    CHECK(!sent[2].headers.contains("authorization"));
    CHECK(!sent[2].headers.contains("cookie"));
}

TEST(redirect_limit) {
    Net net([](const SeenRequest&) { return http_response(302, {{"Location", "/again"}}, ""); });
    net.dns->set("example.com", {kPublicV4});
    Limits l;
    l.max_redirects = 3;
    auto r = net.client().fetch(get("http://example.com/"), l);
    REQUIRE(!r.has_value());
    CHECK(has(r.error(), "Too many redirects"));
    CHECK_EQ(net.rec.all().size(), std::size_t{4});
    l.max_redirects = 0;
    r = net.client().fetch(get("http://example.com/"), l);
    REQUIRE(!r.has_value());
    CHECK(has(r.error(), "Too many redirects"));
}

TEST(post_becomes_get_on_303) {
    Net net([](const SeenRequest& r) {
        return r.method == "POST" ? http_response(303, {{"Location", "/result"}}, "") : http_response(200, {}, "ok");
    });
    net.dns->set("example.com", {kPublicV4});
    Request req = get("http://example.com/form");
    req.method = "POST";
    req.body = "a=1";
    req.headers = {{"Content-Type", "application/x-www-form-urlencoded"}};
    auto r = net.client().fetch(req, Limits{});
    REQUIRE(r.has_value());
    const auto sent = net.rec.all();
    REQUIRE(sent.size() == 2);
    CHECK_EQ(sent[0].method, std::string("POST"));
    CHECK_EQ(sent[0].body, std::string("a=1"));
    CHECK_EQ(sent[1].method, std::string("GET"));
    CHECK_EQ(sent[1].body, std::string(""));
    CHECK(!sent[1].headers.contains("content-type"));
}

TEST(post_307_keeps_method_and_body) {
    Net net([](const SeenRequest& r) {
        return r.target == "/a" ? http_response(307, {{"Location", "/b"}}, "") : http_response(200, {}, r.method + ":" + r.body);
    });
    net.dns->set("example.com", {kPublicV4});
    Request req = get("http://example.com/a");
    req.method = "POST";
    req.body = "{\"x\":1}";
    req.headers = {{"Content-Type", "application/json"}};
    auto r = net.client().fetch(req, Limits{});
    REQUIRE(r.has_value());
    CHECK_EQ(r->body, std::string("POST:{\"x\":1}"));
}

TEST(size_cap_while_streaming) {
    auto chunked = [](Conn& c) {
        if (c.read_request().empty()) return;
        if (!c.send("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n")) return;
        const std::string chunk = std::format("{:x}\r\n{}\r\n", 1024, std::string(1024, 'x'));
        for (int i = 0; i < 1000; ++i) {
            if (!c.send(chunk)) return;
        }
        c.send("0\r\n\r\n");
    };
    auto dns = std::make_shared<FakeResolver>();
    dns->set("example.com", {kPublicV4});
    RawServer server(kPort, chunked);
    Seam seam{kPort};
    ClientOptions o;
    o.resolver = dns;
    o.test = seam.seam();
    const Client client(Policy::public_only(), o);
    Limits l;
    l.max_body = 10'000;
    auto r = client.fetch(get("http://example.com/big"), l);
    REQUIRE(r.has_value());
    CHECK_EQ(r->status, 200);
    CHECK_EQ(r->body.size(), std::size_t{10'000});
    CHECK(r->truncated);
    CHECK_EQ(r->header("x-astrala-truncated").value_or(""), std::string("1"));
    l.truncate_oversize = false;
    auto e = client.fetch(get("http://example.com/big"), l);
    REQUIRE(!e.has_value());
    CHECK(has(e.error(), "too large"));
    l.max_body = 5'000'000;
    auto full = client.fetch(get("http://example.com/big"), l);
    REQUIRE(full.has_value());
    CHECK_EQ(full->body.size(), std::size_t{1'024'000});
    CHECK(!full->header("x-astrala-truncated"));
}

TEST(methods_headers_and_head) {
    Net net([](const SeenRequest&) { return http_response(200, {{"X-Thing", "1"}}, "body"); });
    net.dns->set("example.com", {kPublicV4});
    auto client = net.client();
    for (const char* m : {"PUT", "DELETE", "CONNECT", "TRACE"}) {
        Request req = get("http://example.com/");
        req.method = m;
        auto r = client.fetch(req, Limits{});
        REQUIRE(!r.has_value());
        CHECK(has(r.error(), "Method"));
    }
    for (const auto& bad : {std::string("1\r\nHost: evil"), std::string("a\nb"), std::string("a\0b", 3)}) {
        Request req = get("http://example.com/");
        req.headers = {{"X-A", bad}};
        auto r = client.fetch(req, Limits{});
        REQUIRE(!r.has_value());
        CHECK(has(r.error(), "header"));
    }
    CHECK(net.rec.all().empty());
    Request head = get("http://example.com/");
    head.method = "head";
    head.headers = {{"Host", "evil.test"}, {"Connection", "x"}, {"Bad Name", "x"}, {"Accept-Encoding", "gzip, br"}};
    auto r = client.fetch(head, Limits{});
    REQUIRE(r.has_value());
    CHECK(r->body.empty());
    CHECK_EQ(r->header("x-thing").value_or(""), std::string("1"));
    const auto sent = net.rec.all();
    REQUIRE(sent.size() == 1);
    CHECK_EQ(sent[0].method, std::string("HEAD"));
    CHECK_EQ(sent[0].headers.at("host"), std::string("example.com"));   // the caller cannot override Host
    CHECK_EQ(sent[0].headers.at("accept-encoding"), std::string("identity"));   // test_safe_fetch_asks_for_uncompressed_bodies
    CHECK(!sent[0].headers.contains("connection") || sent[0].headers.at("connection") != "x");
}

TEST(network_errors_and_timeouts) {
    auto dns = std::make_shared<FakeResolver>();
    dns->set("example.com", {kPublicV4});
    Seam seam{kClosedPort};
    ClientOptions o;
    o.resolver = dns;
    o.test = seam.seam();
    const Client client(Policy::public_only(), o);
    auto r = client.fetch(get("http://example.com/"), Limits{});
    REQUIRE(!r.has_value());
    CHECK(has(r.error(), "could not be reached"));
    CHECK_EQ(r.error().code, std::string("io"));
    dns->delay = 5000ms;
    Limits l;
    l.total_timeout = 50ms;
    const auto t0 = std::chrono::steady_clock::now();
    r = client.fetch(get("http://example.com/"), l);
    REQUIRE(!r.has_value());
    CHECK(has(r.error(), "timed out"));
    CHECK(std::chrono::steady_clock::now() - t0 < 1s);
}

TEST(tries_up_to_three_addresses) {
    Net net([](const SeenRequest&) { return http_response(200, {}, "third"); });
    net.dns->set("example.com", {"1.1.1.1", "1.0.0.1", kPublicV4, "8.8.8.8"});
    auto o = ClientOptions{};
    o.resolver = net.dns;
    auto asked = std::make_shared<std::vector<std::string>>();
    o.test.connect_override = [asked](const IpAddress& ip, std::uint16_t) -> std::optional<Endpoint> {
        asked->push_back(ip.to_string());
        const bool good = ip.to_string() == kPublicV4;
        return Endpoint{*parse_ip("127.0.0.1"), good ? kPort : kClosedPort};
    };
    const Client client(Policy::public_only(), o);
    auto r = client.fetch(get("http://example.com/"), Limits{});
    REQUIRE(r.has_value());
    CHECK_EQ(r->body, std::string("third"));
    CHECK_EQ(*asked, (std::vector<std::string>{"1.1.1.1", "1.0.0.1", kPublicV4}));
}

TEST(environment_proxies_are_ignored) {
    ::setenv("HTTP_PROXY", "http://127.0.0.1:1", 1);
    ::setenv("http_proxy", "http://127.0.0.1:1", 1);
    ::setenv("HTTPS_PROXY", "http://127.0.0.1:1", 1);
    ::setenv("ALL_PROXY", "http://127.0.0.1:1", 1);
    Net net([](const SeenRequest&) { return http_response(200, {}, "direct"); });
    net.dns->set("example.com", {kPublicV4});
    auto r = net.client().fetch(get("http://example.com/"), Limits{});
    ::unsetenv("HTTP_PROXY");
    ::unsetenv("http_proxy");
    ::unsetenv("HTTPS_PROXY");
    ::unsetenv("ALL_PROXY");
    REQUIRE(r.has_value());
    CHECK_EQ(r->body, std::string("direct"));
    { const auto a = net.asked(); REQUIRE(!a.empty()); CHECK_EQ(a[0].first, std::string(kPublicV4)); }
}

TEST(rebinding_cannot_swap_the_address) {
    // The name answers public first and loopback afterwards: the one checked answer is the one connected to.
    {
    Net net([](const SeenRequest&) { return http_response(200, {}, "pinned"); });
    net.dns->table["rebind.attacker.test"] = {{kPublicV4}, {"127.0.0.1"}};
    auto r = net.client().fetch(get("http://rebind.attacker.test/"), Limits{});
    REQUIRE(r.has_value());
    CHECK_EQ(r->peer, std::string(kPublicV4));
    CHECK_EQ(net.dns->seen().size(), std::size_t{1});
    CHECK_EQ(net.asked().size(), std::size_t{1});
    { const auto a = net.asked(); REQUIRE(!a.empty()); CHECK_EQ(a[0].first, std::string(kPublicV4)); }
    }
    // On a redirect back to the same name the second (private) answer is checked and refused.
    Net net2([](const SeenRequest& q) {
        return q.target == "/" ? http_response(302, {{"Location", "/again"}}, "") : http_response(200, {}, "leak");
    });
    net2.dns->table["rebind.attacker.test"] = {{kPublicV4}, {"127.0.0.1"}};
    auto r2 = net2.client().fetch(get("http://rebind.attacker.test/"), Limits{});
    REQUIRE(!r2.has_value());
    CHECK(has(r2.error(), "private or reserved"));
    CHECK_EQ(net2.rec.all().size(), std::size_t{1});
}

TEST(test_seam_must_stay_on_loopback) {
    auto dns = std::make_shared<FakeResolver>();
    dns->set("example.com", {kPublicV4});
    ClientOptions o;
    o.resolver = dns;
    o.test.connect_override = [](const IpAddress&, std::uint16_t) -> std::optional<Endpoint> {
        return Endpoint{*parse_ip("10.0.0.1"), 80};
    };
    auto r = Client(Policy::public_only(), o).fetch(get("http://example.com/"), Limits{});
    REQUIRE(!r.has_value());
    CHECK(has(r.error(), "loopback"));
}

TEST(trusted_origin_and_allow_list) {
    Recorder rec;
    rec.respond = [](const SeenRequest&) { return http_response(200, {}, "model server"); };
    RawServer local(kLocalPort, rec.handler());
    Policy p = Policy::public_only();
    p.allowed_ports.push_back(kLocalPort);
    p.trusted_origins.push_back(*parse_origin(std::format("http://127.0.0.1:{}", kLocalPort)));
    const Client client(p);
    auto r = client.fetch(get(std::format("http://127.0.0.1:{}/v1/models", kLocalPort)), Limits{});
    REQUIRE(r.has_value());
    CHECK_EQ(r->body, std::string("model server"));
    auto other = client.fetch(get("http://127.0.0.1:8080/"), Limits{});   // another origin on the same host
    REQUIRE(!other.has_value());
    CHECK(has(other.error(), "private"));
    // engines.check_url style allow-list
    auto dns = std::make_shared<FakeResolver>();
    dns->set("pypi.org", {kPublicV4});
    dns->set("evil.example", {kPublicV4});
    Policy allow = Policy::public_only();
    allow.allowed_hosts = {"pypi.org"};
    ClientOptions o;
    o.resolver = dns;
    o.test = Seam{kLocalPort}.seam();
    const Client c2(allow, o);
    CHECK(c2.fetch(get("http://PYPI.org/simple/"), Limits{}).has_value());
    auto refused = c2.fetch(get("http://evil.example/"), Limits{});
    REQUIRE(!refused.has_value());
    CHECK(has(refused.error(), "allow-list"));
    // ".suffix" entries allow subdomains only (Hugging Face's file servers, us.aws.cdn.hf.co): not the bare name, not a
    // name that merely ends in the same letters, not an empty label.
    for (const char* n : {"us.aws.cdn.hf.co", "cdn.hf.co", "hf.co", "evilhf.co", "hf.co.evil.example", "x..hf.co"}) dns->set(n, {kPublicV4});
    Policy sub = Policy::public_only();
    sub.allowed_hosts = {".hf.co"};
    const Client c3(sub, o);
    CHECK(c3.fetch(get("http://us.aws.cdn.hf.co/f"), Limits{}).has_value());
    CHECK(c3.fetch(get("http://CDN.HF.co/f"), Limits{}).has_value());
    for (const char* bad : {"http://hf.co/f", "http://evilhf.co/f", "http://hf.co.evil.example/f", "http://x..hf.co/f"}) {
        auto no = c3.fetch(get(bad), Limits{});
        if (no.has_value()) std::fprintf(stderr, "allowed: %s\n", bad);
        CHECK(!no.has_value());
    }
    auto bare = c3.fetch(get("http://evilhf.co/f"), Limits{});
    REQUIRE(!bare.has_value());
    CHECK(has(bare.error(), "allow-list"));
}

TEST(local_mode_reaches_private_but_never_own_listeners) {
    Recorder canary;
    canary.respond = [](const SeenRequest&) { return http_response(200, {}, "SECRET chats"); };
    RawServer own(kCanaryPort, canary.handler());
    Recorder other;
    other.respond = [](const SeenRequest& r) {
        if (r.target == "/hop") return http_response(302, {{"Location", std::format("http://localhost:{}/api/chats", kCanaryPort)}}, "");
        return http_response(200, {}, "dev server");
    };
    RawServer local(kLocalPort, other.handler());
    OwnListeners listeners;
    listeners.add("127.0.0.1", kCanaryPort);
    Policy p = Policy::local_owner();
    p.listeners = &listeners;
    const Client client(p);
    for (const auto& host : {std::string("127.0.0.1"), std::string("localhost"), std::string("[::1]"), std::string("0.0.0.0"),
                             std::string("2130706433"), std::string("127.1"), std::string("[::ffff:127.0.0.1]")}) {
        auto r = client.fetch(get(std::format("http://{}:{}/api/chats", host, kCanaryPort)), Limits{});
        REQUIRE(!r.has_value());
        if (!has(r.error(), "own interface")) std::fputs(std::format("  {} -> {}\n", host, r.error().message).c_str(), stderr);
        CHECK(has(r.error(), "own interface"));
    }
    auto ok = client.fetch(get(std::format("http://127.0.0.1:{}/", kLocalPort)), Limits{});   // another local service
    REQUIRE(ok.has_value());
    CHECK_EQ(ok->body, std::string("dev server"));
    auto ok2 = client.fetch(get(std::format("http://localhost:{}/", kLocalPort)), Limits{});
    REQUIRE(ok2.has_value());
    auto hop = client.fetch(get(std::format("http://127.0.0.1:{}/hop", kLocalPort)), Limits{});   // redirect into the app
    REQUIRE(!hop.has_value());
    CHECK(has(hop.error(), "own interface"));
    CHECK(canary.all().empty());
    CHECK_EQ(own.connections(), 0);
    // Link-local stays refused when the policy says so (browser rule), and server mode refuses the app too.
    Policy browser = Policy::local_owner();
    browser.refuse_link_local = true;
    auto ll = Client(browser).fetch(get("http://169.254.169.254/latest/meta-data/"), Limits{});
    REQUIRE(!ll.has_value());
    CHECK(has(ll.error(), "Link-local"));
    auto server_mode = Client(Policy::public_only()).fetch(get(std::format("http://127.0.0.1:{}/api/chats", kCanaryPort)), Limits{});
    REQUIRE(!server_mode.has_value());
}
