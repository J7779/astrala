// Python behaviours the dataops port needs to match byte for byte: str slicing by code points, repr(str), str(value),
// int(value), json.dumps variants, dataops._fold (NFKC + casefold through CoreFoundation, Cf characters dropped),
// media._safe_user, time.strftime. Python sources: astrala/dataops.py, astrala/media.py.
#include <format>
#if ASTRALA_MACOS
#include <CoreFoundation/CoreFoundation.h>
#else
#define U_SHOW_CPLUSPLUS_API 0
#include <unicode/unorm2.h>
#include <unicode/ustring.h>

#include <cstdint>
#include <optional>
#include <utility>
#endif

#include <array>
#include <chrono>
#include <cmath>
#include <ctime>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "astrala/crypto/hash.hpp"
#include "dataops.hpp"
#include "osfile.hpp"

namespace astrala::feat_dataops {

Error backup_error(std::string message) { return Error{"backup", std::move(message), 400}; }

Json Options::parts() const {
    return Json::object({{"knowledge", knowledge}, {"uploads", uploads}, {"images", images}, {"lora", lora}});
}

void Progress::step(std::uint64_t n, std::string_view new_stage) {
    done += n;
    if (!new_stage.empty()) stage = std::string(new_stage);
    if (cb) cb(*this);
}

namespace py {

namespace {

// Decodes one UTF-8 sequence at i (invalid bytes count as one U+FFFD-like unit, as surrogateescape would).
char32_t decode_at(std::string_view s, std::size_t& i) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    auto cont = [&](std::size_t k) -> int {
        if (i + k >= s.size()) return -1;
        const auto b = static_cast<unsigned char>(s[i + k]);
        return (b & 0xC0) == 0x80 ? (b & 0x3F) : -1;
    };
    if (b0 < 0x80) {
        ++i;
        return b0;
    }
    if (b0 >= 0xC2 && b0 < 0xE0) {
        const int c1 = cont(1);
        if (c1 >= 0) {
            i += 2;
            return static_cast<char32_t>(((b0 & 0x1F) << 6) | c1);
        }
    } else if (b0 >= 0xE0 && b0 < 0xF0) {
        const int c1 = cont(1), c2 = cont(2);
        if (c1 >= 0 && c2 >= 0) {
            const auto cp = static_cast<char32_t>(((b0 & 0x0F) << 12) | (c1 << 6) | c2);
            if (cp >= 0x800 && (cp < 0xD800 || cp > 0xDFFF)) {
                i += 3;
                return cp;
            }
        }
    } else if (b0 >= 0xF0 && b0 < 0xF5) {
        const int c1 = cont(1), c2 = cont(2), c3 = cont(3);
        if (c1 >= 0 && c2 >= 0 && c3 >= 0) {
            const auto cp = static_cast<char32_t>(((b0 & 0x07) << 18) | (c1 << 12) | (c2 << 6) | c3);
            if (cp >= 0x10000 && cp <= 0x10FFFF) {
                i += 4;
                return cp;
            }
        }
    }
    ++i;
    return 0xDC00 + b0;   // lone byte (surrogateescape)
}

void encode(std::string& out, char32_t cp) {
    if (cp >= 0xDC80 && cp <= 0xDCFF) {
        out.push_back(static_cast<char>(cp - 0xDC00));
    } else if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// unicodedata.category(ch) == "Cf" (Python 3.14 tables, generated once with unicodedata).
constexpr std::array<std::pair<char32_t, char32_t>, 21> kCf{{
    {0xAD, 0xAD}, {0x600, 0x605}, {0x61C, 0x61C}, {0x6DD, 0x6DD}, {0x70F, 0x70F}, {0x890, 0x891}, {0x8E2, 0x8E2},
    {0x180E, 0x180E}, {0x200B, 0x200F}, {0x202A, 0x202E}, {0x2060, 0x2064}, {0x2066, 0x206F}, {0xFEFF, 0xFEFF},
    {0xFFF9, 0xFFFB}, {0x110BD, 0x110BD}, {0x110CD, 0x110CD}, {0x13430, 0x1343F}, {0x1BCA0, 0x1BCA3},
    {0x1D173, 0x1D17A}, {0xE0001, 0xE0001}, {0xE0020, 0xE007F},
}};

bool is_cf(char32_t c) noexcept {
    for (const auto& [a, b] : kCf) {
        if (c >= a && c <= b) return true;
    }
    return false;
}

#if ASTRALA_MACOS
struct CfDeleter {
    void operator()(const void* p) const noexcept {
        if (p != nullptr) CFRelease(p);
    }
};
using CfMutableString = std::unique_ptr<std::remove_pointer_t<CFMutableStringRef>, CfDeleter>;

// NFKC (and casefold) through CoreFoundation; nullopt when CF cannot take the text (invalid UTF-8).
std::optional<std::string> cf_transform(std::string_view s, bool casefold) {
    if (s.empty()) return std::string();
    if (!std::in_range<CFIndex>(s.size())) return std::nullopt;
    const auto* bytes = reinterpret_cast<const UInt8*>(s.data());   // C API boundary: CF takes UInt8 bytes
    std::unique_ptr<std::remove_pointer_t<CFStringRef>, CfDeleter> src(
        CFStringCreateWithBytes(kCFAllocatorDefault, bytes, static_cast<CFIndex>(s.size()), kCFStringEncodingUTF8, false));
    if (!src) return std::nullopt;
    CfMutableString m(CFStringCreateMutableCopy(kCFAllocatorDefault, 0, src.get()));
    if (!m) return std::nullopt;
    if (casefold) CFStringFold(m.get(), kCFCompareCaseInsensitive, nullptr);
    CFStringNormalize(m.get(), kCFStringNormalizationFormKC);
    const CFIndex len = CFStringGetLength(m.get());
    const CFIndex max = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8);
    if (max < 0) return std::nullopt;
    std::vector<char> buf(static_cast<std::size_t>(max) + 1);
    CFIndex used = 0;
    CFStringGetBytes(m.get(), CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false,
                     reinterpret_cast<UInt8*>(buf.data()), max, &used);   // C API boundary
    return std::string(buf.data(), static_cast<std::size_t>(used));
}
#else
// NFKC (and casefold) through ICU: full case folding (as CFStringFold with kCFCompareCaseInsensitive and Python's
// str.casefold), then NFKC; nullopt when the text is not valid UTF-8.
std::optional<std::string> cf_transform(std::string_view s, bool casefold) {
    if (s.empty()) return std::string();
    if (!std::in_range<std::int32_t>(s.size())) return std::nullopt;
    UErrorCode st = U_ZERO_ERROR;
    std::int32_t n16 = 0;
    u_strFromUTF8(nullptr, 0, &n16, s.data(), static_cast<std::int32_t>(s.size()), &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return std::nullopt;
    std::u16string u(static_cast<std::size_t>(n16), u'\0');
    st = U_ZERO_ERROR;
    u_strFromUTF8(u.data(), n16, nullptr, s.data(), static_cast<std::int32_t>(s.size()), &st);
    if (U_FAILURE(st)) return std::nullopt;
    if (casefold) {
        st = U_ZERO_ERROR;
        const std::int32_t need = u_strFoldCase(nullptr, 0, u.data(), n16, U_FOLD_CASE_DEFAULT, &st);
        if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return std::nullopt;
        std::u16string folded(static_cast<std::size_t>(need), u'\0');
        st = U_ZERO_ERROR;
        (void)u_strFoldCase(folded.data(), need, u.data(), n16, U_FOLD_CASE_DEFAULT, &st);
        if (U_FAILURE(st)) return std::nullopt;
        u = std::move(folded);
        n16 = need;
    }
    st = U_ZERO_ERROR;
    const UNormalizer2* nfkc = unorm2_getNFKCInstance(&st);
    if (U_FAILURE(st) || nfkc == nullptr) return std::nullopt;
    const std::int32_t need = unorm2_normalize(nfkc, u.data(), n16, nullptr, 0, &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return std::nullopt;
    std::u16string norm(static_cast<std::size_t>(need), u'\0');
    st = U_ZERO_ERROR;
    (void)unorm2_normalize(nfkc, u.data(), n16, norm.data(), need, &st);
    if (U_FAILURE(st)) return std::nullopt;
    std::int32_t n8 = 0;
    st = U_ZERO_ERROR;
    u_strToUTF8(nullptr, 0, &n8, norm.data(), need, &st);
    if (st != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(st)) return std::nullopt;
    std::string out(static_cast<std::size_t>(n8), '\0');
    st = U_ZERO_ERROR;
    u_strToUTF8(out.data(), n8, nullptr, norm.data(), need, &st);
    if (U_FAILURE(st)) return std::nullopt;
    return out;
}
#endif

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

}   // namespace

std::string head(std::string_view s, std::size_t code_points) {
    std::size_t i = 0, n = 0;
    while (i < s.size() && n < code_points) {
        (void)decode_at(s, i);
        ++n;
    }
    return std::string(s.substr(0, i));
}

std::string repr(std::string_view s) {
    const bool has_single = s.find('\'') != std::string_view::npos;
    const bool has_double = s.find('"') != std::string_view::npos;
    const char q = (has_single && !has_double) ? '"' : '\'';
    std::string out(1, q);
    std::size_t i = 0;
    while (i < s.size()) {
        const char32_t c = decode_at(s, i);
        if (c == '\\') out += "\\\\";
        else if (c == static_cast<char32_t>(q)) out += std::string("\\") + q;
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 0xDC80 && c <= 0xDCFF) out += std::format("\\udc{:02x}", static_cast<unsigned>(c - 0xDC00));
        else if (c < 0x20 || c == 0x7F || (c >= 0x80 && c < 0xA0)) out += std::format("\\x{:02x}", static_cast<unsigned>(c));
        else if (is_cf(c) || c == 0x2028 || c == 0x2029) out += c > 0xFFFF ? std::format("\\U{:08x}", static_cast<unsigned>(c)) : std::format("\\u{:04x}", static_cast<unsigned>(c));
        else encode(out, c);
    }
    out.push_back(q);
    return out;
}

namespace {
std::string repr_value(const Json& v) {
    if (v.is_string()) return repr(v.str());
    if (v.is_array()) {
        std::string out = "[";
        bool first = true;
        for (const Json& x : v.items()) {
            if (!first) out += ", ";
            first = false;
            out += repr_value(x);
        }
        return out + "]";
    }
    if (v.is_object()) {
        std::string out = "{";
        bool first = true;
        for (const auto& [k, x] : v.members()) {
            if (!first) out += ", ";
            first = false;
            out += repr(k) + ": " + repr_value(x);
        }
        return out + "}";
    }
    return str(v);
}
}   // namespace

std::string str(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return std::to_string(v.int_or(0));
        case Json::Kind::real: return python_float_repr(v.double_or(0), false);
        case Json::Kind::string: return v.str();
        default: return repr_value(v);
    }
}

bool is_int(const Json& v) noexcept { return v.is_int() || v.is_bool(); }

std::optional<std::int64_t> to_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.kind() == Json::Kind::real) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) >= 9.2e18) return std::nullopt;
        return static_cast<std::int64_t>(std::trunc(d));
    }
    if (!v.is_string()) return std::nullopt;
    std::string_view s = v.str();
    auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    bool neg = false;
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) {
        neg = s.front() == '-';
        s.remove_prefix(1);
    }
    if (s.empty()) return std::nullopt;
    std::int64_t out = 0;
    bool prev_digit = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '_') {
            if (!prev_digit || i + 1 >= s.size()) return std::nullopt;
            prev_digit = false;
            continue;
        }
        if (c < '0' || c > '9') return std::nullopt;
        if (__builtin_mul_overflow(out, 10, &out) || __builtin_add_overflow(out, c - '0', &out)) return std::nullopt;
        prev_digit = true;
    }
    if (!prev_digit) return std::nullopt;
    return neg ? -out : out;
}

