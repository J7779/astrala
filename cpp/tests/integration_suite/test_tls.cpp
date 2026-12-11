// Port of tests/integration/test_tls.py (slice I6).
// Built-in TLS, for real: a self-signed certificate from deploy/make-dev-cert.sh, a server-mode Astrala on a free port
// serving HTTPS directly, HSTS on responses and Secure (__Host-) cookies.
// Scratch data only (.test-data/<owner>/<build>-tls-test/), never port 8080. Skipped when openssl is missing.
// The Python file's ssl-module handshakes (test_old_tls_versions_are_refused) are done with the openssl command-line
// client, the same program the skip condition looks for.
#if ASTRALA_WINDOWS
#include "kit/kit.hpp"

TEST(test_tls_windows) { ::astrala::kit::skip("POSIX only: deploy/make-dev-cert.sh (/bin/sh), the openssl command-line client and posix_spawn"); }

KIT_MAIN
#else
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <utility>
#include <vector>

#include "i5_util.hpp"
#include "kit/lifecycle.hpp"

extern char** environ;

using namespace astrala::kit;
using namespace i5;

namespace {

constexpr std::string_view ADMIN_EMAIL = "admin@example.com";
constexpr std::string_view ADMIN_PASSWORD = "tls-test-Password-1";

std::optional<std::string> which(std::string_view name) {
    const auto path = getenv_str("PATH").value_or("/usr/bin:/bin");
    std::size_t at = 0;
    while (at <= path.size()) {
        const auto end = path.find(':', at);
        const std::string dir = path.substr(at, end == std::string::npos ? std::string::npos : end - at);
        if (!dir.empty()) {
            const stdfs::path p = stdfs::path(dir) / name;
            if (::access(p.c_str(), X_OK) == 0) return p.string();
        }
        if (end == std::string::npos) break;
        at = end + 1;
    }
    return std::nullopt;
}

struct Tls {
    stdfs::path base_dir;
    std::string base;
    std::uint16_t port = 0, redirect_port = 0;
    pid_t pid = -1;
    std::unique_ptr<Http> client;
    std::uint64_t live = 0;
    ~Tls() {
        client.reset();
        if (pid > 0) {
            ::kill(pid, SIGTERM);
            int st = 0;
            const double t0 = now_s();
            while (::waitpid(pid, &st, WNOHANG) == 0) {
                if (now_s() - t0 > 25) {
                    ::kill(pid, SIGKILL);
                    ::waitpid(pid, &st, 0);
                    break;
                }
                sleep_s(0.1);
            }
        }
        if (live) lifecycle_unregister(live);
    }
};

Tls& tls_server() {
    return fixture<Tls>("tls_server", [] {
        if (!which("openssl")) skip("openssl is not installed");
        auto t = std::make_shared<Tls>();
        t->base_dir = run_dir("tls-test");   // shutil.rmtree(BASE_DIR) + fresh
        const stdfs::path certs = t->base_dir / "certs";
        auto made_cert = run_command({"sh", (repo_root() / "deploy" / "make-dev-cert.sh").string(), certs.string()}, environ_pairs(), {}, {},
                                     std::chrono::seconds(60));
        ASSERT_MSG(made_cert.returncode == 0, made_cert.output);   // check=True
        PY_ASSERT(stdfs::is_regular_file(certs / "cert.pem") && stdfs::is_regular_file(certs / "key.pem"));

        const stdfs::path data = make_data("tls-test-data", {.lfm = false});
        t->redirect_port = free_port();
        t->port = free_port();
        PY_ASSERT(t->port != 8080);
        t->base = std::format("https://127.0.0.1:{}", t->port);
        const stdfs::path cfg = t->base_dir / "astrala.toml";
        write_file(cfg, std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\npublic_url = \"{}\"\n"
                                    "tls_cert = \"{}\"\ntls_key = \"{}\"\nhttp_redirect_port = {}\n",
                                    t->port, t->base, (certs / "cert.pem").string(), (certs / "key.pem").string(), t->redirect_port));
        auto env = harness_env({{"ASTRALA_DATA", data.string()}, {"ASTRALA_MODELS", (repo_root() / "models").string()},
                                {"NO_PROXY", "127.0.0.1,localhost"}, {"no_proxy", "127.0.0.1,localhost"}});
        const stdfs::path log = t->base_dir / "server.log";
        // The documented first step: --create-admin with the password from the environment.
        auto admin_env = env;
        env_set(admin_env, "ASTRALA_ADMIN_PASSWORD", ADMIN_PASSWORD);
        auto made = run_command(server_cmd({"--config", cfg.string(), "--create-admin", std::string(ADMIN_EMAIL)}), admin_env, repo_root(), {},
                                std::chrono::seconds(120));
        ASSERT_MSG(made.returncode == 0, made.output);
        PY_ASSERT(has(made.output, "Administrator ready") && !has(made.output, ADMIN_PASSWORD));

        // subprocess.Popen(server_cmd(--config, --no-load), stdout=log, stderr=STDOUT, env=env, cwd=ROOT)
        const auto argv_s = server_cmd({"--config", cfg.string(), "--no-load"});
        std::vector<char*> argv;
        for (const auto& a : argv_s) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        std::vector<std::string> env_s;
        for (const auto& [k, v] : env) env_s.push_back(k + "=" + v);
        std::vector<char*> envp;
        for (auto& e : env_s) envp.push_back(e.data());
        envp.push_back(nullptr);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
#if ASTRALA_MACOS
        posix_spawn_file_actions_addchdir(&fa, repo_root().c_str());
#else
        posix_spawn_file_actions_addchdir_np(&fa, repo_root().c_str());
#endif
        const int rc = posix_spawn(&t->pid, argv[0], &fa, nullptr, argv.data(), envp.data());
        posix_spawn_file_actions_destroy(&fa);
        if (rc != 0) throw std::runtime_error(std::format("could not start the server: {}", rc));
        t->live = lifecycle_register(std::format("tls server pid {}", t->pid));

        t->client = std::make_unique<Http>("", HttpOptions{.timeout = 5, .verify = false});
        const double t0 = now_s();
        while (true) {
            int st = 0;
            if (::waitpid(t->pid, &st, WNOHANG) == t->pid) {
                t->pid = -1;
                const std::string l = read_file(log);
                throw std::runtime_error("server exited:\n" + l.substr(l.size() > 3000 ? l.size() - 3000 : 0));
            }
            try {
                if (t->client->get(t->base + "/healthz", {.timeout = 1.0}).status_code == 200) break;
            } catch (const std::exception&) {
            }
            if (now_s() - t0 > 60) {
                const std::string l = read_file(log);
                throw std::runtime_error("server did not start:\n" + l.substr(l.size() > 3000 ? l.size() - 3000 : 0));
            }
            sleep_s(0.2);
        }
        return t;
    });
}

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
std::vector<std::string> attrs_of(const std::string& cookie) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (true) {
        const auto e = cookie.find(';', at);
        std::string part = cookie.substr(at, e == std::string::npos ? std::string::npos : e - at);
        const auto b = part.find_first_not_of(' ');
        const auto f = part.find_last_not_of(' ');
        out.push_back(b == std::string::npos ? std::string() : lower(part.substr(b, f - b + 1)));
        if (e == std::string::npos) break;
        at = e + 1;
    }
    return out;
}
bool in(const std::vector<std::string>& v, std::string_view x) { return std::ranges::find(v, x) != v.end(); }

