// Password hashing (scrypt) and the password policy.
// Python reference: astrala/auth/passwords.py (format, bounds, dummy-hash timing equaliser, needs_rehash,
// check_policy and its messages); tests/unit/test_passwords*.py behaviour ported to tests/crypto/password_test.cpp.
#include "astrala/crypto/password.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <mutex>
#include <set>
#include <vector>

#include "astrala/crypto/codec.hpp"
#if ASTRALA_MACOS
#include "cf.hpp"
#else
#include <unicode/uchar.h>
#include <unicode/ustring.h>
#endif

namespace astrala::crypto {
namespace {

constexpr std::size_t kMinSalt = 8, kMaxSalt = 64, kMinKey = 16, kMaxKey = 64;   // Python _parse bounds

constexpr auto kCommon = std::to_array<std::string_view>({   // Python _COMMON, same order
    "password", "password1", "password12", "password123", "password1234", "passw0rd", "p@ssw0rd", "p@ssword1",
    "123456789", "1234567890", "12345678910", "0123456789", "0987654321", "9876543210", "qwertyuiop", "qwerty123",
    "qwerty1234", "1q2w3e4r5t", "1qaz2wsx3edc", "iloveyou1", "iloveyou123", "letmein123", "welcome123",
    "welcome1234", "admin12345", "administrator", "changeme123", "changeme", "abcdefghij", "abc1234567",
    "abcd123456", "sunshine123", "football123", "baseball123", "superman123", "trustno1234", "astrala123",
    "aaaaaaaaaa", "1111111111", "0000000000", "1234512345", "qazwsxedcrfv", "zaq12wsxcde3", "monkey12345",
    "dragon12345"});

// Decimal without sign, leading zero or separators; at most `max_digits`.
bool parse_decimal(std::string_view s, std::size_t max_digits, std::uint64_t& out) noexcept {
    if (s.empty() || s.size() > max_digits || (s.size() > 1 && s[0] == '0')) return false;
    if (!std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; })) return false;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && ptr == s.data() + s.size();
}

// Byte length of the first `chars` code points of `text` (Python text[:chars]).
std::size_t utf8_prefix_bytes(std::string_view text, std::size_t chars) noexcept {
    std::size_t seen = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
            if (seen == chars) return i;
            ++seen;
        }
    }
    return text.size();
}

// Code points of UTF-8 text; an invalid sequence yields its first byte as its own value (never matches real text).
std::vector<std::uint32_t> code_points(std::string_view s) {
    std::vector<std::uint32_t> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b0 = static_cast<unsigned char>(s[i]);
        std::size_t len = b0 < 0x80 ? 1 : (b0 >> 5) == 6 ? 2 : (b0 >> 4) == 14 ? 3 : (b0 >> 3) == 30 ? 4 : 0;
        if (len == 0 || i + len > s.size()) {
            out.push_back(0x110000u + b0);
            ++i;
            continue;
        }
        std::uint32_t cp = len == 1 ? b0 : len == 2 ? (b0 & 0x1Fu) : len == 3 ? (b0 & 0x0Fu) : (b0 & 0x07u);
        bool ok = true;
        for (std::size_t k = 1; k < len; ++k) {
            const auto b = static_cast<unsigned char>(s[i + k]);
            if ((b & 0xC0) != 0x80) ok = false;
            cp = (cp << 6) | (b & 0x3Fu);
        }
        if (!ok) {
            out.push_back(0x110000u + b0);
            ++i;
            continue;
        }
        out.push_back(cp);
        i += len;
    }
    return out;
}

