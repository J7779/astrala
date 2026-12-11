// Shared helpers of the command-line programs (matches tools/astrala_cli.py is_loopback / urlparse use and the
// str()/repr()/strip() behaviour both Python programs relied on).
#define __STDC_WANT_LIB_EXT1__ 1
#include <string.h>

#include "astrala/clitools/common.hpp"

#include <cerrno>
#include <cstring>
#include <format>
#if ASTRALA_WINDOWS
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>

#include <algorithm>
#else
#include <unistd.h>
#endif

#include "astrala/base/text.hpp"
#include "astrala/netclient/address.hpp"

namespace astrala::clitools {

namespace {

constexpr std::size_t kMaxSecretBytes = 4096;

bool is_unicode_space(char32_t c) noexcept {
    if (c == U' ' || (c >= U'\t' && c <= U'\r') || (c >= 0x1c && c <= 0x1f)) return true;
    switch (c) {
        case 0x85: case 0xa0: case 0x1680: case 0x2028: case 0x2029: case 0x202f: case 0x205f: case 0x3000:
            return true;
        default:
            return c >= 0x2000 && c <= 0x200a;
    }
}

void append_py_repr_string(std::string& out, std::string_view s) {
    const bool has_single = s.find('\'') != std::string_view::npos;
    const bool has_double = s.find('"') != std::string_view::npos;
    const char quote = has_single && !has_double ? '"' : '\'';
    out.push_back(quote);
    for (const char ch : s) {
        const auto u = static_cast<unsigned char>(ch);
        if (ch == quote || ch == '\\') {
            out.push_back('\\');
            out.push_back(ch);
        } else if (ch == '\n') out += "\\n";
        else if (ch == '\r') out += "\\r";
        else if (ch == '\t') out += "\\t";
        else if (u < 0x20 || u == 0x7f) out += std::format("\\x{:02x}", static_cast<unsigned>(u));
        else out.push_back(ch);
    }
    out.push_back(quote);
}

void append_py_repr(std::string& out, const Json& v, std::size_t depth) {
    if (depth > Json::kMaxDepthCeiling) {
        out += "...";
        return;
    }
    switch (v.kind()) {
        case Json::Kind::null: out += "None"; return;
        case Json::Kind::boolean: out += v.bool_or(false) ? "True" : "False"; return;
        case Json::Kind::string: append_py_repr_string(out, v.str()); return;
        case Json::Kind::array: {
            out.push_back('[');
            bool first = true;
            for (const auto& e : v.items()) {
                if (!first) out += ", ";
                first = false;
                append_py_repr(out, e, depth + 1);
            }
            out.push_back(']');
            return;
        }
        case Json::Kind::object: {
            out.push_back('{');
            bool first = true;
            for (const auto& [k, e] : v.members()) {
                if (!first) out += ", ";
                first = false;
                append_py_repr_string(out, k);
                out += ": ";
                append_py_repr(out, e, depth + 1);
            }
            out.push_back('}');
            return;
        }
        default:   // numbers: json.dumps writes them as Python's repr does
            out += python_json_dumps(v);
            return;
    }
}

}   // namespace

Env Env::from_environ(const char* const* environ_entries) {
    Env e;
    if (environ_entries == nullptr) return e;
    for (const char* const* p = environ_entries; *p != nullptr; ++p) {
        const std::string_view entry(*p, std::strlen(*p));
        const auto eq = entry.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        e.set(entry.substr(0, eq), entry.substr(eq + 1));
    }
    return e;
}

Env& Env::set(std::string_view name, std::string_view value) {
    for (auto& [n, v] : vars_) {
        if (n == name) {
            wipe_string(v);
            v = std::string(value);
            return *this;
        }
    }
    vars_.emplace_back(std::string(name), std::string(value));
    return *this;
}

std::optional<std::string> Env::get(std::string_view name) const {
    for (const auto& [n, v] : vars_)
        if (n == name) return v;
    return std::nullopt;
}

bool write_fd(int fd, std::string_view text) noexcept {
    while (!text.empty()) {
#if ASTRALA_WINDOWS
        const int n = ::_write(fd, text.data(), static_cast<unsigned>(std::min<std::size_t>(text.size(), 1u << 30)));
#else
        const ssize_t n = ::write(fd, text.data(), text.size());
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        text.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

std::string terminal_safe(std::string_view text) {
    const std::string fixed = text::repair_utf8(text);
    std::string out;
    out.reserve(fixed.size());
    std::size_t i = 0;
    while (i < fixed.size()) {
        const auto cp = text::decode_utf8(fixed, i);
        if (!cp || cp->length == 0) {   // cannot happen after repair_utf8; be safe
            out.push_back('?');
            ++i;
            continue;
        }
        const char32_t c = cp->value;
        const bool control = (c < 0x20 && c != U'\n' && c != U'\t') || c == 0x7f || (c >= 0x80 && c <= 0x9f) ||
                             c == 0x2028 || c == 0x2029 || (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069);
        if (control) out.push_back('?');
        else out.append(fixed, i, cp->length);
        i += cp->length;
    }
    return out;
}

std::string py_str(const Json& value) {
    if (value.is_string()) return value.str();
    std::string out;
    append_py_repr(out, value, 0);
    return out;
}

std::string_view py_strip(std::string_view s) noexcept {
    // leading
    while (!s.empty()) {
        const auto cp = text::decode_utf8(s, 0);
        if (!cp || !is_unicode_space(cp->value)) break;
        s.remove_prefix(cp->length);
    }
    // trailing: step back over continuation bytes to the start of the last code point
    while (!s.empty()) {
        std::size_t start = s.size() - 1;
        while (start > 0 && (static_cast<unsigned char>(s[start]) & 0xC0U) == 0x80U && s.size() - start < 4) --start;
        const auto cp = text::decode_utf8(s, start);
        if (!cp || start + cp->length != s.size() || !is_unicode_space(cp->value)) break;
        s.remove_suffix(cp->length);
    }
    return s;
}

std::string_view first_code_points(std::string_view text, std::size_t n) noexcept {
    std::size_t i = 0;
    for (std::size_t k = 0; k < n && i < text.size(); ++k) {
        const auto cp = text::decode_utf8(text, i);
        i += cp && cp->length > 0 ? cp->length : 1;
    }
    return text.substr(0, std::min(i, text.size()));
}

UrlParts parse_url(std::string_view url) {
    UrlParts p;
    const auto colon = url.find(':');
    std::string_view rest = url;
    if (colon != std::string_view::npos && colon > 0) {
        const std::string_view scheme = url.substr(0, colon);
        bool ok = (scheme[0] >= 'a' && scheme[0] <= 'z') || (scheme[0] >= 'A' && scheme[0] <= 'Z');
        for (const char c : scheme)
            ok = ok && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '+' ||
                        c == '-' || c == '.');
        if (ok) {
            for (const char c : scheme) p.scheme.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
            rest = url.substr(colon + 1);
        }
    }
    if (!rest.starts_with("//")) return p;
    rest.remove_prefix(2);
    const auto end = rest.find_first_of("/?#");
    p.netloc = std::string(rest.substr(0, end));
    std::string_view host = p.netloc;
    if (const auto at = host.rfind('@'); at != std::string_view::npos) host.remove_prefix(at + 1);
    if (host.starts_with('[')) {
        const auto close = host.find(']');
        host = close == std::string_view::npos ? host.substr(1) : host.substr(1, close - 1);
    } else if (const auto c = host.find(':'); c != std::string_view::npos) {
        host = host.substr(0, c);
    }
    for (const char c : host) p.hostname.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
    return p;
}

bool is_loopback_host(std::string_view host) {
    if (host.empty()) return false;
    if (host == "localhost" || host.ends_with(".localhost")) return true;
    if (host.starts_with('[') && host.ends_with(']') && host.size() >= 2) host = host.substr(1, host.size() - 2);
    const auto ip = netclient::parse_ip(host);
    if (!ip) return false;
    const auto u = netclient::unmap_v4(*ip);
    const std::string s = u.to_string();
    if (s.find(':') == std::string::npos) return s.starts_with("127.");
    return s == "::1";
}

std::string url_for_message(std::string_view url) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos) return std::string(url);
    const auto host_start = scheme_end + 3;
    const auto netloc_end = url.find_first_of("/?#", host_start);
    const std::string_view netloc = url.substr(host_start, netloc_end == std::string_view::npos ? std::string_view::npos
                                                                                               : netloc_end - host_start);
    const auto at = netloc.rfind('@');
    if (at == std::string_view::npos) return std::string(url);
    std::string out(url.substr(0, host_start));
    out += netloc.substr(at + 1);
    if (netloc_end != std::string_view::npos) out += url.substr(netloc_end);
    return out;
}

