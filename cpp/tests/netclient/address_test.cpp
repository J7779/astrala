// Ported from tests/unit/test_netguard.py (addresses, resolution) and tests/security/test_round5_web.py (WEB5-1:
// own listeners), plus IDNA (RFC 3492 vectors, Python "idna" codec outputs), urljoin (RFC 3986 5.4 examples as
// Python resolves them) and the URL checks of test_fetch_refuses_before_any_connection.
#include <string>
#include <vector>

#include "support.hpp"
#include "test.hpp"

using namespace nt;

TEST(public_addresses) {
    for (const char* ip : {"8.8.8.8", "1.1.1.1", kPublicV4, "172.15.255.255", "172.32.0.1", "100.63.255.255", "100.128.0.1",
                           "169.253.1.1", "2001:4860:4860::8888", kPublicV6, "::ffff:8.8.8.8", "64:ff9b::808:808"}) {
        if (!is_public_ip(std::string_view(ip))) std::fputs(std::format("  not public: {}\n", ip).c_str(), stderr);
        CHECK(is_public_ip(std::string_view(ip)));
    }
}

TEST(non_public_addresses) {
    const std::vector<std::string> cases = {
        "127.0.0.1", "127.255.255.254", "10.0.0.1", "10.255.255.255", "172.16.0.1", "172.31.255.255", "192.168.0.1",
        "169.254.169.254", "169.254.0.1", "100.64.0.1", "100.127.255.255", "0.0.0.0", "0.1.2.3", "255.255.255.255",
        "240.0.0.1", "224.0.0.1", "239.255.255.250", "192.0.2.1", "198.51.100.1", "203.0.113.1", "198.18.0.1",
        "192.0.0.1", "::1", "::", "fe80::1", "fc00::1", "fd00:ec2::254", "fd12:3456::1", "ff02::1", "2001:db8::1",
        "fec0::1", "::ffff:127.0.0.1", "::ffff:10.0.0.1", "::ffff:169.254.169.254", "::ffff:192.168.1.1",
        "::ffff:0.0.0.0", "::ffff:100.64.0.1", "::ffff:7f00:1", "::127.0.0.1", "64:ff9b::7f00:1", "64:ff9b::a9fe:a9fe",
        "2002:7f00:1::", "2002:a00:1::1", "2002:c0a8:101::", "2001::1", "", "not-an-ip", "1.2.3", "1.2.3.4.5",
        "0x7f.0.0.1", "0177.0.0.1", "2130706433", "127.1", "[::1", "1.2.3.4/8",
        // more spellings and ranges from the table
        "3fff::1", "5f00::1", "100::1", "64:ff9b:1::1", "192.88.99.1", "198.19.255.255", "::ffff:0:0:1", "01.2.3.4",
        "1.2.3.04", "256.1.1.1", "::1::", ":::", "1:2:3:4:5:6:7:8:9", "12345::", "::g", "1.2.3.4.%en0"};
    for (const auto& ip : cases) {
        if (is_public_ip(std::string_view(ip))) std::fputs(std::format("  public?: {}\n", ip).c_str(), stderr);
        CHECK(!is_public_ip(std::string_view(ip)));
    }
}

TEST(is_public_ip_brackets_and_zone) {
    CHECK(is_public_ip(std::string_view("[2001:4860:4860::8888]")));
    CHECK(!is_public_ip(std::string_view("[::1]")));
    CHECK(!is_public_ip(std::string_view("fe80::1%en0")));
    CHECK(is_public_ip(std::string_view(" 8.8.8.8 ")));
    CHECK(is_public_ip(std::string_view("1.2.3.4%en0")));   // Python drops the zone before parsing
}

