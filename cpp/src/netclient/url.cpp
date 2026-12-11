// Port of astrala/netguard.py: _check_url, _normalize_host, _host_header, _HOST_LABELS_RE, _NUMERIC_LABEL_RE,
// _BLOCKED_SUFFIXES; of Python's urllib.parse.urlsplit (port and bracket rules) and urljoin; and of the "idna"
// codec (RFC 3490 ToASCII) using the system Unicode data (unicode.hpp) for case folding and NFKC. Punycode from RFC 3492 section 6.3.
#include "astrala/netclient/url.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <utility>
#include <vector>

#include "astrala/netclient/address.hpp"
#include "unicode.hpp"

namespace astrala::netclient {
namespace {

constexpr std::size_t kMaxLabel = 63;
constexpr std::size_t kMaxPortDigits = 5;   // after leading zeros are skipped

bool is_alpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
char lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
std::string to_lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = lower(c);
    return out;
}

// Python urlsplit's scheme detection.
std::pair<std::string, std::string_view> split_scheme(std::string_view url) {
    const auto colon = url.find(':');
    if (colon == std::string_view::npos || colon == 0 || !is_alpha(url[0])) return {"", url};
    for (const char c : url.substr(0, colon)) {
        if (!(is_alpha(c) || is_digit(c) || c == '+' || c == '-' || c == '.')) return {"", url};
    }
    return {to_lower(url.substr(0, colon)), url.substr(colon + 1)};
}

struct Parts {
    std::string scheme;
    bool has_netloc = false;
    std::string_view netloc, path, query, fragment;
    bool has_query = false, has_fragment = false;
};

Parts split_url(std::string_view url) {
    Parts p;
    auto [scheme, rest] = split_scheme(url);
    p.scheme = std::move(scheme);
    if (rest.starts_with("//")) {
        rest.remove_prefix(2);
        const auto end = rest.find_first_of("/?#");
        p.has_netloc = true;
        p.netloc = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view() : rest.substr(end);
    }
    if (const auto hash = rest.find('#'); hash != std::string_view::npos) {
        p.fragment = rest.substr(hash + 1);
        p.has_fragment = true;
        rest = rest.substr(0, hash);
    }
    if (const auto q = rest.find('?'); q != std::string_view::npos) {
        p.query = rest.substr(q + 1);
        p.has_query = true;
        rest = rest.substr(0, q);
    }
    p.path = rest;
    return p;
}

bool numeric_label(std::string_view l) noexcept {   // ^(0x[0-9a-f]*|[0-9]+)$
    if (l.starts_with("0x")) {
        return std::ranges::all_of(l.substr(2), [](char c) { return is_digit(c) || (c >= 'a' && c <= 'f'); });
    }
    return !l.empty() && std::ranges::all_of(l, is_digit);
}

bool label_ok(std::string_view l) noexcept {   // [a-z0-9_]([a-z0-9_-]{0,61}[a-z0-9_])?
    if (l.empty() || l.size() > kMaxLabel) return false;
    auto edge = [](char c) { return (c >= 'a' && c <= 'z') || is_digit(c) || c == '_'; };
    if (!edge(l.front()) || !edge(l.back())) return false;
    return std::ranges::all_of(l, [&](char c) { return edge(c) || c == '-'; });
}

std::vector<std::string_view> split_dots(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    while (true) {
        const auto pos = s.find('.', start);
        if (pos == std::string_view::npos) {
            out.push_back(s.substr(start));
            return out;
        }
        out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
}

std::unexpected<Error> blocked(std::string_view message) { return fail("blocked", std::string(message), 403); }

bool is_ascii(std::string_view s) noexcept {
    return std::ranges::all_of(s, [](char c) { return static_cast<unsigned char>(c) < 0x80; });
}

// RFC 3454 table B.1 (commonly mapped to nothing).
bool mapped_to_nothing(char32_t c) noexcept {
    return c == 0x00AD || c == 0x034F || c == 0x1806 || (c >= 0x180B && c <= 0x180D) || (c >= 0x200B && c <= 0x200D) ||
           c == 0x2060 || (c >= 0xFE00 && c <= 0xFE0F) || c == 0xFEFF;
}

// Characters nameprep prohibits (RFC 3491 section 5: spaces, controls, private use, non-characters, surrogates,
// inappropriate for plain text / canonical representation, change display properties).
bool prohibited(char32_t c) noexcept {
    if (c <= 0x20 || (c >= 0x7F && c <= 0x9F)) return true;
    if (c == 0x00A0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200F) || (c >= 0x2028 && c <= 0x202F) || c == 0x205F ||
        c == 0x3000)
        return true;
    if (c >= 0x2060 && c <= 0x206F) return true;
    if ((c >= 0xD800 && c <= 0xDFFF) || (c >= 0xE000 && c <= 0xF8FF) || (c >= 0xFDD0 && c <= 0xFDEF)) return true;
    if ((c & 0xFFFE) == 0xFFFE || (c >= 0xFFF9 && c <= 0xFFFD) || (c >= 0x2FF0 && c <= 0x2FFB)) return true;
    if (c >= 0xF0000) return true;   // planes 15 and 16: private use
    return c == 0x0340 || c == 0x0341 || c == 0xE0001 || (c >= 0xE0020 && c <= 0xE007F);
}

// Folds case and applies NFKC; returns UTF-32 code points. Error on invalid UTF-8.
Result<std::u32string> nameprep_map(std::string_view utf8) {
    if (utf8.size() > kMaxUrlLength) return fail("invalid", "The host name is too long.");
    auto folded = detail::fold_nfkc(utf8);
    if (!folded) return std::unexpected(folded.error());
    std::u32string out;
    for (const char32_t c : *folded) {
        if (!mapped_to_nothing(c)) out.push_back(c);
    }
    // Folding can make text that needs normalizing again (and the reverse); one more NFKC pass is not needed for
    // the characters that reach here because the folded output is already composed by the NFKC step above.
    return out;
}

}   // namespace

