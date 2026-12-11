// Logging. Python references: uvicorn's DefaultFormatter ("%(levelprefix)s %(message)s"), server.py
// JsonLogFormatter, astrala/redact.py (redact() patterns, RedactingFilter on every handler), macapp LogWriter
// (size rotation name.log -> name.1.log .. name.3.log, 5 MB, O_APPEND, mode 0600).
#include "astrala/base/log.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if ASTRALA_WINDOWS
#include <io.h>

#include "fs_internal.hpp"
#endif

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>

#include "astrala/base/clock.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/text.hpp"

namespace astrala::log {

// ================================================================================================ redaction

namespace {

bool is_alnum(char c) noexcept { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }
bool is_word(char c) noexcept { return is_alnum(c) || c == '_' || static_cast<unsigned char>(c) >= 0x80; }
bool is_space(char c) noexcept { return text::is_ascii_space(c); }
bool at_word_start(std::string_view s, std::size_t i) noexcept { return i == 0 || !is_word(s[i - 1]); }
bool at_word_end(std::string_view s, std::size_t i) noexcept { return i >= s.size() || !is_word(s[i]); }

// Length of the run of characters satisfying pred starting at i.
template <class Pred>
std::size_t run(std::string_view s, std::size_t i, Pred pred) noexcept {
    std::size_t n = 0;
    while (i + n < s.size() && pred(s[i + n])) ++n;
    return n;
}

bool starts_with_mask(std::string_view s, std::size_t i) noexcept { return s.substr(i).starts_with(kMask); }

// Applies `try_at` at every position: it returns the number of input bytes consumed (0 = no match here) and
// appends its replacement to out.
template <class TryAt>
std::string scan(std::string_view s, TryAt try_at) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t used = try_at(s, i, out);
        if (used > 0) {
            i += used;
        } else {
            out.push_back(s[i]);
            ++i;
        }
    }
    return out;
}

// -------- PEM private keys: -----BEGIN (X )*PRIVATE KEY-----…-----END (X )*PRIVATE KEY-----
std::string pass_pem(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        constexpr std::string_view kBegin = "-----BEGIN ";
        if (!t.substr(i).starts_with(kBegin)) return 0;
        const std::size_t label_start = i + kBegin.size();
        const std::size_t label_end = t.find("PRIVATE KEY-----", label_start);
        if (label_end == std::string_view::npos) return 0;
        const std::string_view words = t.substr(label_start, label_end - label_start);   // "" or "RSA " ...
        for (const char c : words) {
            if (!(c == ' ' || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return 0;
        }
        if (!words.empty() && words.back() != ' ') return 0;
        const std::string end_marker = std::format("-----END {}PRIVATE KEY-----", words);
        const std::size_t body = label_end + std::string_view("PRIVATE KEY-----").size();
        const std::size_t end = t.find(end_marker, body);
        if (end == std::string_view::npos) return 0;
        out += std::format("-----BEGIN {}PRIVATE KEY-----{}{}", words, kMask, end_marker);
        return end + end_marker.size() - i;
    });
}

// -------- scheme://user:password@
std::string pass_url_password(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        // i at the scheme's first letter, at a word boundary
        if (!at_word_start(t, i) || !((t[i] >= 'a' && t[i] <= 'z') || (t[i] >= 'A' && t[i] <= 'Z'))) return 0;
        const std::size_t sl = run(t, i, [](char c) { return is_alnum(c) || c == '+' || c == '.' || c == '-'; });
        std::size_t p = i + sl;
        if (!t.substr(p).starts_with("://")) return 0;
        p += 3;
        const std::size_t ul = run(t, p, [](char c) { return !is_space(c) && c != '/' && c != ':' && c != '@'; });
        if (ul == 0 || p + ul >= t.size() || t[p + ul] != ':') return 0;
        const std::size_t pw = p + ul + 1;
        const std::size_t pl = run(t, pw, [](char c) { return !is_space(c) && c != '/' && c != '@'; });
        if (pl == 0 || pw + pl >= t.size() || t[pw + pl] != '@') return 0;
        out.append(t.substr(i, pw - i));
        out.append(kMask);
        out.push_back('@');
        return pw + pl + 1 - i;
    });
}