#if !ASTRALA_MACOS
// UTF-8 -> UTF-16 -> u_strToLower (root locale) -> UTF-8; nullopt when the text is not valid UTF-8 (or too long).
std::optional<std::string> icu_lower(std::string_view s) {
    if (s.size() > static_cast<std::size_t>(INT32_MAX / 4)) return std::nullopt;
    UErrorCode err = U_ZERO_ERROR;
    std::int32_t n16 = 0;
    u_strFromUTF8(nullptr, 0, &n16, s.data(), static_cast<std::int32_t>(s.size()), &err);
    if (err != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(err)) return std::nullopt;
    std::u16string wide(static_cast<std::size_t>(n16), u'\0');
    err = U_ZERO_ERROR;
    u_strFromUTF8(wide.data(), n16, nullptr, s.data(), static_cast<std::int32_t>(s.size()), &err);
    if (U_FAILURE(err)) {
        secure_wipe(std::as_writable_bytes(std::span(wide)));
        return std::nullopt;
    }
    std::u16string low(wide.size() + 16, u'\0');
    // The text may be a password: wipe both UTF-16 copies on every return path.
    struct Scrub {
        std::u16string& a;
        std::u16string& b;
        ~Scrub() {
            secure_wipe(std::as_writable_bytes(std::span(a)));
            secure_wipe(std::as_writable_bytes(std::span(b)));
        }
    } scrub{wide, low};
    for (int attempt = 0; attempt < 2; ++attempt) {
        err = U_ZERO_ERROR;
        const std::int32_t got = u_strToLower(low.data(), static_cast<std::int32_t>(low.size()), wide.data(), n16, "", &err);
        if (err == U_BUFFER_OVERFLOW_ERROR) {
            secure_wipe(std::as_writable_bytes(std::span(low)));
            low.assign(static_cast<std::size_t>(got), u'\0');
            continue;
        }
        if (U_FAILURE(err)) return std::nullopt;
        low.resize(static_cast<std::size_t>(got));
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
    return std::nullopt;
}
#endif

// Unicode lower case through CoreFoundation (macOS) or ICU (elsewhere; root locale, full case mapping as
// CFStringLowercase with no locale); ASCII lower case if the text is not valid UTF-8.
std::string lower(std::string_view s) {
#if ASTRALA_MACOS
    // C API boundary: CoreFoundation takes and fills UInt8 buffers.
    cf::Ref<CFStringRef> str(CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(s.data()),
                                                     static_cast<CFIndex>(s.size()), kCFStringEncodingUTF8, false));
    if (str) {
        cf::Ref<CFMutableStringRef> m(CFStringCreateMutableCopy(kCFAllocatorDefault, 0, str.get()));
        if (m) {
            CFStringLowercase(m.get(), nullptr);
            const CFRange all = CFRangeMake(0, CFStringGetLength(m.get()));
            CFIndex need = 0;
            CFStringGetBytes(m.get(), all, kCFStringEncodingUTF8, 0, false, nullptr, 0, &need);
            std::string out(static_cast<std::size_t>(need), '\0');
            CFIndex got = 0;
            CFStringGetBytes(m.get(), all, kCFStringEncodingUTF8, 0, false, reinterpret_cast<UInt8*>(out.data()), need, &got);
            if (got == need) return out;
        }
    }
#else
    if (auto u = icu_lower(s)) return std::move(*u);
#endif
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

Bytes derive(std::string_view password, ByteView salt, const ScryptParams& prm, std::size_t len, bool& ok) {
    Bytes out(len);
    ok = scrypt(as_bytes(password), salt, prm, out).has_value();
    return out;
}

// The throw-away hash for the timing equaliser (Python _dummy_hash), made once per process.
const std::optional<PasswordHash>& dummy_hash() {
    static const std::optional<PasswordHash> dummy = []() -> std::optional<PasswordHash> {
        auto pw = token_urlsafe(24);
        if (!pw) return std::nullopt;
        auto stored = hash_password(*pw);
        if (!stored) return std::nullopt;
        auto parsed = parse_password_hash(*stored);
        return parsed ? std::optional<PasswordHash>(std::move(*parsed)) : std::nullopt;
    }();
    return dummy;
}

}   // namespace

