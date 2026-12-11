// Port of tests/unit/test_netguard.py::test_is_public_ip_accepts_address_objects_and_brackets (builder port-u3, see
// cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3)): the parsed-address overload (Python's ipaddress objects) next to the text one.
// Python's None and int arguments have no C++ counterpart (the parameter is typed).
#include "astrala/netclient/address.hpp"
#include "test.hpp"

using namespace astrala::netclient;

TEST(netguard_ported_is_public_ip_accepts_address_objects_and_brackets) {
    auto google = parse_ip("8.8.8.8");
    auto ten = parse_ip("10.0.0.1");
    REQUIRE(google.has_value() && ten.has_value());
    CHECK(is_public_ip(*google));
    CHECK(!is_public_ip(*ten));
    CHECK(is_public_ip(std::string_view("[2001:4860:4860::8888]")));
    CHECK(!is_public_ip(std::string_view("[::1]")));
    CHECK(!is_public_ip(std::string_view("fe80::1%en0")));
    CHECK(!is_public_ip(std::string_view("")));
    CHECK(!is_public_ip(std::string_view("2130706433")));   // Python: an int is refused; as text it is not an address
}