std::string dumps(const Json& v) { return python_json_dumps(v); }
std::string dumps_sorted(const Json& v) { return python_json_dumps(v, PythonDumpOptions{.sort_keys = true}); }
std::string dumps_utf8(const Json& v, int indent) {
    return python_json_dumps(v, PythonDumpOptions{.ensure_ascii = false, .indent = indent});
}

std::string fold(std::string_view name) {
    std::string s;
    if (auto a = cf_transform(name, false)) s = std::move(*a);
    else s = std::string(name);
    std::string kept;
    std::size_t i = 0;
    while (i < s.size()) {
        const char32_t c = decode_at(s, i);
        if (!is_cf(c)) encode(kept, c);
    }
    std::string out;
    if (auto b = cf_transform(kept, true)) out = std::move(*b);
    else out = ascii_lower(kept);
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    return out;
}

std::string safe_user(std::string_view user) {
    std::string u = user.empty() ? std::string("owner") : std::string(user);
    std::string_view core = u;
    if (core.ends_with('\n')) core.remove_suffix(1);   // re.match with '$' accepts one trailing newline
    bool ok = !core.empty() && core.size() <= 80;
    for (const char c : core) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')) ok = false;
    }
    if (ok && u != "." && u != "..") return u;
    return "u-" + crypto::sha256_hex(u).substr(0, 24);
}

