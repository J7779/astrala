// Ports: astrala/auth/service.py (safe_next, _passive, _bucket), astrala/auth/sessions.py (hash_token),
// astrala/auth/users.py (normalize_email, _clean_name), astrala/auth/routes.py (public_sso_code, _loggable,
// LOGIN_NOTICES, LOGIN_ERRORS), astrala/auth/schema.py (ensure_schema, ensure_owner), astrala/auth/errors.py.
#if ASTRALA_MACOS
#include <CoreFoundation/CoreFoundation.h>
#else
#include <unicode/uchar.h>
#include <unicode/ustring.h>
#endif

#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/crypto/hash.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "internal.hpp"

namespace astrala::feat_auth {

#include "schema.sql.inc"

namespace {

// Decodes one code point at `i` (advancing it). Invalid bytes decode as U+FFFD and advance one byte.
char32_t next_cp(std::string_view s, std::size_t& i) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    auto cont = [&](std::size_t k) -> int {
        if (i + k >= s.size()) return -1;
        const auto b = static_cast<unsigned char>(s[i + k]);
        return (b & 0xC0U) == 0x80U ? static_cast<int>(b & 0x3FU) : -1;
    };
    if (b0 < 0x80U) { ++i; return b0; }
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
        const int c1 = cont(1);
        if (c1 >= 0) { i += 2; return static_cast<char32_t>(((b0 & 0x1FU) << 6) | static_cast<unsigned>(c1)); }
    } else if (b0 >= 0xE0U && b0 <= 0xEFU) {
        const int c1 = cont(1), c2 = cont(2);
        if (c1 >= 0 && c2 >= 0) {
            const char32_t cp = ((b0 & 0x0FU) << 12) | (static_cast<unsigned>(c1) << 6) | static_cast<unsigned>(c2);
            if (cp >= 0x800 && (cp < 0xD800 || cp > 0xDFFF)) { i += 3; return cp; }
        }
    } else if (b0 >= 0xF0U && b0 <= 0xF4U) {
        const int c1 = cont(1), c2 = cont(2), c3 = cont(3);
        if (c1 >= 0 && c2 >= 0 && c3 >= 0) {
            const char32_t cp = ((b0 & 0x07U) << 18) | (static_cast<unsigned>(c1) << 12) | (static_cast<unsigned>(c2) << 6) |
                                static_cast<unsigned>(c3);
            if (cp >= 0x10000 && cp <= 0x10FFFF) { i += 4; return cp; }
        }
    }
    ++i;
    return 0xFFFD;
}