TEST(test_healthz_over_https_with_hsts) {
    auto& t = tls_server();
    auto r = t.client->get(t.base + "/healthz");
    PY_ASSERT(r.status_code == 200 && r.json() == J(R"({"ok": true})"));
    PY_ASSERT(r.url.starts_with("https://"));
    PY_ASSERT(has(r.headers.value("strict-transport-security"), "max-age="));
}

TEST(test_readyz_over_https) {
    auto& t = tls_server();
    auto r = t.client->get(t.base + "/readyz");
    PY_ASSERT(r.status_code == 200 && key(r.json(), "ok") == Json(true));
}

TEST(test_login_page_sets_secure_host_prefixed_cookies) {
    auto& t = tls_server();
    auto r = t.client->get(t.base + "/login");
    PY_ASSERT(r.status_code == 200);
    const auto cookies = r.headers.get_all("set-cookie");
    ASSERT_MSG(!cookies.empty(), "the login page should set its form cookie");
    for (const auto& c : cookies) {
        const auto attrs = attrs_of(c);
        ASSERT_MSG(in(attrs, "secure"), c);
        ASSERT_MSG(in(attrs, "httponly"), c);
        ASSERT_MSG(c.starts_with("__Host-"), c);
    }
    PY_ASSERT(has(r.headers.value("strict-transport-security"), "max-age="));
}

TEST(test_password_sign_in_sets_secure_session_cookie) {
    auto& t = tls_server();
    Http c("", {.timeout = 10, .verify = false});
    auto r = c.post(t.base + "/auth/login", {.json = obj({{"email", Json(ADMIN_EMAIL)}, {"password", Json(ADMIN_PASSWORD)}}),
                                             .headers = {{"Origin", t.base}}});
    ASSERT_MSG(r.status_code == 200, r.text);
    PY_ASSERT(key(key(r.json(), "user"), "role") == Json("admin"));
    std::vector<std::string> session;
    for (const auto& x : r.headers.get_all("set-cookie"))
        if (x.starts_with("__Host-astrala_session=")) session.push_back(x);
    ASSERT_MSG(!session.empty(), r.headers.value("set-cookie"));
    const auto attrs = attrs_of(session[0]);
    PY_ASSERT(in(attrs, "secure") && in(attrs, "httponly") && in(attrs, "path=/"));
}