std::string strftime_local(const char* fmt, double t) {
    const auto tt = static_cast<std::time_t>(t);
    const std::tm tm = osf::local_tm(tt);
    std::array<char, 128> buf{};
    const std::size_t n = std::strftime(buf.data(), buf.size(), fmt, &tm);
    return std::string(buf.data(), n);
}

double now() noexcept {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string cp437_decode(std::string_view bytes) {
    static constexpr std::array<char32_t, 128> kHigh{
        0xC7, 0xFC, 0xE9, 0xE2, 0xE4, 0xE0, 0xE5, 0xE7, 0xEA, 0xEB, 0xE8, 0xEF, 0xEE, 0xEC, 0xC4, 0xC5, 0xC9, 0xE6, 0xC6,
        0xF4, 0xF6, 0xF2, 0xFB, 0xF9, 0xFF, 0xD6, 0xDC, 0xA2, 0xA3, 0xA5, 0x20A7, 0x192, 0xE1, 0xED, 0xF3, 0xFA, 0xF1,
        0xD1, 0xAA, 0xBA, 0xBF, 0x2310, 0xAC, 0xBD, 0xBC, 0xA1, 0xAB, 0xBB, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524,
        0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510, 0x2514, 0x2534, 0x252C,
        0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567, 0x2568,
        0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590,
        0x2580, 0x3B1, 0xDF, 0x393, 0x3C0, 0x3A3, 0x3C3, 0xB5, 0x3C4, 0x3A6, 0x398, 0x3A9, 0x3B4, 0x221E, 0x3C6, 0x3B5,
        0x2229, 0x2261, 0xB1, 0x2265, 0x2264, 0x2320, 0x2321, 0xF7, 0x2248, 0xB0, 0x2219, 0xB7, 0x221A, 0x207F, 0xB2,
        0x25A0, 0xA0};
    std::string out;
    for (const char ch : bytes) {
        const auto b = static_cast<unsigned char>(ch);
        encode(out, b < 0x80 ? char32_t{b} : kHigh[b - 0x80]);
    }
    return out;
}

}   // namespace py
}   // namespace astrala::feat_dataops