// -------- (proxy-)authorization[:=]["'](bearer|basic|token|digest )?VALUE
std::string pass_authorization(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        if (!at_word_start(t, i)) return 0;
        std::size_t p = i;
        if (text::istarts_with(t.substr(p), "proxy-")) p += 6;
        if (!text::istarts_with(t.substr(p), "authorization")) return 0;
        p += 13;
        p += run(t, p, is_space);
        if (p >= t.size() || (t[p] != ':' && t[p] != '=')) return 0;
        ++p;
        p += run(t, p, is_space);
        if (p < t.size() && (t[p] == '"' || t[p] == '\'')) ++p;
        const std::size_t head_end = p;
        std::size_t scheme_end = p;
        for (const std::string_view sch : {"bearer", "basic", "token", "digest"}) {
            if (text::istarts_with(t.substr(p), sch)) {
                const std::size_t ws = run(t, p + sch.size(), is_space);
                if (ws > 0) scheme_end = p + sch.size() + ws;
                break;
            }
        }
        const auto value_char = [](char c) { return !is_space(c) && c != '"' && c != '\'' && c != ',' && c != ';'; };
        const std::size_t vl = run(t, scheme_end, value_char);
        if (vl == 0) return 0;
        out.append(t.substr(i, head_end - i));
        if (scheme_end > head_end) {
            // Python keeps the scheme word and writes one space after it.
            std::string_view word = t.substr(head_end, scheme_end - head_end);
            out.append(text::trim_right(word));
            out.push_back(' ');
        }
        out.append(kMask);
        return scheme_end + vl - i;
    });
}

// -------- bearer TOKEN (8+ chars of [A-Za-z0-9-._~+/], then '='*)
std::string pass_bearer(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        if (!at_word_start(t, i) || !text::istarts_with(t.substr(i), "bearer")) return 0;
        std::size_t p = i + 6;
        if (!at_word_end(t, p)) return 0;
        const std::size_t ws = run(t, p, is_space);
        if (ws == 0) return 0;
        p += ws;
        const std::size_t vl = run(t, p, [](char c) {
            return is_alnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '+' || c == '/';
        });
        if (vl < 8) return 0;
        const std::size_t eq = run(t, p + vl, [](char c) { return c == '='; });
        out.append(t.substr(i, 6));
        out.push_back(' ');
        out.append(kMask);
        return p + vl + eq - i;
    });
}

// -------- (set-)cookie: name=value; name2=value2  (names kept)
std::string pass_cookie(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        if (!at_word_start(t, i)) return 0;
        std::size_t p = i;
        if (text::istarts_with(t.substr(p), "set-")) p += 4;
        if (!text::istarts_with(t.substr(p), "cookie")) return 0;
        p += 6;
        p += run(t, p, is_space);
        if (p >= t.size() || t[p] != ':') return 0;
        ++p;
        p += run(t, p, is_space);
        const std::size_t vl = run(t, p, [](char c) { return c != '\r' && c != '\n'; });
        if (vl == 0) return 0;
        out.append(t.substr(i, p - i));
        // ([^=;\s]+)=([^;]*) -> \1=MASK, left to right over the value.
        const std::string_view v = t.substr(p, vl);
        std::size_t k = 0;
        while (k < v.size()) {
            const std::size_t nl = run(v, k, [](char c) { return c != '=' && c != ';' && !is_space(c); });
            if (nl > 0 && k + nl < v.size() && v[k + nl] == '=') {
                out.append(v.substr(k, nl));
                out.push_back('=');
                out.append(kMask);
                k += nl + 1;
                k += run(v, k, [](char c) { return c != ';'; });
            } else {
                out.push_back(v[k]);
                ++k;
            }
        }
        return p + vl - i;
    });
}