std::size_t utf8_length(std::string_view text) noexcept {
    return static_cast<std::size_t>(
        std::ranges::count_if(text, [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

Result<PasswordHash> parse_password_hash(std::string_view stored) {
    auto bad = [] { return fail("invalid", "Unreadable password hash."); };
    if (stored.size() > kMaxStoredHashChars) return bad();
    std::array<std::string_view, 4> part{};
    std::size_t count = 0, start = 0;
    for (;;) {
        const auto pos = stored.find('$', start);
        if (count == part.size()) return bad();
        part[count++] = stored.substr(start, pos == std::string_view::npos ? std::string_view::npos : pos - start);
        if (pos == std::string_view::npos) break;
        start = pos + 1;
    }
    if (count != 4 || part[0] != "scrypt") return bad();
    const std::string_view params = part[1];
    if (!params.starts_with("n=")) return bad();
    const auto c1 = params.find(',');
    if (c1 == std::string_view::npos || params.substr(c1 + 1, 2) != "r=") return bad();
    const auto c2 = params.find(',', c1 + 1);
    if (c2 == std::string_view::npos || params.substr(c2 + 1, 2) != "p=") return bad();
    std::uint64_t n = 0, r = 0, p = 0;
    if (!parse_decimal(params.substr(2, c1 - 2), 7, n) || !parse_decimal(params.substr(c1 + 3, c2 - c1 - 3), 2, r) ||
        !parse_decimal(params.substr(c2 + 3), 2, p)) {
        return bad();
    }
    if (!(n >= 2 && n <= kPasswordMaxN && (n & (n - 1)) == 0 && r >= 1 && r <= kPasswordMaxR && p >= 1 && p <= kPasswordMaxP))
        return bad();
    PasswordHash h{{n, static_cast<std::uint32_t>(r), static_cast<std::uint32_t>(p)}, {}, {}};
    if (!validate_scrypt_params(h.params)) return bad();   // the memory cap (and RFC 7914 rules)
    auto salt = codec::base64_decode(part[2]);
    auto key = codec::base64_decode(part[3]);
    if (!salt || !key) return bad();
    if (salt->size() < kMinSalt || salt->size() > kMaxSalt || key->size() < kMinKey || key->size() > kMaxKey) return bad();
    h.salt = std::move(*salt);
    h.key = std::move(*key);
    return h;
}

Result<std::string> hash_password(std::string_view password, const ScryptParams& params) {
    if (password.empty()) return fail("invalid", "Password must be a non-empty string.", 400);
    if (utf8_length(password) > kMaxPasswordChars) return fail("invalid", "Password is too long.", 400);
    auto salt = random_bytes(kPasswordSaltBytes);
    if (!salt) return std::unexpected(salt.error());
    SecureBytes key(kPasswordKeyBytes);
    if (auto st = scrypt(as_bytes(password), *salt, params, key.span()); !st) return std::unexpected(st.error());
    return std::format("scrypt$n={},r={},p={}${}${}", params.n, params.r, params.p, codec::base64_encode(*salt),
                       codec::base64_encode(key.view()));
}

bool verify_password(std::string_view password, std::optional<std::string_view> stored) {
    std::optional<PasswordHash> parsed;
    if (stored && !stored->empty()) {
        if (auto p = parse_password_hash(*stored)) parsed = std::move(*p);
    }
    const std::size_t chars = utf8_length(password);
    const bool ok_input = chars > 0 && chars <= kMaxPasswordChars;
    if (!parsed || !ok_input) {
        // Same work as a real check, against the throw-away hash; the answer is always false.
        const auto& dummy = dummy_hash();
        if (dummy) {
            std::string_view pw = password.substr(0, utf8_prefix_bytes(password, kMaxPasswordChars));
            if (pw.empty()) pw = "x";
            bool ok = false;
            SecureBytes candidate(ByteView(derive(pw, dummy->salt, dummy->params, dummy->key.size(), ok)));
            (void)constant_time_equal(candidate.view(), ByteView(dummy->key));
        }
        return false;
    }
    bool ok = false;
    Bytes raw = derive(password, parsed->salt, parsed->params, parsed->key.size(), ok);
    SecureBytes candidate{ByteView(raw)};
    secure_wipe(std::span<std::byte>(raw));
    if (!ok) return false;
    return constant_time_equal(candidate.view(), ByteView(parsed->key));
}

bool password_needs_rehash(std::optional<std::string_view> stored) {
    if (!stored || stored->empty()) return true;
    const auto parsed = parse_password_hash(*stored);
    if (!parsed) return true;
    return parsed->params.n < kPasswordScrypt.n || parsed->params.r < kPasswordScrypt.r ||
           parsed->params.p < kPasswordScrypt.p || parsed->salt.size() < kPasswordSaltBytes ||
           parsed->key.size() < kPasswordKeyBytes;
}

std::optional<std::string> check_password_policy(std::string_view password, std::size_t min_len, std::string_view email,
                                                 std::string_view name) {
    if (password.empty()) return "Enter a password.";
    const std::size_t len = utf8_length(password);
    if (len < min_len) return std::format("Use at least {} characters.", min_len);
    if (len > kMaxPasswordChars) return std::format("Use at most {} characters.", kMaxPasswordChars);
    if (password.find('\0') != std::string_view::npos) return "The password contains an invalid character.";
    const std::string lowered = lower(password);
    const auto cps = code_points(password);
    if (std::set<std::uint32_t>(cps.begin(), cps.end()).size() < 4) return "That password is too easy to guess.";
    if (!lowered.empty() && std::ranges::find(kCommon, std::string_view(lowered)) != kCommon.end())
        return "That password is too common.";
    const std::string mail = lower(email);
    const std::string local = mail.substr(0, mail.find('@'));
    const std::string own_name = lower(name);
    for (const std::string* own : {&mail, &local, &own_name}) {
        if (!own->empty() && utf8_length(*own) >= 4 && lowered == *own)
            return "Do not use your name or email address as the password.";
    }
    return std::nullopt;
}

}   // namespace astrala::crypto