TEST(classification_table) {
    auto cls = [](const char* s) { return class_name(classify(*parse_ip(s))); };
    CHECK_EQ(cls("169.254.169.254"), std::string_view("link_local"));
    CHECK_EQ(cls("::ffff:169.254.169.254"), std::string_view("link_local"));
    CHECK_EQ(cls("64:ff9b::a9fe:a9fe"), std::string_view("link_local"));
    CHECK_EQ(cls("2002:a9fe:a9fe::"), std::string_view("link_local"));
    CHECK_EQ(cls("100.64.0.1"), std::string_view("cgnat"));
    CHECK_EQ(cls("fd00:ec2::254"), std::string_view("private"));
    CHECK_EQ(cls("::127.0.0.1"), std::string_view("not_global"));
    CHECK_EQ(cls("224.0.0.1"), std::string_view("multicast"));
    CHECK_EQ(cls("ff02::1"), std::string_view("multicast"));
    CHECK_EQ(cls("::"), std::string_view("this_network"));
    CHECK_EQ(cls("::1"), std::string_view("loopback"));
    CHECK_EQ(cls("1.1.1.1"), std::string_view("public"));
}

TEST(canonical_text_matches_python_str) {
    auto canon = [](const char* s) { return parse_ip(s)->to_string(); };
    CHECK_EQ(canon("::ffff:7f00:1"), std::string("::ffff:127.0.0.1"));
    CHECK_EQ(canon("2001:db8:0:0:1:0:0:1"), std::string("2001:db8::1:0:0:1"));
    CHECK_EQ(canon("fe80::1%eth0"), std::string("fe80::1%eth0"));
    CHECK_EQ(canon("0:0:0:0:0:0:0:1"), std::string("::1"));
    CHECK_EQ(canon("1:0:0:2:0:0:0:3"), std::string("1:0:0:2::3"));
    CHECK_EQ(canon("::ffff:0:0:1"), std::string("::ffff:0:0:1"));
    CHECK_EQ(canon("2001:0:0:1::"), std::string("2001:0:0:1::"));
    CHECK_EQ(canon("2001:4860:4860:0000:0000:0000:0000:8888"), std::string("2001:4860:4860::8888"));
    CHECK_EQ(canon("::"), std::string("::"));
    CHECK_EQ(canon("1:2:3:4:5:6:7:8"), std::string("1:2:3:4:5:6:7:8"));
    CHECK_EQ(canon("1::"), std::string("1::"));
    CHECK_EQ(canon("::1.2.3.4"), std::string("::102:304"));
    CHECK(!parse_ip("fe80::1%"));
    CHECK(!parse_ip(":1::2"));
    CHECK(!parse_ip("1::2:"));
    CHECK(!parse_ip("1:2:3:4:5:6:7::8"));   // '::' standing for zero groups
}

// ------------------------------------------------------------------ resolution

TEST(resolve_public_ok) {
    FakeResolver dns;
    dns.set("example.com", {kPublicV4, kPublicV6});
    auto r = resolve_public("Example.COM.", 443, dns);
    REQUIRE(r.has_value());
    REQUIRE(r->size() == 2);
    CHECK_EQ((*r)[0].to_string(), std::string(kPublicV4));
    CHECK_EQ((*r)[1].to_string(), std::string(kPublicV6));
    CHECK_EQ(resolve_public("8.8.8.8", 443, dns)->front().to_string(), std::string("8.8.8.8"));
    CHECK_EQ(resolve_public("[2001:4860:4860::8888]", 443, dns)->front().to_string(), std::string("2001:4860:4860::8888"));
}

TEST(dns_that_resolves_to_private_is_blocked) {
    const std::vector<std::vector<std::string>> answers = {
        {"10.0.0.5"}, {"127.0.0.1"}, {"169.254.169.254"}, {"::1"}, {"fd00:ec2::254"}, {"::ffff:10.0.0.5"},
        {kPublicV4, "10.0.0.5"}, {"192.168.1.1", kPublicV4}, {kPublicV4, "::ffff:127.0.0.1"}, {"0.0.0.0"}};
    for (const auto& a : answers) {
        FakeResolver dns;
        dns.set("rebind.attacker.test", a);
        auto r = resolve_public("rebind.attacker.test", 443, dns);
        REQUIRE(!r.has_value());
        CHECK(r.error().message.find("private or reserved") != std::string::npos);
        CHECK_EQ(r.error().code, std::string("blocked"));
    }
}