void put_cp(std::string& out, char32_t cp) {
    const auto c = static_cast<std::uint32_t>(cp);
    if (c < 0x80) {
        out.push_back(static_cast<char>(c));
    } else if (c < 0x800) {
        out.push_back(static_cast<char>(0xC0U | (c >> 6)));
        out.push_back(static_cast<char>(0x80U | (c & 0x3FU)));
    } else if (c < 0x10000) {
        out.push_back(static_cast<char>(0xE0U | (c >> 12)));
        out.push_back(static_cast<char>(0x80U | ((c >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (c & 0x3FU)));
    } else {
        out.push_back(static_cast<char>(0xF0U | (c >> 18)));
        out.push_back(static_cast<char>(0x80U | ((c >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((c >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (c & 0x3FU)));
    }
}

bool valid_utf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t before = i;
        const char32_t cp = next_cp(s, i);
        if (cp == 0xFFFD && !(i - before == 3 && s.substr(before, 3) == "\xEF\xBF\xBD")) return false;
    }
    return true;
}

// Python str.isspace() code points (what str.strip() removes).
bool py_space(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

#if ASTRALA_MACOS
// Owner of one CoreFoundation object.
struct CfRelease {
    void operator()(CFTypeRef r) const noexcept { if (r != nullptr) CFRelease(r); }
};
template <class T>
using CfPtr = std::unique_ptr<std::remove_pointer_t<T>, CfRelease>;
#else
// Unicode lower case through ICU (root locale, full case mapping, as CFStringLowercase with no locale); nullopt on
// any ICU failure (the caller then falls back to ASCII lower case, as the CoreFoundation path does).
std::optional<std::string> icu_lower(std::string_view text) {
    if (text.size() > static_cast<std::size_t>(INT32_MAX / 4)) return std::nullopt;
    const auto n = static_cast<std::int32_t>(text.size());
    UErrorCode err = U_ZERO_ERROR;
    std::int32_t n16 = 0;
    u_strFromUTF8(nullptr, 0, &n16, text.data(), n, &err);
    if (err != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(err)) return std::nullopt;
    std::u16string wide(static_cast<std::size_t>(n16), u'\0');
    err = U_ZERO_ERROR;
    u_strFromUTF8(wide.data(), n16, nullptr, text.data(), n, &err);
    if (U_FAILURE(err)) return std::nullopt;
    std::u16string low(wide.size() + 16, u'\0');
    err = U_ZERO_ERROR;
    std::int32_t got = u_strToLower(low.data(), static_cast<std::int32_t>(low.size()), wide.data(), n16, "", &err);
    if (err == U_BUFFER_OVERFLOW_ERROR) {
        low.assign(static_cast<std::size_t>(got), u'\0');
        err = U_ZERO_ERROR;
        got = u_strToLower(low.data(), got, wide.data(), n16, "", &err);
    }
    if (U_FAILURE(err)) return std::nullopt;
    std::int32_t n8 = 0;
    err = U_ZERO_ERROR;
    u_strToUTF8(nullptr, 0, &n8, low.data(), got, &err);
    if (err != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(err)) return std::nullopt;
    std::string out(static_cast<std::size_t>(n8), '\0');
    err = U_ZERO_ERROR;
    u_strToUTF8(out.data(), n8, nullptr, low.data(), got, &err);
    if (U_FAILURE(err)) return std::nullopt;
    return out;
}
#endif

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return out;
}

bool is_label_char(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }

constexpr std::string_view kLocalChars = "abcdefghijklmnopqrstuvwxyz0123456789.!#$%&'*+/=?^_`{|}~-";

// users._EMAIL_RE on an already lower-cased value.
bool email_shape_ok(std::string_view v) noexcept {
    const auto at = v.find('@');
    if (at == std::string_view::npos || at == 0 || at > 64) return false;
    for (char c : v.substr(0, at)) {
        if (kLocalChars.find(c) == std::string_view::npos) return false;
    }
    std::string_view domain = v.substr(at + 1);
    std::size_t labels = 0;
    while (true) {
        const auto dot = domain.find('.');
        const std::string_view label = domain.substr(0, dot);
        if (label.empty() || label.size() > 63 || !is_label_char(label.front()) || !is_label_char(label.back())) return false;
        for (char c : label) {
            if (!is_label_char(c) && c != '-') return false;
        }
        ++labels;
        if (dot == std::string_view::npos) break;
        domain = domain.substr(dot + 1);
    }
    return labels >= 2;
}

}   // namespace

// ------------------------------------------------------------------------------------------------ errors
AuthError internal_error(const Error& error) {
    (void)error;   // never shown: it may name database internals
    return AuthError{"internal", "Internal Server Error", 500, 0};
}

// ------------------------------------------------------------------------------------------------ text
std::string py_lower(std::string_view text) {
    if (text.empty()) return {};
    bool ascii = true;
    for (char c : text) {
        if (static_cast<unsigned char>(c) >= 0x80U) { ascii = false; break; }
    }
#if !ASTRALA_MACOS
    if (ascii || !valid_utf8(text)) return ascii_lower(text);
    if (auto low = icu_lower(text)) return std::move(*low);
    return ascii_lower(text);
#else
    if (ascii || !valid_utf8(text) || !std::in_range<CFIndex>(text.size())) return ascii_lower(text);
    CfPtr<CFStringRef> str(CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(text.data()),   // C API boundary
                                                   static_cast<CFIndex>(text.size()), kCFStringEncodingUTF8, false));
    if (!str) return ascii_lower(text);
    CfPtr<CFMutableStringRef> m(CFStringCreateMutableCopy(kCFAllocatorDefault, 0, str.get()));
    if (!m) return ascii_lower(text);
    CFStringLowercase(m.get(), nullptr);
    const CFIndex len = CFStringGetLength(m.get());
    CFIndex needed = 0;
    CFStringGetBytes(m.get(), CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false, nullptr, 0, &needed);
    if (needed < 0) return ascii_lower(text);
    std::string out(static_cast<std::size_t>(needed), '\0');
    CFIndex used = 0;
    CFStringGetBytes(m.get(), CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false,
                     reinterpret_cast<UInt8*>(out.data()), needed, &used);   // C API boundary
    out.resize(static_cast<std::size_t>(used < 0 ? 0 : used));
    return out;
#endif
}

std::string py_strip(std::string_view text) {
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t i = start;
        if (!py_space(next_cp(text, i))) break;
        start = i;
    }
    std::size_t end = text.size();
    while (end > start) {
        std::size_t back = end - 1;
        while (back > start && (static_cast<unsigned char>(text[back]) & 0xC0U) == 0x80U) --back;
        std::size_t i = back;
        const char32_t cp = next_cp(text, i);
        if (i != end || !py_space(cp)) break;
        end = back;
    }
    return std::string(text.substr(start, end - start));
}

namespace detail {

Json value_json(const db::Value& v) {
    switch (v.type()) {
        case db::Type::integer: return Json(static_cast<long long>(*v.as_int()));
        case db::Type::real: return Json(*v.as_double());
        case db::Type::text: return Json(*v.as_text());
        case db::Type::null:
        case db::Type::blob: break;
    }
    return Json(nullptr);
}

std::size_t utf8_len(std::string_view s) noexcept {
    std::size_t n = 0;
    for (char c : s) {
        if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U) ++n;
    }
    return n;
}

std::string utf8_prefix(std::string_view s, std::size_t n) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0U) != 0x80U) {
            if (count == n) return std::string(s.substr(0, i));
            ++count;
        }
    }
    return std::string(s);
}