TEST(test_plain_http_is_not_served) {
    auto& t = tls_server();
    Http plain("", {.timeout = 3});
    Response r;
    try {
        r = plain.get(std::format("http://127.0.0.1:{}/healthz", t.port));
    } catch (const TransportError&) {
        return;
    }
    PY_ASSERT(r.status_code != 200);
}

struct Handshake {
    bool ok = false;
    std::string version, cipher, output;
};

// ssl.SSLContext(PROTOCOL_TLS_CLIENT) without verification, min = max = `version`, optional cipher list, then
// tls.version() / tls.cipher()[0] — through `openssl s_client`.
Handshake handshake(std::uint16_t port, std::string_view version, std::string_view ciphers = {}) {
    std::vector<std::string> argv{*which("openssl"), "s_client", "-connect", std::format("127.0.0.1:{}", port), "-servername", "localhost",
                                  std::string(version)};
    if (!ciphers.empty()) {
        argv.push_back("-cipher");
        argv.push_back(std::string(ciphers));
    }
    auto r = run_command(argv, environ_pairs(), {}, "Q\n", std::chrono::seconds(15));
    Handshake h;
    h.output = r.output;
    static const std::regex re(R"(New, (TLSv[0-9.]+), Cipher is ([A-Za-z0-9_\-]+))");
    std::smatch m;
    if (r.returncode == 0 && std::regex_search(r.output, m, re) && m[2].str() != "0000") {
        h.ok = true;
        h.version = m[1].str();
        h.cipher = m[2].str();
    }
    return h;
}

// TLS 1.2 and 1.3 only; with TLS 1.2 only forward-secret AEAD suites.
TEST(test_old_tls_versions_are_refused) {
    auto& t = tls_server();
    const auto h13 = handshake(t.port, "-tls1_3");
    ASSERT_MSG(h13.ok && h13.version == "TLSv1.3", h13.output);
    const auto h12 = handshake(t.port, "-tls1_2");
    ASSERT_MSG(h12.ok && h12.version == "TLSv1.2" && h12.cipher.starts_with("ECDHE-") &&
                   (has(h12.cipher, "GCM") || has(h12.cipher, "CHACHA20")),
               h12.cipher + "\n" + h12.output);
    for (std::string_view old : {"-tls1", "-tls1_1"}) {
        const auto h = handshake(t.port, old, "ALL:@SECLEVEL=0");
        ASSERT_MSG(!h.ok, std::string(old) + " was accepted: " + h.version + " " + h.cipher);   // pytest.raises(SSLError, OSError)
    }
    // TLS 1.2 without forward secrecy or with CBC is not offered
    const auto weak = handshake(t.port, "-tls1_2", "AES128-SHA:AES256-SHA:AES128-GCM-SHA256:ECDHE-RSA-AES128-SHA:@SECLEVEL=0");
    ASSERT_MSG(!weak.ok, "weak TLS 1.2 suite accepted: " + weak.cipher);
}

TEST(test_the_plain_http_port_only_redirects) {
    auto& t = tls_server();
    Http c("", {.timeout = 5});
    auto r = c.get(std::format("http://127.0.0.1:{}/login?next=%2F", t.redirect_port), {.follow_redirects = false});
    PY_ASSERT(r.status_code == 308 && hdr(r, "location") == t.base + "/login?next=%2F");
    PY_ASSERT(r.text.empty() && !r.headers.contains("set-cookie"));
    r = c.post(std::format("http://127.0.0.1:{}/auth/login", t.redirect_port),
               {.json = obj({{"email", Json(ADMIN_EMAIL)}, {"password", Json("x")}}), .follow_redirects = false});
    PY_ASSERT(r.status_code == 308 && hdr(r, "location") == t.base + "/auth/login");
}

TEST(test_plain_http_to_the_https_port_gets_nothing) {
    auto& t = tls_server();
    Http c("", {.timeout = 5});
    bool raised = false;
    try {
        (void)c.get(std::format("http://127.0.0.1:{}/healthz", t.port));
    } catch (const TransportError&) {
        raised = true;
    }
    ASSERT_MSG(raised, "pytest.raises(httpx.HTTPError): DID NOT RAISE");
}

}   // namespace

KIT_MAIN
#endif   // !ASTRALA_WINDOWS
