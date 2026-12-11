// IP addresses: strict parsing (the same spellings Python's `ipaddress.ip_address` accepts) and the table-driven
// classification behind the SSRF guard (port of astrala/netguard.py `is_public_ip`).
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace astrala::netclient {

struct IpAddress {
    enum class Family : std::uint8_t { v4, v6 };
    Family family = Family::v4;
    std::array<std::uint8_t, 16> bytes{};   // network order; IPv4 uses bytes[0..3]
    std::string scope;                      // IPv6 zone id (after '%'), empty when none

    // Canonical text exactly as Python's str(ip_address(...)): dotted quad; RFC 5952 IPv6 (lower case, the first
    // longest run of two or more zero groups compressed), IPv4-mapped as ::ffff:a.b.c.d, zone id kept.
    [[nodiscard]] std::string to_string() const;
    // The address for a URL authority: IPv6 in brackets (zone id dropped), IPv4 as is.
    [[nodiscard]] std::string url_host() const;
    [[nodiscard]] bool is_v4() const noexcept { return family == Family::v4; }
    // The IPv4 value (host order) of an IPv4 address; 0 for IPv6.
    [[nodiscard]] std::uint32_t v4() const noexcept;
    // Same family and bytes (the zone id is ignored).
    [[nodiscard]] bool same_address(const IpAddress& other) const noexcept;
    [[nodiscard]] static IpAddress from_v4(std::uint32_t host_order) noexcept;
};

// Parses only the strict forms: four decimal octets without leading zeros, or RFC 4291 IPv6 (with an optional
// trailing dotted quad and an optional non-empty %zone). No brackets, no whitespace, no inet_aton short forms.
[[nodiscard]] std::optional<IpAddress> parse_ip(std::string_view text);

// What an address is, by the first matching row of the documented range tables in address.cpp.
enum class AddressClass : std::uint8_t {
    public_unicast,
    this_network,      // 0.0.0.0/8, ::/128
    private_network,   // RFC 1918, IPv6 unique local fc00::/7, site-local fec0::/10
    shared_cgnat,      // 100.64.0.0/10
    loopback,          // 127.0.0.0/8, ::1
    link_local,        // 169.254.0.0/16 (cloud metadata 169.254.169.254), fe80::/10
    reserved,          // protocol assignments, 6to4 relay, benchmarking, 240.0.0.0/4, broadcast, discard, SRv6, ...
    documentation,     // TEST-NET-1/2/3, 2001:db8::/32, 3fff::/20
    multicast,         // 224.0.0.0/4, ff00::/8
    not_global,        // IPv6 outside 2000::/3 not matched above (IPv4-compatible ::/96, ...)
};

// Classifies an address. IPv6 forms that wrap an IPv4 address (IPv4-mapped ::ffff:0:0/96, NAT64 64:ff9b::/96,
// 6to4 2002::/16) are classified by the IPv4 address they carry.
[[nodiscard]] AddressClass classify(const IpAddress& ip) noexcept;
// Short stable name of a class ("loopback", "link_local", ...).
[[nodiscard]] std::string_view class_name(AddressClass c) noexcept;

// True only for globally routable unicast addresses (netguard.is_public_ip).
[[nodiscard]] bool is_public_ip(const IpAddress& ip) noexcept;
// String form: surrounding whitespace and [brackets] are removed and a %zone is ignored, like the Python function;
// anything that is not a strict address is not public.
[[nodiscard]] bool is_public_ip(std::string_view text);

// The IPv4 address an IPv4-mapped IPv6 address (::ffff:a.b.c.d) carries; the address itself otherwise.
[[nodiscard]] IpAddress unmap_v4(const IpAddress& ip) noexcept;

}   // namespace astrala::netclient