std::string latin1_to_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) put_cp(out, static_cast<char32_t>(static_cast<unsigned char>(c)));
    return out;
}

std::string quote_all(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        const auto b = static_cast<unsigned char>(c);
        if ((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9') || b == '_' || b == '.' || b == '-' || b == '~') {
            out.push_back(c);
        } else {
            out += std::format("%{:02X}", static_cast<unsigned>(b));
        }
    }
    return out;
}

bool py_printable(char32_t cp) noexcept {
    if (cp == U' ') return true;
    if (cp < 0x20 || (cp >= 0x7F && cp <= 0xA0) || cp == 0xAD) return false;
    if ((cp >= 0xE000 && cp <= 0xF8FF) || (cp >= 0xF0000)) return false;               // Co (and planes 15/16)
    if (cp >= 0xD800 && cp <= 0xDFFF) return false;                                     // Cs
    if (cp < 0x80) return true;
#if !ASTRALA_MACOS
    // The same classes through ICU: Cc, Cf (CoreFoundation's control set), Zs, Zl, Zp (whitespace and newline),
    // Cn (unassigned).
    switch (u_charType(static_cast<UChar32>(cp))) {
        case U_CONTROL_CHAR:
        case U_FORMAT_CHAR:
        case U_SPACE_SEPARATOR:
        case U_LINE_SEPARATOR:
        case U_PARAGRAPH_SEPARATOR:
        case U_UNASSIGNED:
            return false;
        default:
            return true;
    }
#else
    static CFCharacterSetRef control = CFCharacterSetGetPredefined(kCFCharacterSetControl);       // Cc, Cf
    static CFCharacterSetRef space = CFCharacterSetGetPredefined(kCFCharacterSetWhitespaceAndNewline);   // Zs Zl Zp
    static CFCharacterSetRef illegal = CFCharacterSetGetPredefined(kCFCharacterSetIllegal);       // Cn
    const auto c = static_cast<UTF32Char>(cp);
    return !CFCharacterSetIsLongCharacterMember(control, c) && !CFCharacterSetIsLongCharacterMember(space, c) &&
           !CFCharacterSetIsLongCharacterMember(illegal, c);
#endif
}

