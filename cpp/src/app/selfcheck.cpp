// Python matched: astrala/selfcheck.py (run, fatal, harden_data_dir, _wide_proxy, _loose).
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>

#include "astrala/app/pipeline.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/json.hpp"
#include "internal.hpp"

namespace astrala::app::selfcheck {

namespace {

constexpr std::array<std::string_view, 4> kLevels = {"critical", "warning", "info", "ok"};
constexpr std::array<std::string_view, 3> kLoopback = {"127.0.0.1", "localhost", "::1"};

Json item(std::string_view id, std::string_view level, std::string_view title, std::string_view detail = "",
          std::string_view fix = "") {
    return Json::object({{"id", id}, {"level", level}, {"title", title}, {"detail", detail}, {"fix", fix}});
}

#if ASTRALA_WINDOWS
std::filesystem::path utf8_path(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }
#endif

// lstat-free stat (Python Path.stat() follows links), True when group/others have any bit.
bool loose(const std::string& path) {
#if ASTRALA_WINDOWS
    // The permission bits astrala::fs reads back from the file's DACL (group = BUILTIN\\Users, others = Everyone).
    std::error_code ec;
    const auto real = std::filesystem::weakly_canonical(utf8_path(path), ec);
    const auto m = fs::get_mode(ec ? utf8_path(path) : real);
    return m && (*m & 077) != 0;
#else
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return false;
    return (st.st_mode & 077) != 0;
#endif
}

bool exists(const std::string& path) {
#if ASTRALA_WINDOWS
    std::error_code ec;
    return std::filesystem::exists(utf8_path(path), ec);
#else
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
#endif
}

#if ASTRALA_WINDOWS
// The Windows twin of "running as root": an elevated (administrator) token.
bool elevated() noexcept {
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == 0) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    const bool ok = ::GetTokenInformation(token, TokenElevation, &e, sizeof e, &n) != 0;
    ::CloseHandle(token);
    return ok && e.TokenIsElevated != 0;
}
#endif

std::string expand(std::string p) {
    if (p.starts_with("~")) {
        if (const char* home = std::getenv("HOME")) p = std::string(home) + p.substr(1);
    }
    return p;
}

bool wide_proxy(std::string_view entry) {
    const auto slash = entry.find('/');
    if (!security::valid_network(entry)) return false;
    const bool v6 = entry.substr(0, slash).find(':') != std::string_view::npos;
    const int max = v6 ? 128 : 32;
    int prefix = max;
    if (slash != std::string_view::npos) prefix = text::parse_int<int>(entry.substr(slash + 1)).value_or(max);
    return prefix == 0 || (!v6 && prefix < 8) || (v6 && prefix < 16);
}

bool contains(const std::vector<std::string>& v, std::string_view s) { return std::ranges::find(v, s) != v.end(); }

std::string basename(const std::string& p) { return std::filesystem::path(p).filename().string(); }

}   // namespace

std::vector<std::string> harden_data_dir(std::string_view data_dir) {
    const std::string data(data_dir);
    std::vector<std::pair<std::string, mode_t>> targets = {{data, 0700}};
    for (const char* name : {"config.json", "astrala.db", "astrala.db-wal", "astrala.db-shm", "models.ini"})
        targets.emplace_back(data + "/" + name, 0600);
    for (const char* sub : {"runtime", "logs", "backups", "agents", "uploads", "kb", "media", "icons"})
        targets.emplace_back(data + "/" + sub, 0700);
    std::vector<std::string> changed;
    for (const auto& [path, mode] : targets) {
#if ASTRALA_WINDOWS
        // astrala::fs modes: an explicit DACL; a link (any reparse point) is left alone as lstat + S_ISLNK does.
        std::error_code ec;
        const auto p = utf8_path(path);
        const auto status = std::filesystem::symlink_status(p, ec);
        if (ec || !std::filesystem::exists(status) || std::filesystem::is_symlink(status) || std::filesystem::is_other(status)) continue;
        const auto cur = fs::get_mode(p);
        if (!cur || (*cur & 077) == 0) continue;
        if (fs::set_mode(p, mode)) changed.push_back(basename(path));
#else
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) continue;
        if ((st.st_mode & 077) == 0) continue;
        if (::chmod(path.c_str(), mode) == 0) changed.push_back(basename(path));
#endif
    }
    return changed;
}