TEST(bad_or_private_hosts_never_reach_dns) {
    const std::vector<std::string> hosts = {
        "127.0.0.1", "10.1.2.3", "169.254.169.254", "[::1]", "[::ffff:127.0.0.1]", "[::ffff:a9fe:a9fe]", "[fd00:ec2::254]",
        "0.0.0.0", "localhost", "LOCALHOST", "db.localhost", "printer.local", "vault.internal", "router.lan",
        "2130706433", "017700000001", "0x7f000001", "0177.0.0.1", "0x7f.0.0.1", "127.1", "127.0.1", "10.1", "1.2.3", "0",
        "0x0", "", ".", "exa mple.com", "ex\tample.com", "a..b.com", "-bad.example.com", std::string(300, 'x') + ".com",
        "evil.com:80", "user@example.com", "example.com/path", "fe80::1%eth0", "[::1", "::1]",
        // more: IDN spellings of numeric and private hosts, trailing dots, suffixes
        "１２７.0.0.1", "127。0。0。1", "localhost.", "LOCALHOST..", "x.home.arpa", "nas.home", "git.corp", "wiki.intranet",
        "xn--.com", "a-.com", "\xff\xfe.com", "ex\x01ample.com"};
    for (const auto& h : hosts) {
        FakeResolver dns;
        auto r = resolve_public(h, 443, dns);
        if (r.has_value()) std::fputs(std::format("  accepted: {}\n", h).c_str(), stderr);
        CHECK(!r.has_value());
        CHECK(dns.seen().empty());
    }
}

TEST(unresolvable_host) {
    FakeResolver dns;
    dns.set("empty.example", {});
    for (const char* h : {"nx.example", "empty.example"}) {
        auto r = resolve_public(h, 443, dns);
        REQUIRE(!r.has_value());
        CHECK(r.error().message.find("could not be resolved") != std::string::npos);
    }
}

TEST(real_resolver_shape) {
    // A literal needs no network.
    auto r = system_resolver()->resolve("127.0.0.1", 80, {});
    REQUIRE(r.has_value());
    REQUIRE(r->size() == 1);
    CHECK_EQ(r->front().to_string(), std::string("127.0.0.1"));
}

// ------------------------------------------------------------------ IDNA

TEST(punycode_rfc3492_vectors) {
    auto enc = [](std::u32string s) { return *punycode_encode(std::span<const char32_t>(s.data(), s.size())); };
    // 7.1 (A) Arabic (Egyptian)
    CHECK_EQ(enc(U"ليهمابتكلموشعربي؟"),
             std::string("egbpdaj6bu4bxfgehfvwxn"));
    // (B) Chinese (simplified)
    CHECK_EQ(enc(U"他们为什么不说中文"), std::string("ihqwcrb4cv8a8dqg056pqjye"));
    // (L) 3<nen>B<gumi><kinpachi><sensei>
    CHECK_EQ(enc(U"3年B組金八先生"), std::string("3B-ww4c5e180e575a65lsy2b"));
    // (S) -> $1.00 <-
    CHECK_EQ(enc(U"-> $1.00 <-"), std::string("-> $1.00 <--"));
    // (I) Russian (Cyrillic), lower case
    CHECK_EQ(enc(U"почемужеонинегово"
                 U"рятпорусски"),
             std::string("b1abfaaepdrnnbgefbadotcwatmq2g4l"));
}

TEST(idna_matches_python_codec) {
    CHECK_EQ(std::string(*idna_to_ascii("bücher.example")), std::string("xn--bcher-kva.example"));
    CHECK_EQ(std::string(*idna_to_ascii("ÉXAMPLE.com")), std::string("xn--xample-9ua.com"));
    CHECK_EQ(std::string(*idna_to_ascii("１２７.0.0.1")), std::string("127.0.0.1"));
    CHECK_EQ(std::string(*idna_to_ascii("a。b.com")), std::string("a.b.com"));
    CHECK_EQ(std::string(*idna_to_ascii("xn--bcher-kva.example")), std::string("xn--bcher-kva.example"));
    CHECK_EQ(std::string(*idna_to_ascii("ß.de")), std::string("ss.de"));
    CHECK_EQ(std::string(*idna_to_ascii("☃.net")), std::string("xn--n3h.net"));
    CHECK(!idna_to_ascii("a b.com"));     // no-break space is prohibited
    CHECK(!idna_to_ascii("\xc3\x28.com"));      // invalid UTF-8
    CHECK(!idna_to_ascii(std::string(64, 'a') + ".com"));
    auto n = normalize_host("Bücher.Example.");
    REQUIRE(n.has_value());
    CHECK_EQ(n->name, std::string("xn--bcher-kva.example"));
}

