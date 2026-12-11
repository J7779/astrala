// Child environments, argument checks and executable lookup.
// Matches: astrala/terminal.py (SECRET_ENV, SECRET_PREFIX, scrub_env), astrala/tools.py (command_env),
// astrala/imagegen.py / videogen.py (child_env), astrala/modelsafety.py (HARDEN_ENV, harden_env).
#if ASTRALA_WINDOWS
#include "win_util.hpp"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <ranges>

#include "astrala/proc/process.hpp"
#if !ASTRALA_WINDOWS
#include "platform.hpp"
#endif

namespace astrala::proc {
namespace {

constexpr std::string_view kSecretWords[] = {
    "KEY", "TOKEN", "SECRET", "PASSW", "PASSPHRASE", "AUTH", "CREDENTIAL", "COOKIE", "SESSION", "PRIVATE", "CERT",
    "SIGNING", "DSN"};
constexpr std::string_view kSecretPrefixes[] = {
    "ASTRALA_", "ORRERY_", "AWS_", "OPENAI", "ANTHROPIC", "HF_", "HUGGING", "GITHUB_", "GH_", "GITLAB", "AZURE",
    "GOOGLE_", "GCP_", "GCLOUD", "NPM_", "PYPI", "TWINE_", "DOCKER_", "VAULT_", "DATABASE_URL", "REDIS_URL", "MONGO",
    "POSTGRES", "PG", "MYSQL", "SSH_AUTH_SOCK", "SSH_AGENT", "GPG_", "GNUPG", "SLACK", "STRIPE", "TWILIO", "SENTRY",
    "CLOUDFLARE", "CF_", "DIGITALOCEAN", "HEROKU", "NETLIFY", "VERCEL"};

char upper(char c) noexcept { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c; }

bool icontains(std::string_view hay, std::string_view needle) noexcept {
    if (needle.size() > hay.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool same = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (upper(hay[i + j]) != upper(needle[j])) {
                same = false;
                break;
            }
        }
        if (same) return true;
    }
    return false;
}

bool istarts_with(std::string_view s, std::string_view prefix) noexcept {
    if (prefix.size() > s.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (upper(s[i]) != upper(prefix[i])) return false;
    }
    return true;
}

// Windows treats variable names without regard to case ("Path" is PATH); POSIX compares them exactly.
bool same_name(std::string_view a, std::string_view b) noexcept {
#if ASTRALA_WINDOWS
    return a.size() == b.size() && istarts_with(a, b);
#else
    return a == b;
#endif
}

bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

// Every NAME=value of this process (C API boundary: the environ array is NULL-terminated C strings).
std::vector<std::pair<std::string, std::string>> parent_variables() {
    std::vector<std::pair<std::string, std::string>> out;
#if ASTRALA_WINDOWS
    // GetEnvironmentStringsW: "NAME=value\0...\0\0"; the hidden per-drive entries ("=C:=C:\\x") start with '='.
    wchar_t* block = ::GetEnvironmentStringsW();
    if (block == nullptr) return out;
    for (const wchar_t* p = block; *p != L'\0';) {
        const std::wstring_view w(p);
        p += w.size() + 1;
        const std::string entry = win::narrow(w);
        const auto eq = entry.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        out.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
    }
    ::FreeEnvironmentStringsW(block);
    return out;
#else
    char** env = detail::environment_array();
    if (env == nullptr) return out;
    for (std::size_t i = 0; env[i] != nullptr; ++i) {
        const std::string_view entry(env[i], std::strlen(env[i]));
        const auto eq = entry.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        out.emplace_back(std::string(entry.substr(0, eq)), std::string(entry.substr(eq + 1)));
    }
    return out;
#endif
}

std::optional<std::string> parent_get(std::string_view name) {
    for (auto& [k, v] : parent_variables()) {
        if (same_name(k, name)) return v;
    }
    return std::nullopt;
}

bool scrub_drops(std::string_view name, std::string_view value) noexcept {
    return env_name_looks_secret(name) || env_name_has_secret_prefix(name) || env_value_has_url_credentials(value);
}

Environment scrub_list(const std::vector<std::pair<std::string, std::string>>& vars) {
    Environment env;
    for (const auto& [k, v] : vars) {
        if (!scrub_drops(k, v)) env.set(k, v);
    }
    const auto ci = env.get("CI");
    env.set("TERM", "dumb").set("NO_COLOR", "1").set("PAGER", "cat").set("GIT_PAGER", "cat");
    env.set("GIT_TERMINAL_PROMPT", "0").set("CI", ci ? *ci : std::string("1")).set("PYTHONUNBUFFERED", "1");
    return env;
}

// Decodes one UTF-8 sequence at s[i]; returns its length or 0 if invalid (overlongs, surrogates, > U+10FFFF).
std::size_t utf8_length(std::string_view s, std::size_t i) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) return 1;
    std::size_t n = 0;
    std::uint32_t cp = 0;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        n = 2;
        cp = b0 & 0x1Fu;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        n = 3;
        cp = b0 & 0x0Fu;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        n = 4;
        cp = b0 & 0x07u;
    } else {
        return 0;
    }
    if (s.size() - i < n) return 0;
    for (std::size_t k = 1; k < n; ++k) {
        const auto b = static_cast<unsigned char>(s[i + k]);
        if ((b & 0xC0u) != 0x80u) return 0;
        cp = (cp << 6) | (b & 0x3Fu);
    }
    if ((n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0;
    }
    return n;
}