bool header_safe_secret(std::string_view secret) noexcept {
    if (secret.empty() || secret.size() > kMaxSecretBytes) return false;
    for (const char c : secret)
        if (c <= ' ' || c > '~') return false;
    return true;
}

void wipe_string(std::string& s) noexcept {
#if ASTRALA_WINDOWS
    if (!s.empty()) ::SecureZeroMemory(s.data(), s.size());
#elif ASTRALA_MACOS
    if (!s.empty()) (void)memset_s(s.data(), s.size(), 0, s.size());
#else
    if (!s.empty()) explicit_bzero(s.data(), s.size());
#endif
    s.clear();
}

Secret& Secret::operator=(Secret&& other) noexcept {
    if (this != &other) {
        wipe();
        value_ = std::move(other.value_);
        other.wipe();
    }
    return *this;
}

void Secret::wipe() noexcept { wipe_string(value_); }

}   // namespace astrala::clitools

namespace astrala::clitools {

#if ASTRALA_WINDOWS
namespace {
std::string utf8_of(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    (void)::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}
}   // namespace

std::vector<std::string> program_args(int /*argc*/, char** /*argv*/) {
    std::vector<std::string> out;
    int n = 0;
    LPWSTR* wargv = ::CommandLineToArgvW(::GetCommandLineW(), &n);
    if (wargv == nullptr) return out;
    for (int i = 1; i < n; ++i) out.push_back(utf8_of(wargv[i]));   // C API boundary: n entries
    ::LocalFree(wargv);
    return out;
}

Env program_environment(const char* const* /*environ_entries*/) {
    Env e;
    LPWCH block = ::GetEnvironmentStringsW();
    if (block == nullptr) return e;
    for (const wchar_t* p = block; *p != L'\0';) {
        const std::wstring_view entry(p);
        const auto eq = entry.find(L'=');
        if (eq != std::wstring_view::npos && eq != 0) e.set(utf8_of(entry.substr(0, eq)), utf8_of(entry.substr(eq + 1)));
        p += entry.size() + 1;
    }
    ::FreeEnvironmentStringsW(block);
    return e;
}

void prepare_stdio() noexcept {
    for (const int fd : {0, 1, 2}) (void)::_setmode(fd, _O_BINARY);
}
#else
std::vector<std::string> program_args(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i], std::strlen(argv[i]));
    return args;
}

Env program_environment(const char* const* environ_entries) { return Env::from_environ(environ_entries); }

void prepare_stdio() noexcept {}
#endif

}   // namespace astrala::clitools