std::string json_str(const Json& data, std::string_view key, std::string_view fallback) {
    const Json* v = data.find(key);
    if (v == nullptr || !v->is_string()) return std::string(fallback);
    return v->str();
}

std::string py_str(const Json& v) {
    if (v.is_string()) return v.str();
    if (v.is_int()) return std::to_string(v.int_or(0));
    if (v.is_bool()) return v.bool_or(false) ? "True" : "False";
    return v.dump();   // never 6 plain digits: floats keep their '.', containers their brackets
}

std::string retry_after_header(double seconds) {
    const double up = seconds + 0.999;
    std::int64_t whole = 1;
    if (std::isfinite(up) && up < 9.0e15) whole = static_cast<std::int64_t>(up);
    else if (std::isfinite(up)) whole = std::numeric_limits<std::int64_t>::max();
    return std::to_string(whole < 1 ? 1 : whole);
}

}   // namespace detail

// ------------------------------------------------------------------------------------------------ pure helpers
std::string safe_next(std::optional<std::string_view> value, std::string_view fallback) {
    if (!value || value->empty()) return std::string(fallback);
    const std::string_view v = *value;
    if (!valid_utf8(v) || detail::utf8_len(v) > kMaxNextChars) return std::string(fallback);
    if (v.front() != '/' || v.starts_with("//")) return std::string(fallback);
    for (char c : v) {
        const auto b = static_cast<unsigned char>(c);
        if (c == '\\' || b < 32 || b == 127) return std::string(fallback);
    }
    // urlsplit: no scheme or netloc is possible for a value starting with one '/'; the path ends at '?' or '#'.
    const std::string path = std::string(v.substr(0, v.find_first_of("?#"))) + "/";
    // (path.startswith("//") cannot hold here: the path is a prefix of a value that does not start with "//".)
    if (path.find("/../") != std::string::npos || path.find("/./") != std::string::npos) {
        return std::string(fallback);
    }
    return std::string(v);
}

bool idle_header_is_passive(std::optional<std::string_view> value) noexcept {
    if (!value || value->empty() || value->size() > kIdleHeaderMaxChars) return false;
    std::int64_t n = 0;
    for (char c : *value) {
        if (c < '0' || c > '9') return false;
        n = n * 10 + (c - '0');   // at most 12 digits: no overflow
    }
    return n >= kPassiveAfterS;
}

std::string hash_token(std::string_view raw) { return crypto::sha256_hex(raw); }

std::string rate_bucket(std::string_view kind, std::string_view value) {
    return std::format("{}:{}", kind, crypto::sha256_hex(value).substr(0, 32));
}

AuthResult<std::string> normalize_email(const Json& email) {
    const AuthError bad{"invalid_email", "Enter a valid email address.", 400, 0};
    if (!email.is_string()) return std::unexpected(bad);
    std::string value = py_lower(py_strip(email.str()));
    if (detail::utf8_len(value) > kMaxEmailChars || value.find("..") != std::string::npos || !email_shape_ok(value)) {
        return std::unexpected(bad);
    }
    return value;
}

std::string clean_name(const Json& name, std::string_view fallback) {
    if (!name.is_string()) return std::string(fallback);
    const std::string& s = name.str();
    std::string kept;
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t before = i;
        const char32_t cp = next_cp(s, i);
        if (cp == 0xFFFD && s.substr(before, i - before) != "\xEF\xBF\xBD") continue;   // invalid bytes dropped
        if (detail::py_printable(cp)) kept.append(s, before, i - before);
    }
    std::string out = detail::utf8_prefix(py_strip(kept), kMaxNameChars);
    return out.empty() ? std::string(fallback) : out;
}

std::string_view public_sso_code(std::string_view code) noexcept {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 11> kMap{{
        {"provider_error", "provider_error"}, {"email_unverified", "email_unverified"}, {"email_required", "email_required"},
        {"domain_not_allowed", "not_permitted"}, {"tenant_not_allowed", "not_permitted"},
        {"not_provisioned", "no_account"}, {"link_refused", "no_account"}, {"account_disabled", "no_account"},
        {"provider_unreachable", "provider_unreachable"}, {"provider_misconfigured", "provider_unreachable"},
        {"rate_limited", "rate_limited"},
    }};
    for (const auto& [k, v] : kMap) {
        if (k == code) return v;
    }
    return "failed";
}