// ------------------------------------------------------------------ URL checks

TEST(url_checks_match_netguard) {
    const std::vector<std::uint16_t> ports = {80, 443, 8080, 8443};
    struct Case {
        std::string url, reason;
    };
    const std::vector<Case> cases = {
        {"ftp://example.com/x", "Only http"}, {"file:///etc/passwd", "Only http"}, {"gopher://example.com", "Only http"},
        {"javascript:alert(1)", "Only http"}, {"//example.com/x", "Only http"}, {"example.com", "Only http"},
        {"http://user:pw@example.com/", "credentials"}, {"http://user@example.com/", "credentials"},
        {"http://example.com@evil.test/", "credentials"}, {"http://example.com:22/", "Port 22"},
        {"http://example.com:6379/", "Port 6379"}, {"https://example.com:9200/", "Port"},
        {"http://exa mple.com/", "not allowed"}, {"http://example.com/\r\nX: y", "not allowed"},
        {"http://example.com\\@127.0.0.1/", "not allowed"}, {"http:///nohost", "no host"}, {"", "missing"},
        {"http://example.com:99999/", "valid URL"}, {"http://[::1/", "valid URL"}, {"http://[::1]x/", "valid URL"},
        {"http://a]b/", "valid URL"}, {"http://[v1.x]/", "valid URL"}, {"http://example.com:8o/", "valid URL"},
        {"http://evil.com:80:90/", "valid URL"}, {"http:example.com", "no host"}, {std::string(9000, 'a'), "missing"}};
    for (const auto& c : cases) {
        auto r = check_url(c.url, ports);
        REQUIRE(!r.has_value());
        if (r.error().message.find(c.reason) == std::string::npos)
            std::fputs(std::format("  {} -> {}\n", c.url, r.error().message).c_str(), stderr);
        CHECK(r.error().message.find(c.reason) != std::string::npos);
    }
    auto cu = [&](std::string_view u) { return *check_url(u, ports); };   // by value: no reference into a temporary
    auto ok = check_url("https://example.com/a/b?q=1&r=%20x#frag", ports);
    REQUIRE(ok.has_value());
    CHECK_EQ(ok->target, std::string("/a/b?q=1&r=%20x"));
    CHECK_EQ(ok->port, std::uint16_t{443});
    CHECK_EQ(cu("http://example.com?x").target, std::string("/?x"));
    CHECK_EQ(cu("http://example.com:0/").port, std::uint16_t{80});      // Python: port 0 -> default
    CHECK_EQ(cu("http://example.com:/x").port, std::uint16_t{80});
    CHECK_EQ(cu("http://example.com:000080/").port, std::uint16_t{80});
    CHECK_EQ(cu("HTTP://EXAMPLE.com/").host, std::string("example.com"));
    CHECK_EQ(cu("http://[FE80::1%25en0]/").host, std::string("fe80::1%25en0"));
    CHECK(!normalize_host("fe80::1%25en0").has_value() ||
          !is_public_ip(*parse_ip(normalize_host("fe80::1%25en0")->name)));
    CHECK_EQ(host_header("example.com", 8080, "http", false), std::string("example.com:8080"));
    CHECK_EQ(host_header("2001:db8::1", 443, "https", true), std::string("[2001:db8::1]"));
    CHECK_EQ(host_header("8.8.8.8", 80, "http", true), std::string("8.8.8.8"));
}