bool is_executable_file(const std::filesystem::path& p) noexcept {
#if ASTRALA_WINDOWS
    // A regular file (not a folder or device; links are followed, as exec does) named *.exe or *.com, on a path without device names or
    // alternate data streams. Batch files are not executables here (Process::spawn refuses them).
    if (win::is_special_path(p)) return false;
    const DWORD attrs = ::GetFileAttributesW(p.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) != 0) return false;
    std::wstring ext = p.extension().native();
    for (auto& c : ext) c = (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    return ext == L".exe" || ext == L".com";
#else
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) return false;
    return S_ISREG(st.st_mode) && ::access(p.c_str(), X_OK) == 0;
#endif
}

}   // namespace

bool env_name_looks_secret(std::string_view name) noexcept {
    return std::ranges::any_of(kSecretWords, [&](std::string_view w) { return icontains(name, w); });
}

bool env_name_has_secret_prefix(std::string_view name) noexcept {
    return std::ranges::any_of(kSecretPrefixes, [&](std::string_view p) { return istarts_with(name, p); });
}

bool env_value_has_url_credentials(std::string_view value) noexcept {
    // `://[^/\s]*:[^@/\s]*@` matches iff, after some "://", the run of characters up to the next '/' or white space
    // contains a ':' that is followed later in the run by an '@'.
    std::size_t from = 0;
    while (true) {
        const auto at = value.find("://", from);
        if (at == std::string_view::npos) return false;
        bool colon = false;
        for (std::size_t i = at + 3; i < value.size(); ++i) {
            const char c = value[i];
            if (c == '/' || is_space(c)) break;
            if (c == ':') colon = true;
            else if (c == '@' && colon) return true;
        }
        from = at + 1;
    }
}

Environment Environment::from_parent(std::span<const std::string_view> allow) {
    Environment env;
    const auto vars = parent_variables();
    for (const auto name : allow) {
        for (const auto& [k, v] : vars) {
            if (same_name(k, name) && !env_name_looks_secret(k) && !env_value_has_url_credentials(v)) env.set(k, v);
        }
    }
    return env;
}

Environment Environment::from_parent(std::initializer_list<std::string_view> allow) {
    return from_parent(std::span<const std::string_view>(allow.begin(), allow.size()));
}

Environment Environment::engine() {
#if ASTRALA_WINDOWS
    // Windows programs also need these to start and to find their temp folder (none of them is a secret).
    static constexpr std::string_view kKeys[] = {"PATH", "HOME", "TMPDIR", "LANG", "LC_ALL", "SystemRoot", "SystemDrive",
                                                 "windir", "TEMP", "TMP", "PATHEXT", "NUMBER_OF_PROCESSORS",
                                                 "PROCESSOR_ARCHITECTURE"};
    return from_parent(std::span<const std::string_view>(kKeys));
#else
    return from_parent(std::span<const std::string_view>(kEngineEnvKeys));
#endif
}

Environment Environment::scrubbed_parent() { return scrub_list(parent_variables()); }

Environment Environment::command() {
    Environment env = scrubbed_parent();
    for (const std::string_view k : {"TERM", "NO_COLOR", "CI"}) {
        if (auto v = parent_get(k)) env.set(k, *v);
        else env.remove(k);
    }
    return env;
}

Environment Environment::scrubbed(std::span<const std::string> entries) {
    std::vector<std::pair<std::string, std::string>> vars;
    for (const auto& e : entries) {
        const auto eq = e.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        vars.emplace_back(e.substr(0, eq), e.substr(eq + 1));
    }
    return scrub_list(vars);
}

Environment& Environment::set(std::string_view name, std::string_view value) {
    const bool bad_name = name.empty() || name.size() > kMaxEnvName || name.find('=') != std::string_view::npos ||
                          name.find('\0') != std::string_view::npos;
    const bool bad_value = value.size() > kMaxEnvValue || value.find('\0') != std::string_view::npos;
    if (bad_name || bad_value) {
        if (!error_) {
            error_ = Error{"invalid", bad_name ? "invalid environment variable name" : "invalid environment value", 0};
        }
        return *this;
    }
    for (auto& [k, v] : vars_) {
        if (same_name(k, name)) {
            v.assign(value);
            return *this;
        }
    }
    vars_.emplace_back(std::string(name), std::string(value));
    return *this;
}