bool b64url_char(char c) noexcept { return is_alnum(c) || c == '_' || c == '-'; }
bool hex_char(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

// -------- fixed-prefix token formats (provider keys and Astrala keys)
struct TokenRule {
    std::string_view prefix;
    bool (*body)(char) noexcept;
    std::size_t min;
    std::size_t max;          // 0 = unbounded; otherwise exactly up to max (AKIA: exactly 16)
    bool boundary_after;      // \b after the body
    bool keep_prefix;         // ak_ keeps "ak_"
};

bool alnum_char(char c) noexcept { return is_alnum(c); }
bool upper_digit(char c) noexcept { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
bool word_only(char c) noexcept { return is_alnum(c) || c == '_'; }
bool slack_char(char c) noexcept { return is_alnum(c) || c == '-'; }

constexpr TokenRule kTokenRules[] = {
    {"sk-ant-", b64url_char, 20, 0, false, false},     {"sk-proj-", b64url_char, 20, 0, false, false},
    {"sk-svcacct-", b64url_char, 20, 0, false, false}, {"sk-", b64url_char, 20, 0, false, false},
    {"ghp_", alnum_char, 30, 0, true, false},          {"gho_", alnum_char, 30, 0, true, false},
    {"ghu_", alnum_char, 30, 0, true, false},          {"ghs_", alnum_char, 30, 0, true, false},
    {"ghr_", alnum_char, 30, 0, true, false},          {"github_pat_", word_only, 22, 0, false, false},
    {"glpat-", b64url_char, 20, 0, false, false},      {"hf_", alnum_char, 30, 0, true, false},
    {"AKIA", upper_digit, 16, 16, true, false},        {"ASIA", upper_digit, 16, 16, true, false},
    {"AGPA", upper_digit, 16, 16, true, false},        {"AIDA", upper_digit, 16, 16, true, false},
    {"AROA", upper_digit, 16, 16, true, false},        {"AIza", b64url_char, 35, 35, false, false},
    {"ya29.", b64url_char, 20, 0, false, false},       {"xoxa-", slack_char, 10, 0, false, false},
    {"xoxb-", slack_char, 10, 0, false, false},        {"xoxp-", slack_char, 10, 0, false, false},
    {"xoxo-", slack_char, 10, 0, false, false},        {"xoxs-", slack_char, 10, 0, false, false},
    {"xoxr-", slack_char, 10, 0, false, false},        {"sk_live_", alnum_char, 16, 0, false, false},
    {"sk_test_", alnum_char, 16, 0, false, false},     {"rk_live_", alnum_char, 16, 0, false, false},
    {"rk_test_", alnum_char, 16, 0, false, false},
};

std::string pass_astrala_keys(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        if (!at_word_start(t, i)) return 0;
        if (t.substr(i).starts_with("wk_")) {
            const std::size_t hl = run(t, i + 3, hex_char);
            if (hl < 6 || hl > 16 || i + 3 + hl >= t.size() || t[i + 3 + hl] != '_') {
                // [0-9a-f]{6,16}_ : a longer hex run can still match its first 6..16 characters only if followed by '_'
                return 0;
            }
            const std::size_t sp = i + 3 + hl + 1;
            const std::size_t sl = run(t, sp, b64url_char);
            if (sl < 16) return 0;
            out.append(t.substr(i, sp - i));
            out.append(kMask);
            return sp + sl - i;
        }
        if (t.substr(i).starts_with("ak_")) {
            const std::size_t sl = run(t, i + 3, b64url_char);
            if (sl < 16) return 0;
            out += "ak_";
            out.append(kMask);
            return 3 + sl;
        }
        return 0;
    });
}

std::string pass_webhook(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        constexpr std::string_view kHooks = "/api/pub/hooks/";
        if (!t.substr(i).starts_with(kHooks)) return 0;
        std::size_t p = i + kHooks.size();
        const std::size_t il = run(t, p, [](char c) { return b64url_char(c) || c == '.' || c == '~' || c == '%'; });
        if (il == 0 || p + il >= t.size() || t[p + il] != '/') return 0;
        p += il + 1;
        if (starts_with_mask(t, p)) return 0;
        const std::size_t tl = run(t, p, [](char c) {
            return !is_space(c) && c != '/' && c != '?' && c != '#' && c != '"' && c != '\'' && c != '<' && c != '>' &&
                   c != '\\';
        });
        if (tl == 0) return 0;
        out.append(t.substr(i, p - i));
        out.append(kMask);
        return p + tl - i;
    });
}