Result<std::string> punycode_encode(std::span<const char32_t> input) {
    constexpr std::uint32_t base = 36, tmin = 1, tmax = 26, skew = 38, damp = 700, initial_bias = 72, initial_n = 128;
    constexpr std::size_t kMaxInput = 256;
    if (input.size() > kMaxInput) return fail("invalid", "The label is too long.");
    auto adapt = [](std::uint32_t delta, std::uint32_t numpoints, bool first) {
        delta = first ? delta / damp : delta / 2;
        delta += delta / numpoints;
        std::uint32_t k = 0;
        while (delta > ((base - tmin) * tmax) / 2) {
            delta /= base - tmin;
            k += base;
        }
        return k + (base - tmin + 1) * delta / (delta + skew);
    };
    auto digit = [](std::uint32_t d) { return static_cast<char>(d < 26 ? 'a' + d : '0' + (d - 26)); };
    std::string out;
    for (const char32_t c : input) {
        if (c < 0x80) out.push_back(static_cast<char>(c));
    }
    const auto b = static_cast<std::uint32_t>(out.size());
    std::uint32_t h = b;
    if (b > 0) out.push_back('-');
    std::uint32_t n = initial_n, delta = 0, bias = initial_bias;
    const auto length = static_cast<std::uint32_t>(input.size());
    while (h < length) {
        std::uint32_t m = 0x110000;
        for (const char32_t c : input) {
            if (static_cast<std::uint32_t>(c) >= n && static_cast<std::uint32_t>(c) < m) m = static_cast<std::uint32_t>(c);
        }
        std::uint32_t step = 0;
        if (__builtin_mul_overflow(m - n, h + 1, &step) || __builtin_add_overflow(delta, step, &delta))
            return fail("invalid", "Punycode overflow.");
        n = m;
        for (const char32_t ch : input) {
            const auto c = static_cast<std::uint32_t>(ch);
            if (c < n && __builtin_add_overflow(delta, 1u, &delta)) return fail("invalid", "Punycode overflow.");
            if (c == n) {
                std::uint32_t q = delta;
                for (std::uint32_t k = base;; k += base) {
                    const std::uint32_t t = k <= bias ? tmin : (k >= bias + tmax ? tmax : k - bias);
                    if (q < t) break;
                    out.push_back(digit(t + (q - t) % (base - t)));
                    q = (q - t) / (base - t);
                }
                out.push_back(digit(q));
                bias = adapt(delta, h + 1, h == b);
                delta = 0;
                ++h;
            }
        }
        ++delta;
        ++n;
    }
    return out;
}