Environment& Environment::remove(std::string_view name) {
    std::erase_if(vars_, [&](const auto& kv) { return same_name(kv.first, name); });
    return *this;
}

Environment& Environment::inherit(std::string_view name) {
    if (auto v = parent_get(name)) set(name, *v);
    return *this;
}

Environment& Environment::harden_for_models() {
    set("TORCH_FORCE_WEIGHTS_ONLY_LOAD", "1");
    set("HF_HUB_DISABLE_TELEMETRY", "1");
    set("HF_HUB_DISABLE_IMPLICIT_TOKEN", "1");
    remove("TORCH_FORCE_NO_WEIGHTS_ONLY_LOAD");
    remove("HF_HUB_TRUST_REMOTE_CODE");
    return *this;
}

std::optional<std::string> Environment::get(std::string_view name) const {
    for (const auto& [k, v] : vars_) {
        if (same_name(k, name)) return v;
    }
    return std::nullopt;
}

bool Environment::contains(std::string_view name) const noexcept {
    return std::ranges::any_of(vars_, [&](const auto& kv) { return same_name(kv.first, name); });
}

std::vector<std::string> Environment::entries() const {
    std::vector<std::string> out;
    out.reserve(vars_.size());
    for (const auto& [k, v] : vars_) out.push_back(std::format("{}={}", k, v));
    return out;
}

bool is_safe_argument(std::string_view value, const ArgumentPolicy& policy) noexcept {
    if (value.size() > policy.max_bytes) return false;
    if (value.empty()) return policy.allow_empty;
    if (value.front() == '-' && !policy.allow_leading_dash) return false;
    std::size_t i = 0;
    while (i < value.size()) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c < 0x20 && c != '\t') return false;   // NUL, newlines, escape sequences
        if (c == 0x7F) return false;
        const std::size_t n = utf8_length(value, i);
        if (n == 0) return false;
        i += n;
    }
    return true;
}

Result<std::filesystem::path> resolve_executable(std::string_view name, Lookup lookup, std::string_view path_value) {
    if (name.empty() || name.find('\0') != std::string_view::npos || name.size() > 4096) {
        return fail("invalid", "invalid executable name");
    }
#if ASTRALA_WINDOWS
    // Windows: "\" and "/" both separate folders; PATH entries are separated by ';'; a bare name without extension
    // is tried as name.exe and name.com (never .bat/.cmd: no cmd.exe).
    const auto wide = win::widen(name);
    if (!wide) return fail("invalid", "invalid executable name");
    if (name.find_first_of("/\\:") != std::string_view::npos || lookup == Lookup::absolute_only) {
        const std::filesystem::path p(*wide);
        if (!p.is_absolute()) return fail("invalid", "the executable must be given as an absolute path");
        if (!is_executable_file(p)) return fail("not_found", std::format("not an executable file: {}", name));
        return p;
    }
    std::vector<std::wstring> names = {*wide};
    if (!std::filesystem::path(*wide).has_extension()) names = {*wide + L".exe", *wide + L".com"};
    std::size_t start = 0;
    while (start <= path_value.size()) {
        auto end = path_value.find(';', start);
        if (end == std::string_view::npos) end = path_value.size();
        auto dir = path_value.substr(start, end - start);
        if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') dir = dir.substr(1, dir.size() - 2);
        const auto wdir = win::widen(dir);
        if (wdir && !wdir->empty() && std::filesystem::path(*wdir).is_absolute()) {
            for (const auto& n : names) {
                const std::filesystem::path candidate = std::filesystem::path(*wdir) / n;
                if (is_executable_file(candidate)) return candidate;
            }
        }
        start = end + 1;
    }
    return fail("not_found", std::format("{} was not found on PATH", name));
#else
    if (name.find('/') != std::string_view::npos || lookup == Lookup::absolute_only) {
        const std::filesystem::path p(name);
        if (!p.is_absolute()) return fail("invalid", "the executable must be given as an absolute path");
        if (!is_executable_file(p)) return fail("not_found", std::format("not an executable file: {}", name));
        return p;
    }
    std::size_t start = 0;
    while (start <= path_value.size()) {
        auto end = path_value.find(':', start);
        if (end == std::string_view::npos) end = path_value.size();
        const auto dir = path_value.substr(start, end - start);
        if (!dir.empty() && dir.front() == '/' && dir.find('\0') == std::string_view::npos) {
            const std::filesystem::path candidate = std::filesystem::path(dir) / std::filesystem::path(name);
            if (is_executable_file(candidate)) return candidate;
        }
        start = end + 1;
    }
    return fail("not_found", std::format("{} was not found on PATH", name));
#endif
}

}   // namespace astrala::proc