std::string pass_provider_tokens(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        if (!at_word_start(t, i)) return 0;
        for (const auto& r : kTokenRules) {
            if (!t.substr(i).starts_with(r.prefix)) continue;
            const std::size_t p = i + r.prefix.size();
            std::size_t n = run(t, p, r.body);
            if (r.max != 0 && n > r.max) {
                if (r.boundary_after) continue;   // exactly max then \b: a longer run has no boundary there
                n = r.max;
            }
            if (n < r.min) continue;
            if (r.boundary_after && !at_word_end(t, p + n)) continue;
            out.append(kMask);
            return p + n - i;
        }
        // JWT: eyJ[A-Za-z0-9_-]{8,}\.eyJ[A-Za-z0-9_-]{8,}\.[A-Za-z0-9_-]{8,}
        if (t.substr(i).starts_with("eyJ")) {
            std::size_t p = i + 3;
            const std::size_t a = run(t, p, b64url_char);
            p += a;
            if (a >= 8 && t.substr(p).starts_with(".eyJ")) {
                p += 4;
                const std::size_t b = run(t, p, b64url_char);
                p += b;
                if (b >= 8 && p < t.size() && t[p] == '.') {
                    const std::size_t c = run(t, p + 1, b64url_char);
                    if (c >= 8) {
                        out.append(kMask);
                        return p + 1 + c - i;
                    }
                }
            }
        }
        // Azure: (AccountKey|SharedAccessKey|SharedAccessSignature)=VALUE
        for (const std::string_view name : {"AccountKey", "SharedAccessKey", "SharedAccessSignature"}) {
            if (text::istarts_with(t.substr(i), name) && i + name.size() < t.size() && t[i + name.size()] == '=') {
                const std::size_t p = i + name.size() + 1;
                const std::size_t vl = run(t, p, [](char c) { return c != ';' && !is_space(c) && c != '"' && c != '\''; });
                if (vl == 0) continue;
                out.append(t.substr(i, p - i));
                out.append(kMask);
                return p + vl - i;
            }
        }
        return 0;
    });
}

constexpr std::string_view kSecretQueryNames[] = {"api_key", "api-key", "apikey", "key", "token", "access_token",
                                                  "refresh_token", "auth", "sig", "signature", "password", "secret",
                                                  "client_secret"};

std::string pass_query_params(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        if (t[i] != '?' && t[i] != '&') return 0;
        for (const auto name : kSecretQueryNames) {
            const std::size_t p = i + 1;
            if (!text::istarts_with(t.substr(p), name) || p + name.size() >= t.size() || t[p + name.size()] != '=') continue;
            const std::size_t v = p + name.size() + 1;
            const std::size_t vl = run(t, v, [](char c) { return c != '&' && !is_space(c) && c != '#' && c != '"' && c != '\''; });
            if (vl == 0) continue;
            out.append(t.substr(i, v - i));
            out.append(kMask);
            return v + vl - i;
        }
        return 0;
    });
}

constexpr std::string_view kSecretSuffixes[] = {"api_key", "api-key", "apikey", "secret", "password", "passwd", "pwd",
                                                "token", "access_key", "access-key", "accesskey", "private_key",
                                                "private-key", "privatekey", "auth_key", "auth-key", "authkey",
                                                "session_id", "session-id", "sessionid", "csrf"};

bool name_char(char c) noexcept { return is_alnum(c) || c == '_' || c == '-'; }

// End positions (exclusive) of secret-sounding names inside the [A-Za-z0-9_-] run starting at i (longest first).
std::size_t secret_name_end(std::string_view t, std::size_t i) noexcept {
    const std::size_t len = run(t, i, name_char);
    for (std::size_t e = i + len; e > i; --e) {
        if (!at_word_end(t, e)) continue;   // \b after the name
        const std::string_view name = t.substr(i, e - i);
        for (const auto suf : kSecretSuffixes) {
            if (text::iends_with(name, suf)) return e;
        }
    }
    return 0;
}

