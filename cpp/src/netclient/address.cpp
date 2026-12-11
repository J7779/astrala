// Port of astrala/netguard.py: is_public_ip, _BLOCKED_V4, _BLOCKED_V6, _NAT64, _SIX_TO_FOUR, _GLOBAL_UNICAST_V6,
// and of the strictness of Python's ipaddress.ip_address (tests/unit/test_netguard.py: test_public_addresses,
// test_non_public_addresses, test_is_public_ip_accepts_address_objects_and_brackets).
#include "astrala/netclient/address.hpp"

#include <algorithm>
#include <format>
#include <span>
#include <vector>

namespace astrala::netclient {
namespace {

constexpr std::size_t kMaxIpText = 128;   // longer text is never an address (refused before any work)

struct Range {
    IpAddress::Family family;
    std::array<std::uint8_t, 16> prefix;
    unsigned bits;
    AddressClass cls;
    std::string_view note;
};

constexpr std::array<std::uint8_t, 16> v4p(std::uint8_t a, std::uint8_t b = 0, std::uint8_t c = 0, std::uint8_t d = 0) {
    return {a, b, c, d, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
}
constexpr std::array<std::uint8_t, 16> v6p(std::uint16_t g0, std::uint16_t g1 = 0, std::uint16_t g2 = 0) {
    return {static_cast<std::uint8_t>(g0 >> 8), static_cast<std::uint8_t>(g0 & 0xff),
            static_cast<std::uint8_t>(g1 >> 8), static_cast<std::uint8_t>(g1 & 0xff),
            static_cast<std::uint8_t>(g2 >> 8), static_cast<std::uint8_t>(g2 & 0xff), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
}

using F = IpAddress::Family;
using C = AddressClass;

// netguard._BLOCKED_V4 (same rows, same order). Everything else in IPv4 is public: Python's is_global adds nothing
// beyond this list (its private list is a subset of it).
constexpr std::array kBlockedV4 = {
    Range{F::v4, v4p(0), 8, C::this_network, "0.0.0.0/8 this network, unspecified"},
    Range{F::v4, v4p(10), 8, C::private_network, "10.0.0.0/8 RFC 1918"},
    Range{F::v4, v4p(100, 64), 10, C::shared_cgnat, "100.64.0.0/10 carrier-grade NAT (RFC 6598)"},
    Range{F::v4, v4p(127), 8, C::loopback, "127.0.0.0/8 loopback"},
    Range{F::v4, v4p(169, 254), 16, C::link_local, "169.254.0.0/16 link-local incl. cloud metadata 169.254.169.254"},
    Range{F::v4, v4p(172, 16), 12, C::private_network, "172.16.0.0/12 RFC 1918"},
    Range{F::v4, v4p(192, 0, 0), 24, C::reserved, "192.0.0.0/24 IETF protocol assignments"},
    Range{F::v4, v4p(192, 0, 2), 24, C::documentation, "192.0.2.0/24 TEST-NET-1"},
    Range{F::v4, v4p(192, 88, 99), 24, C::reserved, "192.88.99.0/24 6to4 relay anycast (deprecated)"},
    Range{F::v4, v4p(192, 168), 16, C::private_network, "192.168.0.0/16 RFC 1918"},
    Range{F::v4, v4p(198, 18), 15, C::reserved, "198.18.0.0/15 benchmarking"},
    Range{F::v4, v4p(198, 51, 100), 24, C::documentation, "198.51.100.0/24 TEST-NET-2"},
    Range{F::v4, v4p(203, 0, 113), 24, C::documentation, "203.0.113.0/24 TEST-NET-3"},
    Range{F::v4, v4p(224), 4, C::multicast, "224.0.0.0/4 multicast"},
    Range{F::v4, v4p(240), 4, C::reserved, "240.0.0.0/4 reserved incl. broadcast 255.255.255.255"},
};

// netguard._BLOCKED_V6 (same rows; ::/128 and ::1/128 first so they get their own class before ::/96).
constexpr std::array kBlockedV6 = {
    Range{F::v6, v6p(0), 128, C::this_network, "::/128 unspecified"},
    Range{F::v6, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, 128, C::loopback, "::1/128 loopback"},
    Range{F::v6, v6p(0), 96, C::not_global, "::/96 IPv4-compatible (deprecated)"},
    Range{F::v6, v6p(0x64, 0xff9b, 1), 48, C::reserved, "64:ff9b:1::/48 local-use NAT64"},
    Range{F::v6, v6p(0x100), 64, C::reserved, "100::/64 discard-only"},
    Range{F::v6, v6p(0x2001), 23, C::reserved, "2001::/23 IETF protocol assignments (Teredo, ORCHID, benchmarking)"},
    Range{F::v6, v6p(0x2001, 0xdb8), 32, C::documentation, "2001:db8::/32 documentation"},
    Range{F::v6, v6p(0x3fff), 20, C::documentation, "3fff::/20 documentation"},
    Range{F::v6, v6p(0x5f00), 16, C::reserved, "5f00::/16 SRv6 SIDs"},
    Range{F::v6, v6p(0xfc00), 7, C::private_network, "fc00::/7 unique local incl. fd00:ec2::254 (EC2 metadata)"},
    Range{F::v6, v6p(0xfe80), 10, C::link_local, "fe80::/10 link-local"},
    Range{F::v6, v6p(0xfec0), 10, C::private_network, "fec0::/10 site-local (deprecated)"},
    Range{F::v6, v6p(0xff00), 8, C::multicast, "ff00::/8 multicast"},
};

constexpr Range kMapped{F::v6, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 0}, 96, C::not_global, "::ffff:0:0/96"};
constexpr Range kNat64{F::v6, v6p(0x64, 0xff9b), 96, C::not_global, "64:ff9b::/96 NAT64"};
constexpr Range kSixToFour{F::v6, v6p(0x2002), 16, C::not_global, "2002::/16 6to4"};
constexpr Range kGlobalUnicast{F::v6, v6p(0x2000), 3, C::public_unicast, "2000::/3 global unicast"};

bool in_range(const IpAddress& ip, const Range& r) noexcept {
    if (ip.family != r.family) return false;
    unsigned left = r.bits;
    for (std::size_t i = 0; i < 16 && left > 0; ++i) {
        const unsigned take = left >= 8 ? 8u : left;
        const auto mask = static_cast<std::uint8_t>(0xffu << (8u - take));
        if ((ip.bytes[i] & mask) != (r.prefix[i] & mask)) return false;
        left -= take;
    }
    return true;
}

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (true) {
        const auto pos = s.find(sep, start);
        if (pos == std::string_view::npos) {
            out.push_back(s.substr(start));
            return out;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
}

std::optional<std::uint32_t> parse_v4(std::string_view s) {
    const auto parts = split(s, '.');
    if (parts.size() != 4) return std::nullopt;
    std::uint32_t value = 0;
    for (const auto p : parts) {
        if (p.empty() || p.size() > 3) return std::nullopt;
        if (!std::ranges::all_of(p, is_digit)) return std::nullopt;
        if (p.size() > 1 && p[0] == '0') return std::nullopt;   // Python: leading zeros are not permitted
        unsigned octet = 0;
        for (const char c : p) octet = octet * 10u + static_cast<unsigned>(c - '0');
        if (octet > 255) return std::nullopt;
        value = (value << 8) | octet;
    }
    return value;
}

std::optional<IpAddress> parse_v6(std::string_view s) {
    // Same algorithm as Python's IPv6Address._ip_int_from_string.
    std::string scope;
    if (const auto pct = s.find('%'); pct != std::string_view::npos) {
        scope = std::string(s.substr(pct + 1));
        s = s.substr(0, pct);
        if (scope.empty() || scope.find('%') != std::string::npos) return std::nullopt;
    }
    std::vector<std::string> parts;
    for (const auto p : split(s, ':')) parts.emplace_back(p);
    constexpr std::size_t kMinParts = 3;
    constexpr std::size_t kMaxParts = 9;   // 8 hextets + 1 for a leading or trailing '::'
    if (parts.size() < kMinParts) return std::nullopt;
    if (parts.back().find('.') != std::string::npos) {
        const auto v4 = parse_v4(parts.back());
        if (!v4) return std::nullopt;
        parts.pop_back();
        parts.push_back(std::format("{:x}", *v4 >> 16));
        parts.push_back(std::format("{:x}", *v4 & 0xffffu));
    }
    if (parts.size() > kMaxParts) return std::nullopt;
    std::optional<std::size_t> skip;
    for (std::size_t i = 1; i + 1 < parts.size(); ++i) {
        if (parts[i].empty()) {
            if (skip) return std::nullopt;   // more than one '::'
            skip = i;
        }
    }
    std::size_t hi = parts.size(), lo = 0, skipped = 0;
    if (skip) {
        hi = *skip;
        lo = parts.size() - *skip - 1;
        if (parts.front().empty()) {
            if (--hi != 0) return std::nullopt;   // a leading ':' that is not '::'
        }
        if (parts.back().empty()) {
            if (--lo != 0) return std::nullopt;   // a trailing ':' that is not '::'
        }
        if (hi + lo >= 8) return std::nullopt;   // '::' must stand for at least one group
        skipped = 8 - hi - lo;
    } else {
        if (parts.size() != 8 || parts.front().empty() || parts.back().empty()) return std::nullopt;
    }
    auto parse_hex = [](std::string_view h) -> std::optional<std::uint16_t> {
        if (h.empty() || h.size() > 4) return std::nullopt;
        unsigned v = 0;
        for (const char c : h) {
            const int d = hex_value(c);
            if (d < 0) return std::nullopt;
            v = v * 16u + static_cast<unsigned>(d);
        }
        return static_cast<std::uint16_t>(v);
    };
    std::vector<std::uint16_t> hextets;
    for (std::size_t i = 0; i < hi; ++i) {
        const auto h = parse_hex(parts[i]);
        if (!h) return std::nullopt;
        hextets.push_back(*h);
    }
    hextets.resize(hextets.size() + skipped, 0);
    for (std::size_t i = parts.size() - lo; i < parts.size(); ++i) {
        const auto h = parse_hex(parts[i]);
        if (!h) return std::nullopt;
        hextets.push_back(*h);
    }
    if (hextets.size() != 8) return std::nullopt;
    IpAddress ip;
    ip.family = F::v6;
    for (std::size_t i = 0; i < 8; ++i) {
        ip.bytes[2 * i] = static_cast<std::uint8_t>(hextets[i] >> 8);
        ip.bytes[2 * i + 1] = static_cast<std::uint8_t>(hextets[i] & 0xff);
    }
    ip.scope = std::move(scope);
    return ip;
}

IpAddress embedded_v4(const IpAddress& ip, std::size_t offset) noexcept {
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < 4; ++i) v = (v << 8) | ip.bytes[offset + i];
    return IpAddress::from_v4(v);
}

}   // namespace

IpAddress IpAddress::from_v4(std::uint32_t host_order) noexcept {
    IpAddress ip;
    ip.family = Family::v4;
    ip.bytes[0] = static_cast<std::uint8_t>(host_order >> 24);
    ip.bytes[1] = static_cast<std::uint8_t>((host_order >> 16) & 0xff);
    ip.bytes[2] = static_cast<std::uint8_t>((host_order >> 8) & 0xff);
    ip.bytes[3] = static_cast<std::uint8_t>(host_order & 0xff);
    return ip;
}

std::uint32_t IpAddress::v4() const noexcept {
    if (family != Family::v4) return 0;
    return (std::uint32_t{bytes[0]} << 24) | (std::uint32_t{bytes[1]} << 16) | (std::uint32_t{bytes[2]} << 8) | bytes[3];
}

bool IpAddress::same_address(const IpAddress& other) const noexcept {
    if (family != other.family) return false;
    const std::size_t n = family == Family::v4 ? 4 : 16;
    return std::equal(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(n), other.bytes.begin());
}

std::string IpAddress::to_string() const {
    if (family == Family::v4) return std::format("{}.{}.{}.{}", bytes[0], bytes[1], bytes[2], bytes[3]);
    std::string out;
    if (in_range(*this, kMapped)) {
        out = "::ffff:" + embedded_v4(*this, 12).to_string();
    } else {
        std::array<unsigned, 8> h{};
        for (std::size_t i = 0; i < 8; ++i) h[i] = (unsigned{bytes[2 * i]} << 8) | bytes[2 * i + 1];
        std::size_t best = 8, best_len = 0;
        for (std::size_t i = 0; i < 8;) {
            if (h[i] != 0) {
                ++i;
                continue;
            }
            std::size_t j = i;
            while (j < 8 && h[j] == 0) ++j;
            if (j - i > best_len) {
                best = i;
                best_len = j - i;
            }
            i = j;
        }
        if (best_len < 2) best = 8;
        for (std::size_t i = 0; i < 8; ++i) {
            if (i == best) {
                out += "::";
                i += best_len - 1;
                continue;
            }
            if (!out.empty() && out.back() != ':') out += ':';
            out += std::format("{:x}", h[i]);
        }
    }
    if (!scope.empty()) out += "%" + scope;
    return out;
}

std::string IpAddress::url_host() const {
    if (family == Family::v4) return to_string();
    IpAddress plain = *this;
    plain.scope.clear();
    return "[" + plain.to_string() + "]";
}

std::optional<IpAddress> parse_ip(std::string_view text) {
    if (text.empty() || text.size() > kMaxIpText) return std::nullopt;
    if (text.find(':') == std::string_view::npos) {
        if (const auto v4 = parse_v4(text)) return IpAddress::from_v4(*v4);
        return std::nullopt;
    }
    return parse_v6(text);
}

AddressClass classify(const IpAddress& ip) noexcept {
    if (ip.family == F::v6) {
        if (in_range(ip, kMapped) || in_range(ip, kNat64)) return classify(embedded_v4(ip, 12));
        if (in_range(ip, kSixToFour)) return classify(embedded_v4(ip, 2));
        for (const auto& r : kBlockedV6) {
            if (in_range(ip, r)) return r.cls;
        }
        if (!in_range(ip, kGlobalUnicast)) return C::not_global;
        return C::public_unicast;
    }
    for (const auto& r : kBlockedV4) {
        if (in_range(ip, r)) return r.cls;
    }
    return C::public_unicast;
}

std::string_view class_name(AddressClass c) noexcept {
    switch (c) {
        case C::public_unicast: return "public";
        case C::this_network: return "this_network";
        case C::private_network: return "private";
        case C::shared_cgnat: return "cgnat";
        case C::loopback: return "loopback";
        case C::link_local: return "link_local";
        case C::reserved: return "reserved";
        case C::documentation: return "documentation";
        case C::multicast: return "multicast";
        case C::not_global: return "not_global";
    }
    return "unknown";
}

bool is_public_ip(const IpAddress& ip) noexcept { return classify(ip) == C::public_unicast; }

bool is_public_ip(std::string_view text) {
    constexpr std::string_view kSpace = " \t\n\r\f\v";
    const auto b = text.find_first_not_of(kSpace);
    if (b == std::string_view::npos) return false;
    text = text.substr(b, text.find_last_not_of(kSpace) - b + 1);
    while (!text.empty() && (text.front() == '[' || text.front() == ']')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == '[' || text.back() == ']')) text.remove_suffix(1);
    if (const auto pct = text.find('%'); pct != std::string_view::npos) text = text.substr(0, pct);
    const auto ip = parse_ip(text);
    return ip && is_public_ip(*ip);
}

IpAddress unmap_v4(const IpAddress& ip) noexcept {
    if (ip.family == F::v6 && in_range(ip, kMapped)) return embedded_v4(ip, 12);
    return ip;
}

}   // namespace astrala::netclient