Result<std::string> idna_to_ascii(std::string_view host) {
    if (host.size() > kMaxUrlLength) return fail("invalid", "The host name is too long.");
    std::vector<std::string> labels;
    if (is_ascii(host)) {
        for (const auto l : split_dots(host)) labels.push_back(to_lower(l));
    } else {
        auto mapped = nameprep_map(host);
        if (!mapped) return std::unexpected(mapped.error());
        // Label separators: '.', U+3002, U+FF0E, U+FF61 (NFKC already turned U+FF0E into '.').
        std::vector<std::u32string> parts(1);
        for (const char32_t c : *mapped) {
            if (c == U'.' || c == 0x3002 || c == 0xFF0E || c == 0xFF61) {
                parts.emplace_back();
            } else {
                parts.back().push_back(c);
            }
        }
        if (parts.size() > 1 && parts.back().empty()) parts.pop_back();   // a trailing dot
        for (const auto& p : parts) {
            if (std::ranges::any_of(p, prohibited)) return fail("invalid", "The host name has characters that are not allowed.");
            const bool ascii = std::ranges::all_of(p, [](char32_t c) { return c < 0x80; });
            if (ascii) {
                std::string l;
                for (const char32_t c : p) l.push_back(lower(static_cast<char>(c)));
                labels.push_back(std::move(l));
                continue;
            }
            if (p.size() >= 4 && (p[0] == U'x') && (p[1] == U'n') && p[2] == U'-' && p[3] == U'-')
                return fail("invalid", "The host name label has an ACE prefix and is not ASCII.");
            auto enc = punycode_encode(p);
            if (!enc) return std::unexpected(enc.error());
            labels.push_back("xn--" + *enc);
        }
    }
    std::string out;
    for (std::size_t i = 0; i < labels.size(); ++i) {
        const bool last = i + 1 == labels.size();
        if ((labels[i].empty() && !last) || labels[i].size() > kMaxLabel)
            return fail("invalid", "A host name label is empty or too long.");
        if (i > 0) out.push_back('.');
        out += labels[i];
    }
    return out;
}