// -------- NAME["']?\s*[:=]\s*["']?VALUE  (VALUE: 4+ of [^\s"',;&}\]], not a bare number, not already masked)
std::string pass_name_value(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        if (!at_word_start(t, i) || !name_char(t[i]) || (i > 0 && name_char(t[i - 1]))) return 0;
        const std::size_t e = secret_name_end(t, i);
        if (e == 0) return 0;
        std::size_t p = e;
        if (p < t.size() && (t[p] == '"' || t[p] == '\'')) ++p;
        p += run(t, p, is_space);
        if (p >= t.size() || (t[p] != ':' && t[p] != '=')) return 0;
        ++p;
        p += run(t, p, is_space);
        if (p < t.size() && (t[p] == '"' || t[p] == '\'')) ++p;
        if (starts_with_mask(t, p)) return 0;
        const std::size_t digits = run(t, p, [](char c) { return c >= '0' && c <= '9'; });
        if (digits > 0 && at_word_end(t, p + digits)) return 0;
        const std::size_t vl = run(t, p, [](char c) {
            return !is_space(c) && c != '"' && c != '\'' && c != ',' && c != ';' && c != '&' && c != '}' && c != ']';
        });
        if (vl < 4) return 0;
        out.append(t.substr(i, p - i));
        out.append(kMask);
        return p + vl - i;
    });
}

// -------- x-…(key|token|auth|secret)…["']?\s*[:=]\s*["']?VALUE
std::string pass_x_headers(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        if (!at_word_start(t, i) || !text::istarts_with(t.substr(i), "x-")) return 0;
        const std::size_t nl = run(t, i + 2, [](char c) { return is_alnum(c) || c == '-'; });
        const std::string_view name = t.substr(i, 2 + nl);
        const bool secretish = text::icontains(name.substr(2), "key") || text::icontains(name.substr(2), "token") ||
                               text::icontains(name.substr(2), "auth") || text::icontains(name.substr(2), "secret");
        if (!secretish) return 0;
        std::size_t p = i + 2 + nl;
        if (p < t.size() && (t[p] == '"' || t[p] == '\'')) ++p;
        p += run(t, p, is_space);
        if (p >= t.size() || (t[p] != ':' && t[p] != '=')) return 0;
        ++p;
        p += run(t, p, is_space);
        if (p < t.size() && (t[p] == '"' || t[p] == '\'')) ++p;
        if (starts_with_mask(t, p)) return 0;
        const std::size_t vl = run(t, p, [](char c) { return !is_space(c) && c != '"' && c != '\'' && c != ',' && c != ';'; });
        if (vl < 4) return 0;
        out.append(t.substr(i, p - i));
        out.append(kMask);
        return p + vl - i;
    });
}

// -------- --secret-name VALUE (flag not preceded by a word character or '-')
std::string pass_flags(std::string_view s) {
    return scan(s, [](std::string_view t, std::size_t i, std::string& out) -> std::size_t {
        if (t[i] != '-' || (i > 0 && (is_word(t[i - 1]) || t[i - 1] == '-'))) return 0;
        std::size_t p = i + 1;
        if (p < t.size() && t[p] == '-') ++p;
        if (p >= t.size() || !name_char(t[p])) return 0;
        const std::size_t e = secret_name_end(t, p);
        if (e == 0) return 0;
        const std::size_t ws = run(t, e, is_space);
        if (ws == 0) return 0;
        const std::size_t v = e + ws;
        if (v < t.size() && (t[v] == '-' || t[v] == '[')) return 0;
        const std::size_t vl = run(t, v, [](char c) { return !is_space(c) && c != '"' && c != '\''; });
        if (vl < 4) return 0;
        out.append(t.substr(i, v - i));
        out.append(kMask);
        return v + vl - i;
    });
}

}   // namespace

std::string redact(std::string_view text) {
    if (text.empty()) return {};
    std::string s = pass_pem(text);
    s = pass_url_password(s);
    s = pass_authorization(s);
    s = pass_bearer(s);
    s = pass_cookie(s);
    s = pass_astrala_keys(s);
    s = pass_webhook(s);
    s = pass_provider_tokens(s);
    s = pass_query_params(s);
    s = pass_name_value(s);
    s = pass_x_headers(s);
    s = pass_flags(s);
    return s;
}

// ================================================================================================ sink

