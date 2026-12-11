// Port of the assertions of tests/unit/test_tlsredirect.py that redirect_test.cpp does not already make
// (see cpp/tests/PORTED_UNIT_UI.md): test_a_bare_line_feed_never_reaches_the_location_header's https_base cases.
#include "astrala/tls/redirect.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::tls;

TEST(redirect_ported_a_bare_line_feed_never_reaches_the_location_header) {
    CHECK_EQ(location_for("/a\n", "https://h"), std::string("https://h/"));
    CHECK(!https_base("", "a\n:80", 8443).has_value());
    CHECK(!https_base("", "[::1]\n", 8443).has_value());
    const std::string out = redirect_response("GET /a\n HTTP/1.1\r\nHost: astrala.lan\r\n\r\n", "", 8443);
    CHECK(out.find("Location: https://astrala.lan:8443/\r\n") != std::string::npos && out.find("/a\n") == std::string::npos);
    const std::string bad = redirect_response("GET / HTTP/1.1\r\nHost: a\n:80\r\n\r\n", "", 8443);
    CHECK(bad.starts_with("HTTP/1.1 400 ") && bad.find("Location") == std::string::npos);
}

// Not a test of tests/unit/test_tlsredirect.py: astrala/tlsredirect.py https_base refuses anything after the name
// that is not ":<digits>" (at most 5); cpp/src/tls/redirect.cpp https_base checks it the same way (fixed 2026-12-10).
TEST(redirect_ported_port_suffix_must_be_digits) {
    CHECK(!https_base("", "host:abc", 8443).has_value());
    CHECK(!https_base("", "[::1]x", 8443).has_value());
    CHECK(!https_base("", "[::1]:12a", 8443).has_value());
    CHECK(!https_base("", "host:123456", 8443).has_value());
    CHECK(redirect_response("GET / HTTP/1.1\r\nHost: host:abc\r\n\r\n", "", 8443).starts_with("HTTP/1.1 400 "));
    CHECK(https_base("", "host:8080", 8443).has_value());
}