Result<CheckedUrl> check_url(std::string_view url, std::span<const std::uint16_t> allowed_ports) {
    if (url.empty() || url.size() > kMaxUrlLength) return blocked("The address is missing or too long.");
    for (const char c : url) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 32 || u == 127 || c == '\\') return blocked("The address contains characters that are not allowed.");
    }
    const Parts p = split_url(url);
    // urlsplit / .port validation ("not a valid URL") happens before the scheme check in Python.
    std::string_view hostinfo = p.netloc;
    if (const auto at = hostinfo.rfind('@'); at != std::string_view::npos) hostinfo = hostinfo.substr(at + 1);
    const bool open_br = p.netloc.find('[') != std::string_view::npos;
    const bool close_br = p.netloc.find(']') != std::string_view::npos;
    if (open_br != close_br) return blocked("The address is not a valid URL.");
    std::string_view hostname, port_text;
    bool bracketed = false;
    if (const auto ob = hostinfo.find('['); ob != std::string_view::npos) {
        if (ob != 0) return blocked("The address is not a valid URL.");
        const auto cb = hostinfo.find(']');
        if (cb == std::string_view::npos) return blocked("The address is not a valid URL.");
        hostname = hostinfo.substr(1, cb - 1);
        const auto after = hostinfo.substr(cb + 1);
        if (!after.empty() && after.front() != ':') return blocked("The address is not a valid URL.");
        if (!after.empty()) port_text = after.substr(1);
        bracketed = true;
        const auto ip = parse_ip(hostname);
        if (!ip || ip->is_v4()) return blocked("The address is not a valid URL.");   // IPvFuture is refused too
    } else if (open_br || close_br) {
        return blocked("The address is not a valid URL.");
    } else {
        const auto colon = hostinfo.find(':');
        hostname = hostinfo.substr(0, colon);
        if (colon != std::string_view::npos) port_text = hostinfo.substr(colon + 1);
    }
    std::optional<unsigned> port;
    if (!port_text.empty()) {
        if (!std::ranges::all_of(port_text, is_digit)) return blocked("The address is not a valid URL.");
        auto digits = port_text.substr(std::min(port_text.find_first_not_of('0'), port_text.size()));
        if (digits.size() > kMaxPortDigits) return blocked("The address is not a valid URL.");
        unsigned v = 0;
        for (const char c : digits) v = v * 10u + static_cast<unsigned>(c - '0');
        if (v > 65535) return blocked("The address is not a valid URL.");
        port = v;
    }
    if (p.scheme != "http" && p.scheme != "https") return blocked("Only http:// and https:// addresses can be fetched.");
    if (p.netloc.find('@') != std::string_view::npos) return blocked("Addresses with embedded credentials are not allowed.");
    if (hostname.empty()) return blocked("The address has no host.");
    CheckedUrl out;
    out.scheme = p.scheme;
    out.host = bracketed ? std::string(hostname) : to_lower(hostname);
    if (bracketed) out.host = to_lower(hostname);
    const std::uint16_t def = p.scheme == "https" ? 443 : 80;
    out.port = (port && *port != 0) ? static_cast<std::uint16_t>(*port) : def;
    if (!allowed_ports.empty() && std::ranges::find(allowed_ports, out.port) == allowed_ports.end())
        return blocked(std::format("Port {} is not allowed.", out.port));
    out.target = p.path.empty() ? std::string("/") : std::string(p.path);
    if (!p.query.empty()) out.target += "?" + std::string(p.query);
    return out;
}

Result<NormalizedHost> normalize_host(std::string_view host, HostRules rules) {
    constexpr std::string_view kSpace = " \t\n\r\f\v";
    const auto b = host.find_first_not_of(kSpace);
    host = b == std::string_view::npos ? std::string_view() : host.substr(b, host.find_last_not_of(kSpace) - b + 1);
    std::string h = to_lower(host);
    while (!h.empty() && h.back() == '.') h.pop_back();
    if (h.size() >= 2 && h.front() == '[' && h.back() == ']') h = h.substr(1, h.size() - 2);
    if (h.empty()) return blocked("The address has no host.");
    if (const auto ip = parse_ip(h)) return NormalizedHost{ip->to_string(), true, false};
    if (h.find(':') != std::string::npos || h.find('%') != std::string::npos)
        return blocked("The address is not a valid host.");
    auto ascii = idna_to_ascii(h);
    if (!ascii) return blocked("The address is not a valid host.");
    h = to_lower(*ascii);
    if (h.empty() || h.size() > kMaxHostLength) return blocked("The address is not a valid host.");
    const auto labels = split_dots(h);
    if (!std::ranges::all_of(labels, label_ok)) return blocked("The address is not a valid host.");
    const bool numeric = numeric_label(labels.back()) || std::ranges::all_of(labels, numeric_label);
    if (rules == HostRules::strict) {
        if (numeric) return blocked("Numeric host forms other than a plain IP address are not allowed.");
        constexpr std::array<std::string_view, 8> kSuffixes = {".localhost", ".local", ".internal", ".lan",
                                                               ".home", ".corp", ".intranet", ".home.arpa"};
        if (h == "localhost" || std::ranges::any_of(kSuffixes, [&](std::string_view s) { return h.ends_with(s); }))
            return blocked("That host is on a private network.");
    }
    return NormalizedHost{h, false, numeric};
}