namespace {

std::string_view level_name(Level l) noexcept {
    switch (l) {
        case Level::debug: return "DEBUG";
        case Level::info: return "INFO";
        case Level::warning: return "WARNING";
        case Level::error: return "ERROR";
        case Level::critical: return "CRITICAL";
    }
    return "INFO";
}

std::string_view level_lower(Level l) noexcept {
    switch (l) {
        case Level::debug: return "debug";
        case Level::info: return "info";
        case Level::warning: return "warning";
        case Level::error: return "error";
        case Level::critical: return "critical";
    }
    return "info";
}

// Invariant: g_options and g_fd/g_written describe the same configuration; all three are only touched with g_mutex
// held. g_written is the size of the open file. g_min_level mirrors g_options.min_level for lock-free enabled().
std::mutex g_mutex;
Options g_options;
int g_fd = -1;
std::uint64_t g_written = 0;
std::atomic<int> g_min_level{static_cast<int>(Level::info)};

void close_file_locked() noexcept {
#if ASTRALA_WINDOWS
    if (g_fd >= 0) (void)::_close(g_fd);
#else
    if (g_fd >= 0) (void)::close(g_fd);
#endif
    g_fd = -1;
    g_written = 0;
}

void open_file_locked() noexcept {
    close_file_locked();
    if (g_options.file.empty()) return;
#if ASTRALA_WINDOWS
    // Owner-only DACL on creation, a reparse point at the log path refused, append-only handle.
    g_fd = fs::detail::open_append_private(g_options.file, &g_written);
#else
    g_fd = ::open(g_options.file.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (g_fd < 0) return;
    struct stat st {};
    if (::fstat(g_fd, &st) == 0 && st.st_size > 0) g_written = static_cast<std::uint64_t>(st.st_size);
#endif
}

std::filesystem::path rotated(const std::filesystem::path& file, int n) {
    std::filesystem::path p = file;
    p.replace_extension();
    p += std::format(".{}.log", n);   // appended to the native path: no narrow round trip of the name
    return p;
}

void rotate_locked() noexcept {
    close_file_locked();
    std::error_code ec;
    const auto& f = g_options.file;
    if (g_options.keep > 0) {
        std::filesystem::remove(rotated(f, g_options.keep), ec);
        for (int i = g_options.keep - 1; i >= 1; --i) std::filesystem::rename(rotated(f, i), rotated(f, i + 1), ec);
        std::filesystem::rename(f, rotated(f, 1), ec);
    } else {
        std::filesystem::remove(f, ec);
    }
    open_file_locked();
}

void write_fd(int fd, std::string_view data) noexcept {
#if ASTRALA_WINDOWS
    (void)fs::detail::write_all_crt(fd, data);
#else
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
#endif
}

}   // namespace

void configure(const Options& options) {
    const std::scoped_lock lock(g_mutex);
    g_options = options;
    g_min_level.store(static_cast<int>(options.min_level), std::memory_order_relaxed);
    open_file_locked();
}

Options options() {
    const std::scoped_lock lock(g_mutex);
    return g_options;
}

bool enabled(Level level) noexcept { return static_cast<int>(level) >= g_min_level.load(std::memory_order_relaxed); }

std::string format_line(Format format, Level level, std::string_view logger, std::string_view message, double ts_unix) {
    const std::string clean = redact(text::truncate_utf8(message, kMaxMessageBytes));
    if (format == Format::json) {
        const double ts = std::round(ts_unix * 1000.0) / 1000.0;
        return std::format("{{\"ts\": {}, \"level\": \"{}\", \"logger\": {}, \"msg\": {}}}\n", Json(ts).dump(),
                           level_lower(level), Json(text::repair_utf8(logger)).dump(), Json(text::repair_utf8(clean)).dump());
    }
    // uvicorn: levelname + ":" padded to 9 characters, one space, the message.
    const std::string prefix = std::format("{}:", level_name(level));
    return std::format("{:<9} {}\n", prefix, text::clean_line(clean, kMaxMessageBytes));
}

void write(Level level, std::string_view logger, std::string_view message) noexcept {
    if (!enabled(level)) return;
    try {
        const std::scoped_lock lock(g_mutex);
        const std::string line = format_line(g_options.format, level, logger, message, clock::now_unix());
        if (g_options.to_stderr) write_fd(STDERR_FILENO, line);
        if (!g_options.file.empty()) {
            if (g_fd < 0) open_file_locked();
            if (g_fd >= 0 && g_written + line.size() > g_options.max_file_bytes && g_written > 0) rotate_locked();
            if (g_fd >= 0) {
                write_fd(g_fd, line);
                g_written += line.size();
            }
        }
    } catch (...) {
        // Out of memory while logging: drop the record.
    }
}

}   // namespace astrala::log