std::string loggable(std::string_view value, std::size_t limit) {
    const std::string cut = detail::utf8_prefix(value, limit);
    std::vector<char32_t> cps;
    for (std::size_t i = 0; i < cut.size();) cps.push_back(next_cp(cut, i));
    bool has_single = false, has_double = false;
    for (char32_t c : cps) {
        has_single = has_single || c == U'\'';
        has_double = has_double || c == U'"';
    }
    const char quote = (has_single && !has_double) ? '"' : '\'';
    std::string out(1, quote);
    for (char32_t c : cps) {
        const auto u = static_cast<std::uint32_t>(c);
        if (c == U'\\') out += "\\\\";
        else if (u == static_cast<unsigned char>(quote)) { out.push_back('\\'); out.push_back(quote); }
        else if (c == U'\n') out += "\\n";
        else if (c == U'\r') out += "\\r";
        else if (c == U'\t') out += "\\t";
        else if (u < 0x20 || u == 0x7F || (u >= 0x80 && u < 0x100)) out += std::format("\\x{:02x}", u);
        else if (u >= 0x100 && u < 0x10000) out += std::format("\\u{:04x}", u);
        else if (u >= 0x10000) out += std::format("\\U{:08x}", u);
        else out.push_back(static_cast<char>(u));
    }
    out.push_back(quote);
    return out;
}

std::optional<std::string_view> login_notice(std::string_view key) noexcept {
    if (key == "password_set") return "Your password has been set. Sign in to continue.";
    if (key == "idle") return "You were signed out because nothing happened for a while. Sign in to continue.";
    return std::nullopt;
}

std::optional<std::string_view> login_error(std::string_view key) noexcept {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 9> kErrors{{
        {"provider_error", "Sign-in was cancelled or refused by the provider."},
        {"email_unverified", "Verify your email address with the provider, then try again."},
        {"email_required", "The provider did not share a usable email address."},
        {"not_permitted", "Your account is not permitted to sign in here."},
        {"no_account", "This sign-in could not be matched to an active account here. Ask an administrator for access."},
        {"provider_unreachable", "The sign-in provider could not be reached. Please try again later."},
        {"rate_limited", "Too many attempts. Please wait and try again."},
        {"session_expired", "Your session has ended. Sign in again."},
        {"failed", "Sign-in failed. Please try again."},
    }};
    for (const auto& [k, v] : kErrors) {
        if (k == key) return v;
    }
    return std::nullopt;
}

// ------------------------------------------------------------------------------------------------ schema
const std::vector<std::string_view>& schema_statements() noexcept { return kAuthStatements; }
const std::vector<AddedColumn>& added_columns() noexcept { return kAuthAddedColumns; }

Status ensure_schema(db::Database& db) {
    for (std::string_view statement : kAuthStatements) {
        if (auto r = db.execute(statement); !r) return std::unexpected(r.error());
    }
    for (const AddedColumn& c : kAuthAddedColumns) {
        if (auto r = db.add_column_if_missing(c.table, c.column, c.type); !r) return std::unexpected(r.error());
    }
    return {};
}

Result<db::Row> ensure_owner(db::Database& db, double now) {
    auto ins = db.execute("INSERT INTO users (id, email, name, role, created, email_verified) VALUES (?, NULL, ?, ?, ?, 0) "
                          "ON CONFLICT (id) DO NOTHING",
                          {db::Value(kOwnerId), db::Value("Owner"), db::Value("admin"), db::Value(now)});
    if (!ins) return std::unexpected(ins.error());
    auto row = db.one("SELECT * FROM users WHERE id=?", {db::Value(kOwnerId)});
    if (!row) return std::unexpected(row.error());
    if (!*row) return fail("db", "owner row missing", 500);
    return std::move(**row);
}

}   // namespace astrala::feat_auth