std::string url_join(std::string_view base, std::string_view ref) {
    if (base.empty()) return std::string(ref);
    if (ref.empty()) return std::string(base);
    const Parts bp = split_url(base);
    Parts rp = split_url(ref);
    if (rp.scheme.empty()) rp.scheme = bp.scheme;
    const bool relative_scheme = bp.scheme == "http" || bp.scheme == "https" || bp.scheme.empty();
    if (rp.scheme != bp.scheme || !relative_scheme) return std::string(ref);
    auto unsplit = [](std::string_view scheme, std::string_view netloc, std::string path, std::string_view query,
                      bool has_query, std::string_view fragment, bool has_fragment) {
        std::string out;
        if (!scheme.empty()) out += std::string(scheme) + ":";
        if (!path.empty() && path.front() != '/') path = "/" + path;
        out += "//" + std::string(netloc) + path;
        if (has_query && !query.empty()) out += "?" + std::string(query);
        if (has_fragment && !fragment.empty()) out += "#" + std::string(fragment);
        return out;
    };
    if (rp.has_netloc && !rp.netloc.empty())
        return unsplit(rp.scheme, rp.netloc, std::string(rp.path), rp.query, rp.has_query, rp.fragment, rp.has_fragment);
    const std::string_view netloc = bp.netloc;
    if (rp.path.empty()) {
        const bool use_base_query = rp.query.empty();
        return unsplit(rp.scheme, netloc, std::string(bp.path), use_base_query ? bp.query : rp.query,
                       use_base_query ? bp.has_query : rp.has_query, rp.fragment, rp.has_fragment);
    }
    auto split_slash = [](std::string_view s) {
        std::vector<std::string> out;
        std::size_t start = 0;
        while (true) {
            const auto pos = s.find('/', start);
            if (pos == std::string_view::npos) {
                out.emplace_back(s.substr(start));
                return out;
            }
            out.emplace_back(s.substr(start, pos - start));
            start = pos + 1;
        }
    };
    std::vector<std::string> segments;
    if (rp.path.front() == '/') {
        segments = split_slash(rp.path);
    } else {
        auto base_parts = split_slash(bp.path);
        if (!base_parts.back().empty()) base_parts.pop_back();
        segments = base_parts;
        for (auto& s : split_slash(rp.path)) segments.push_back(std::move(s));
        if (segments.size() > 2) {   // segments[1:-1] = filter(None, segments[1:-1])
            std::vector<std::string> kept{segments.front()};
            for (std::size_t i = 1; i + 1 < segments.size(); ++i) {
                if (!segments[i].empty()) kept.push_back(segments[i]);
            }
            kept.push_back(segments.back());
            segments = std::move(kept);
        }
    }
    std::vector<std::string> resolved;
    for (const auto& seg : segments) {
        if (seg == "..") {
            if (!resolved.empty()) resolved.pop_back();
        } else if (seg != ".") {
            resolved.push_back(seg);
        }
    }
    if (segments.back() == "." || segments.back() == "..") resolved.emplace_back();
    std::string path;
    for (std::size_t i = 0; i < resolved.size(); ++i) {
        if (i > 0) path += '/';
        path += resolved[i];
    }
    if (path.empty()) path = "/";
    return unsplit(rp.scheme, netloc, path, rp.query, rp.has_query, rp.fragment, rp.has_fragment);
}

std::string host_header(std::string_view name, std::uint16_t port, std::string_view scheme, bool literal) {
    std::string h = literal && name.find(':') != std::string_view::npos ? "[" + std::string(name) + "]" : std::string(name);
    const std::uint16_t def = scheme == "https" ? 443 : 80;
    return port == def ? h : std::format("{}:{}", h, port);
}

std::string encode_target(std::string_view target) {
    constexpr std::string_view kUnsafe = "\"<>\\^`{|}";
    std::string out;
    out.reserve(target.size());
    for (const char c : target) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u >= 0x7F || kUnsafe.find(c) != std::string_view::npos) {
            out += std::format("%{:02X}", u);
        } else {
            out.push_back(c);
        }
    }
    return out;
}

}   // namespace astrala::netclient
