// Tests of astrala::encoding (reference: Python base64, urllib.parse, ipaddress; golden corpus tests/base/corpus/).
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

#include "astrala/base/encoding.hpp"
#include "astrala/base/json.hpp"
#include "test.hpp"

using namespace astrala::encoding;
using astrala::Json;

namespace {
std::string slurp(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
std::optional<Json> corpus(std::string_view name) {
    const auto p = std::filesystem::path(ASTRALA_BASE_CORPUS) / name;
    if (!std::filesystem::exists(p)) {
        ::astrala::test::report("golden corpus missing:", std::format("corpus {}", name), std::source_location::current());
        return std::nullopt;
    }
    auto j = Json::parse(slurp(p));
    if (!j) return std::nullopt;
    return *j;
}
}   // namespace

TEST(enc_base64_rfc4648_vectors) {
    const std::pair<const char*, const char*> v[] = {{"", ""},          {"f", "Zg=="},         {"fo", "Zm8="},
                                                     {"foo", "Zm9v"},   {"foob", "Zm9vYg=="},  {"fooba", "Zm9vYmE="},
                                                     {"foobar", "Zm9vYmFy"}};
    for (const auto& [plain, enc] : v) {
        CHECK_EQ(base64_encode(plain), enc);
        CHECK_EQ(base64_decode(enc).value_or("x"), plain);
    }
    CHECK_EQ(base64url_encode("\xFB\xFF", false), "-_8");
    CHECK_EQ(base64url_encode("\xFB\xFF", true), "-_8=");
    CHECK_EQ(base64_encode("\xFB\xFF"), "+/8=");
    CHECK_EQ(base64url_decode("-_8").value_or(""), "\xFB\xFF");
    CHECK_EQ(base64url_decode("-_8=").value_or(""), "\xFB\xFF");
    CHECK(!base64url_decode("-_8=", Padding::forbidden));
    CHECK(!base64_decode("Zg", Padding::required));
    CHECK_EQ(base64_decode("Zg", Padding::optional).value_or("x"), "f");
    for (const char* bad : {"Zg=", "Z===", "Zm9v YmFy", "Zm9v\nYmFy", "Zh==", "Zm9=", "====", "Z", "Zm9vY", "-_8=",
                            "Zg==Zg==", "Zm=v"}) {
        CHECK(!base64_decode(bad));
    }
    std::mt19937 rng(5);
    for (int it = 0; it < 2000; ++it) {
        std::string s;
        const std::size_t n = rng() % 20;
        for (std::size_t k = 0; k < n; ++k) s.push_back(static_cast<char>(rng() & 0xFF));
        CHECK_EQ(base64_decode(base64_encode(s)).value_or("?"), s);
        CHECK_EQ(base64url_decode(base64url_encode(s), Padding::forbidden).value_or("?"), s);
        // Mutated input: never crashes.
        std::string m = base64_encode(s);
        if (!m.empty()) m[rng() % m.size()] = static_cast<char>(rng() & 0xFF);
        (void)base64_decode(m, Padding::optional);
    }
}

TEST(enc_hex) {
    CHECK_EQ(hex_encode(std::string_view("\x00\xFFz", 3)), "00ff7a");
    CHECK_EQ(hex_decode("00fF7A").value_or(""), std::string("\x00\xFFz", 3));
    CHECK(!hex_decode("abc"));
    CHECK(!hex_decode("zz"));
    CHECK(!hex_decode("0 "));
    CHECK_EQ(hex_decode("").value_or("x"), "");
}

TEST(enc_percent) {
    CHECK_EQ(percent_encode("a b/c?d"), "a%20b/c%3Fd");
    CHECK_EQ(percent_encode("a b/c", ""), "a%20b%2Fc");
    CHECK_EQ(percent_encode("\xC3\xA9~"), "%C3%A9~");
    CHECK_EQ(percent_encode_plus("a b&c=d"), "a+b%26c%3Dd");
    CHECK_EQ(percent_decode("%41%zz%4"), "A%zz%4");
    CHECK_EQ(percent_decode_text("%FF%C3%A9"), "\xEF\xBF\xBD\xC3\xA9");
    CHECK(!percent_decode_strict("%4"));
    CHECK(!percent_decode_strict("%zz"));
    CHECK_EQ(percent_decode_strict("a%2Fb").value_or(""), "a/b");
    auto q = parse_query("a=1&b=&c&a=2&d=x+y%20z&&=v");
    REQUIRE(q.has_value());
    CHECK_EQ(q->size(), 4u);
    CHECK_EQ(query_value(*q, "a").value_or(""), "1");
    CHECK_EQ(query_value(*q, "d").value_or(""), "x y z");
    CHECK_EQ((*q)[3].first, "");
    auto qk = parse_query("a=1&b=&c", true);
    REQUIRE(qk.has_value());
    CHECK_EQ(qk->size(), 3u);
    std::string many;
    for (int i = 0; i < 10001; ++i) many += "a=1&";
    CHECK_EQ(std::string(parse_query(many).error().code), "limit");
    CHECK_EQ(build_query({{"a b", "c&d"}, {"e", "\xC3\xA9"}}), "a+b=c%26d&e=%C3%A9");
}

TEST(enc_ip_addresses) {
    for (const char* ok : {"::", "::1", "1::", "1::2", "2001:db8::7", "1:2:3:4:5:6:7:8", "::ffff:1.2.3.4",
                           "1:2:3:4:5:6:1.2.3.4", "fe80::1%eth0", "1:2:3:4:5:6:7::", "::2:3:4:5:6:7:8"}) {
        CHECK(is_ipv6_address(ok));
    }
    for (const char* bad : {"", ":", ":::", "1:::2", "1::2::3", "1:2:3:4:5:6:7:8:9", "12345::", "g::1", ":1::2", "1::2:",
                            "1:2:3:4:5:6:7", "::1.2.3", "1.2.3.4", "fe80::1%", "1:2:3:4:5:6:7:8::", "::1.2.3.04"}) {
        CHECK(!is_ipv6_address(bad));
    }
    CHECK(!is_ipv6_address("fe80::1%eth0", false));
    CHECK(is_ipv4_address("192.168.0.1"));
    CHECK(is_ipv4_address("0.0.0.0"));
    for (const char* bad : {"256.1.1.1", "1.2.3", "1.2.3.4.5", "01.2.3.4", "1..2.3", "a.b.c.d", "1.2.3.4 "}) {
        CHECK(!is_ipv4_address(bad));
    }
}

TEST(enc_url_strict) {
    auto u = parse_url("HTTPS://User:Pa%20ss@Host.COM:8443/p/a?q=1&r#frag");
    REQUIRE(u.has_value());
    CHECK_EQ(u->scheme, "https");
    CHECK_EQ(u->netloc, "User:Pa%20ss@Host.COM:8443");
    CHECK(u->has_userinfo);
    CHECK_EQ(u->username, "User");
    CHECK_EQ(u->password.value_or(""), "Pa%20ss");
    CHECK_EQ(u->host, "host.com");
    CHECK_EQ(u->port.value_or(0), 8443);
    CHECK_EQ(u->path, "/p/a");
    CHECK_EQ(u->query, "q=1&r");
    CHECK_EQ(u->fragment, "frag");
    CHECK_EQ(u->to_string(), "https://User:Pa%20ss@Host.COM:8443/p/a?q=1&r#frag");
    CHECK_EQ(u->host_port(), "host.com:8443");
    auto v6 = parse_url("http://[::1]:8080/");
    REQUIRE(v6.has_value());
    CHECK(v6->host_is_ipv6);
    CHECK_EQ(v6->host, "::1");
    CHECK_EQ(v6->host_port(), "[::1]:8080");
    auto idn = parse_url("http://b\xC3\xBC" "cher.example/");
    REQUIRE(idn.has_value());
    CHECK_EQ(idn->host, "b\xC3\xBC" "cher.example");
    for (const char* bad : {"http://a b/", "http://a\tb/", "http://a\\b/", "http://h/\n", " http://h/", "http://h/\x7F",
                            "http://h:99999/", "http://h:-1/", "http://h:+1/", "http://[::1/", "http://[1.2.3.4]/",
                            "http://h:1:2/", "http://\xFF/"}) {
        CHECK(!parse_url(bad));
    }
    std::mt19937 rng(17);
    const std::string seed = "https://u:p@[2001:db8::1]:443/a/b?c=d#e";
    for (int it = 0; it < 3000; ++it) {
        std::string s = seed;
        for (int e = 0; e < 3; ++e) s[rng() % s.size()] = "/:@[]?#%.a1 \\"[rng() % 13];
        auto r = parse_url(s);
        if (r) CHECK_EQ(r->to_string(), s);
    }
}

TEST(enc_url_python_corpus) {
    auto c = corpus("url.json");
    if (!c) return;
    int compared = 0;
    for (const auto& rec : c->items()) {
        const auto& in = rec["in"].str();
        auto u = parse_url(in);
        if (rec["error"].bool_or(false)) {
            if (u) std::fputs(std::format("  url accepted but Python refuses: {}\n", in).c_str(), stderr);
            CHECK(!u);
            continue;
        }
        if (!u) std::fputs(std::format("  url refused but Python accepts: {} ({})\n", in, u.error().message).c_str(), stderr);
        REQUIRE(u.has_value());
        CHECK_EQ(u->scheme, rec["scheme"].str());
        CHECK_EQ(u->netloc, rec["netloc"].str());
        CHECK_EQ(u->path, rec["path"].str());
        CHECK_EQ(u->query, rec["query"].str());
        CHECK_EQ(u->fragment, rec["fragment"].str());
        CHECK_EQ(u->has_userinfo ? u->username : std::string("<none>"),
                 rec["username"].is_null() ? std::string("<none>") : rec["username"].str());
        CHECK_EQ(u->password.value_or("<none>"), rec["password"].is_null() ? std::string("<none>") : rec["password"].str());
        CHECK_EQ(u->host, rec["hostname"].str());
        CHECK_EQ(u->port ? static_cast<std::int64_t>(*u->port) : -1, rec["port"].int_or(-1));
        std::string expect = in;   // to_string() reproduces the input with the scheme lowercased
        for (std::size_t k = 0; k < u->scheme.size(); ++k) expect[k] = u->scheme[k];
        CHECK_EQ(u->to_string(), expect);
        ++compared;
    }
    CHECK(compared > 100);
}

TEST(enc_python_corpus) {
    auto c = corpus("encoding.json");
    if (!c) return;
    for (const auto& rec : c->items()) {
        const auto op = rec["op"].str();
        const auto& in = rec["in"];
        if (op == "quote") {
            CHECK_EQ(percent_encode(in.str(), rec["safe"].str()), rec["out"].str());
        } else if (op == "quote_plus") {
            CHECK_EQ(percent_encode_plus(in.str()), rec["out"].str());
        } else if (op == "unquote") {
            CHECK_EQ(percent_decode_text(in.str()), rec["out"].str());
        } else if (op == "unquote_plus") {
            CHECK_EQ(percent_decode_text(std::string(in.str()).replace(0, 0, "")), percent_decode_text(in.str()));
            std::string plus = in.str();
            for (auto& ch : plus) ch = ch == '+' ? ' ' : ch;
            CHECK_EQ(percent_decode_text(plus), rec["out"].str());
        } else if (op == "parse_qsl") {
            auto got = parse_query(in.str(), rec["keep"].bool_or(false));
            REQUIRE(got.has_value());
            Json arr = Json::array();
            for (const auto& [k, v] : *got) arr.push_back(Json(Json::Array{Json(k), Json(v)}));
            CHECK_EQ(arr.dump(), rec["out"].dump());
        } else if (op == "urlencode") {
            Pairs pairs;
            for (const auto& p : in.items()) pairs.emplace_back(p[0].str(), p[1].str());
            CHECK_EQ(build_query(pairs), rec["out"].str());
        } else if (op == "b64") {
            const auto bytes = hex_decode(rec["hex"].str()).value_or("?");
            CHECK_EQ(base64_encode(bytes), rec["out"].str());
            CHECK_EQ(base64url_encode(bytes, true), rec["url"].str());
            CHECK_EQ(base64_decode(rec["out"].str()).value_or("?"), bytes);
        }
    }
}