TEST(url_join_like_python) {
    const std::string b = "http://a/b/c/d;p?q";
    CHECK_EQ(url_join(b, "../g"), std::string("http://a/b/g"));
    CHECK_EQ(url_join(b, "//g"), std::string("http://g"));
    CHECK_EQ(url_join(b, "?y"), std::string("http://a/b/c/d;p?y"));
    CHECK_EQ(url_join(b, "g?y#s"), std::string("http://a/b/c/g?y#s"));
    CHECK_EQ(url_join(b, "../../../g"), std::string("http://a/g"));
    CHECK_EQ(url_join(b, ""), b);
    CHECK_EQ(url_join(b, "g"), std::string("http://a/b/c/g"));
    CHECK_EQ(url_join(b, "./g/."), std::string("http://a/b/c/g/"));
    CHECK_EQ(url_join(b, "/./g"), std::string("http://a/g"));
    CHECK_EQ(url_join(b, "#s"), std::string("http://a/b/c/d;p?q#s"));
    CHECK_EQ(url_join("http://a/b", "HTTPS://x/y"), std::string("HTTPS://x/y"));
    CHECK_EQ(url_join("http://a/b", "http:g"), std::string("http://a/g"));
    CHECK_EQ(url_join("http://example.com/start", "/next"), std::string("http://example.com/next"));
    CHECK_EQ(url_join("http://example.com/start", "//localhost/x"), std::string("http://localhost/x"));
    CHECK_EQ(url_join("http://example.com/start", "file:///etc/passwd"), std::string("file:///etc/passwd"));
}

// ------------------------------------------------------------------ own listeners (WEB5-1)

TEST(own_listener_knows_every_spelling_of_this_machine) {
    OwnListeners reg;
    reg.add("127.0.0.1", 18999);
    SystemResolver sys;
    for (const char* host : {"127.0.0.1", "localhost", "LOCALHOST.", "app.localhost", "0.0.0.0", "::1", "[::1]", "::",
                             "::ffff:127.0.0.1", "[::ffff:7f00:1]", "127.0.0.2", "127.1", "2130706433", "0x7f.0.0.1", "0", ""}) {
        if (!reg.is_own_listener(host, 18999, sys)) std::fputs(std::format("  not own: {}\n", host).c_str(), stderr);
        CHECK(reg.is_own_listener(host, 18999, sys));
        CHECK(!reg.is_own_listener(host, 18998, sys));   // another port is another service
    }
    FakeResolver dns;
    dns.set("elsewhere.example", {kPublicV4});
    dns.set("rebind.example", {kPublicV4, "127.0.0.1"});
    CHECK(!reg.is_own_listener(kPublicV4, 18999, dns));
    CHECK(!reg.is_own_listener("192.0.2.77", 18999, dns));
    CHECK(!reg.is_own_listener("elsewhere.example", 18999, dns));
    CHECK(reg.is_own_listener("rebind.example", 18999, dns));   // ANY address that is this machine refuses the name
    CHECK(!reg.is_own_listener("nx.example", 18999, dns));
    reg.remove("127.0.0.1", 18999);
    CHECK(!reg.is_own_listener("127.0.0.1", 18999, dns));
}

TEST(this_machine_by_interface_address) {
    // The machine's own LAN address (found by a UDP connect, nothing sent) counts as this machine.
    Fd s(tsock::socket(AF_INET, SOCK_DGRAM, 0));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(9);
    inet_pton(AF_INET, "192.0.2.1", &a.sin_addr);
    if (tsock::connect(s.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return;   // no route: nothing to check
    sockaddr_in me{};
    tsock::socklen_type len = sizeof me;
    tsock::getsockname(s.get(), reinterpret_cast<sockaddr*>(&me), &len);
    const auto ip = IpAddress::from_v4(ntohl(me.sin_addr.s_addr));
    if (classify(ip) == AddressClass::loopback) return;
    CHECK(is_this_machine(ip));
    CHECK(is_this_machine(*parse_ip("::ffff:" + ip.to_string())));
    CHECK(!is_this_machine(*parse_ip(kPublicV4)));
    CHECK(!is_this_machine(*parse_ip("224.0.0.1")));
}