std::vector<Json> run(const Config& cfg, std::string_view host_in, std::optional<std::string_view> token,
                      db::Database* db, std::string_view data_dir) {
    const std::string data(data_dir);
    const auto& srv = cfg.server;
    const std::string host = host_in.empty() ? srv.host : std::string(host_in);
    const bool exposed = std::ranges::find(kLoopback, host) == kLoopback.end();
    const bool tls = !srv.tls_cert.empty() && !srv.tls_key.empty();
    const bool https_public = srv.public_url.starts_with("https://");
    std::vector<Json> out;

    if (cfg.is_server()) {
        if (exposed && !tls && srv.trusted_proxies.empty()) {
            out.push_back(item("transport", "critical", "Listening on the network without TLS",
                               "Passwords, session cookies and keys would travel unencrypted.",
                               "Set server.tls_cert and server.tls_key, or put a TLS reverse proxy in front and list its "
                               "address in server.trusted_proxies. (server.allow_insecure_http = true overrides this for an "
                               "isolated test network.)"));
        } else if (!exposed && !tls && !https_public) {
            out.push_back(item("transport", "info", "Loopback only, no TLS",
                               "Fine on this machine; an internet-facing deployment needs HTTPS.", ""));
        } else {
            out.push_back(item("transport", "ok", "Transport is encrypted (TLS here or at the trusted proxy)"));
        }
        if (exposed && !srv.public_url.empty() && !https_public)
            out.push_back(item("public_url", "warning", "server.public_url is not https",
                               "Links in invitations and the single sign-on redirect use this address.",
                               "Use the https:// address people reach the server at."));
        if (srv.public_url.empty())
            out.push_back(item("public_url", "warning", "server.public_url is not set",
                               "Only loopback and IP-address Host headers are accepted and links cannot be built.",
                               "Set server.public_url to the public https:// address."));
        std::vector<std::string> wide;
        for (const auto& p : srv.trusted_proxies) {
            if (wide_proxy(p)) wide.push_back(p);
        }
        if (!wide.empty())
            out.push_back(item("trusted_proxies", "critical", "server.trusted_proxies trusts (almost) every address",
                               std::format("{}: any client could forge its address and the https flag, defeating rate "
                                           "limits and lockouts.", text::join(wide, ", ")),
                               "List only the reverse proxy's own address or its private subnet."));
        if (cfg.auth.cookie_secure == "false" && (exposed || https_public))
            out.push_back(item("cookie_secure", exposed ? "critical" : "warning", "auth.cookie_secure = false",
                               "Session cookies would be sent over plain http.",
                               "Remove the setting (the default follows the request)."));
        if (cfg.auth.registration == "open") {
            const bool domains = !cfg.auth.allowed_email_domains.empty();
            out.push_back(item("registration", domains ? "info" : "warning", "Open registration",
                               std::format("Anyone who can reach the server can create an account{}.",
                                           domains ? " with an allowed e-mail domain" : ""),
                               "Use auth.registration = \"invite\" unless this is intended."));
        }
        for (std::string_view role : {"user", "builder"}) {
            const auto& names = cfg.tools_for(role);
            std::vector<std::string> host_tools;
            for (auto t : app::host_tools()) {
                if (contains(names, "*") || contains(names, t)) host_tools.emplace_back(t);
            }
            std::ranges::sort(host_tools);
            if (!host_tools.empty())
                out.push_back(item(std::format("host_tools_{}", role), "warning", std::format("Role '{}' may use host tools", role),
                                   std::format("{}: these read and change files or run commands as the server's "
                                               "operating-system account.", text::join(host_tools, ", ")),
                                   std::format("Remove them from tools.{} unless every {} is trusted like an admin.", role, role)));
            if (contains(cfg.tools.allow_auto_mode, role))
                out.push_back(item(std::format("auto_mode_{}", role), "warning", std::format("Role '{}' may use Auto mode", role),
                                   "Tool calls then run without asking; a prompt injection needs no approval.",
                                   "Keep tools.allow_auto_mode = [\"admin\"]."));
            if (contains(cfg.tools.allow_mcp, role))
                out.push_back(item(std::format("mcp_{}", role), "info", std::format("Role '{}' may use MCP tools", role),
                                   "MCP servers are configured by admins; their tools act with whatever those servers can do."));
        }
        if (cfg.tools.builders_can_author_code)
            out.push_back(item("author_code", "warning", "Builders may write custom tool code",
                               "Custom tools are code that runs on the server: every builder can execute code as the server account.",
                               "Set tools.builders_can_author_code = false unless builders are trusted like admins."));
        if (db != nullptr) {
            if (auto admins = db->query("SELECT id, totp_secret FROM users WHERE role='admin' AND disabled=0"); admins) {
                if (admins->empty()) {
                    out.push_back(item("no_admin", "warning", "No administrator account yet", "",
                                       "astrala-server --config <file> --create-admin you@example.com"));
                } else if (cfg.auth.local_accounts &&
                           std::ranges::any_of(*admins, [](const db::Row& r) { return !r["totp_secret"].truthy(); })) {
                    out.push_back(item("admin_totp", "info", "An administrator signs in without a second factor", "",
                                       "Settings → Account → Authenticator app."));
                }
            }
            if (auto wild = db->one(R"(SELECT COUNT(*) AS n FROM web_keys WHERE enabled=1 AND allowed_origins LIKE '%"*"%')"); wild && *wild) {
                const auto n = (**wild).int_or("n", 0);
                if (n != 0)
                    out.push_back(item("wildcard_origins", "warning", std::format("{} web key(s) allow every origin", n),
                                       "Any website can embed those agents and spend their quota.",
                                       "List the sites that may embed each agent (Agent Studio → Publish → keys)."));
            }
        }
    } else {
        if (exposed) {
            out.push_back(item("local_exposed", "warning", "Local mode is listening on the network",
                               std::format("Everyone with the access token is the owner and can run tools on this machine{}.",
                                           tls ? "" : "; the token travels unencrypted"),
                               "Use server mode (accounts, roles, HTTPS) for anything but a trusted home network."));
            if (token && !token->empty() && text::utf8_length(*token) < 16)
                out.push_back(item("weak_token", "critical", "The access token is shorter than 16 characters",
                                   "A short shared token can be guessed.", "Omit --token to have a random one generated."));
        } else {
            out.push_back(item("transport", "ok", "Loopback only: other machines cannot connect"));
        }
    }

    std::vector<std::string> loose_names;
    for (const std::string& p : {data, data + "/config.json", data + "/astrala.db"}) {
        if (exists(p) && loose(p)) loose_names.push_back(basename(p));
    }
    if (!loose_names.empty()) {
        out.push_back(item("data_permissions", "warning", "Other accounts on this machine can read the data folder",
                           std::format("{} (conversations, provider API keys, password hashes).", text::join(loose_names, ", ")),
                           std::format("chmod -R go-rwx {}", data)));
    } else {
        out.push_back(item("data_permissions", "ok", "The data folder is private to the server's account"));
    }
    if (cfg.is_server()) {
        std::vector<std::pair<std::string, std::string>> named = {{"the TLS private key", srv.tls_key}};
        for (const auto& p : cfg.auth.oidc) {
            if (p.enabled && !p.client_secret_file.empty())
                named.emplace_back(std::format("the client secret of sign-in provider '{}'", p.id), p.client_secret_file);
        }
        std::vector<std::string> exposed_files;
        for (const auto& [label, f] : named) {
            if (f.empty()) continue;
            const std::string path = expand(f);
            std::error_code ec;
            if (std::filesystem::is_regular_file(path, ec) && loose(path)) exposed_files.push_back(label);
        }
        if (!exposed_files.empty())
            out.push_back(item("secret_files", "warning", "A secret file can be read by other accounts on this machine",
                               std::format("Readable by group or others: {}.", text::join(exposed_files, ", ")),
                               "chmod 600 the file and make the server's account its owner."));
    }
#if ASTRALA_WINDOWS
    if (elevated())
#else
    if (::geteuid() == 0)
#endif
        out.push_back(item("root", "warning", "Running as root",
                           "Host tools, custom tools and the model runtime inherit full control of the machine.",
                           "Run as an unprivileged account."));
    std::ranges::stable_sort(out, [](const Json& a, const Json& b) {
        auto rank = [](const Json& j) {
            return static_cast<std::size_t>(std::ranges::find(kLevels, j["level"].str()) - kLevels.begin());
        };
        return rank(a) < rank(b);
    });
    return out;
}

std::vector<Json> fatal(const Config& cfg, const std::vector<Json>& findings) {
    std::vector<Json> out;
    for (const auto& f : findings) {
        if (f["level"].str() != "critical") continue;
        if (cfg.is_server() && cfg.server.allow_insecure_http && f["id"].str() == "transport") continue;
        out.push_back(f);
    }
    return out;
}

}   // namespace astrala::app::selfcheck
