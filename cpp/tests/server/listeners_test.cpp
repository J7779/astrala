// Item 35 (2026-12-09), the structural guard: with the real feature table, every TCP port this process listens on
// is declared to the guarded clients' own-listener registry: the main listener, the LAN listener (lanserve) while
// it runs, the built-in TLS listener and the HTTP-to-HTTPS redirect port. Compared with the sockets the process
// really has open (the kernel's per-descriptor socket info), so a new listener anywhere that forgets to declare
// itself fails here. After shutdown nothing is declared.
#if ASTRALA_WINDOWS
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/process.hpp"
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <filesystem>
#include <format>
#include <set>
#include <string>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/pipeline.hpp"
#include "support.hpp"
#include "test.hpp"

#if ASTRALA_HAVE_TLS
#include "tls_listeners.hpp"
#endif
#if ASTRALA_HAVE_NETCLIENT
#include "astrala/netclient/client.hpp"
#endif

#if !ASTRALA_WINDOWS
extern char** environ;
#endif

namespace astrala::server {
std::vector<const astrala::app::Feature*> linked_features();
}

using astrala::Json;
using astrala::testing::TestApp;

namespace {

constexpr std::uint16_t kLanPort = 18332;        // WP-01's range (18300-18349)
constexpr std::uint16_t kRedirectPort = 18333;

// Every listening port of this process that is not declared ("" when all are).
std::string undeclared() {
    std::set<std::uint16_t> declared;
    for (const auto& [h, p] : astrala::app::own_listener_list()) declared.insert(p);
    std::string out;
    for (const std::uint16_t p : astrala::app::listening_ports_of_this_process())
        if (!declared.contains(p)) out += std::format(" {}", p);
    return out;
}

bool declared(std::uint16_t port) {
    const auto list = astrala::app::own_listener_list();
    return std::ranges::any_of(list, [&](const auto& l) { return l.second == port; });
}

#if ASTRALA_HAVE_NETCLIENT
bool guarded_refuses(const std::string& url) {
    astrala::netclient::Limits l;
    l.connect_timeout = std::chrono::milliseconds(2000);
    l.total_timeout = std::chrono::milliseconds(4000);
    auto r = astrala::netclient::Client(astrala::netclient::Policy::local_owner()).fetch({.url = url}, l);
    return !r && r.error().code == "blocked";
}
#endif

}   // namespace

TEST(every_listening_socket_is_an_own_listener) {
    {
        TestApp app({.features = astrala::server::linked_features(), .mode = "local", .name = "listeners-all"});
        REQUIRE(app.ok());
        const auto ports = astrala::app::listening_ports_of_this_process();
        CHECK(std::ranges::find(ports, app.port()) != ports.end());   // the enumeration sees real sockets
        const std::string missing = undeclared();
        if (!missing.empty())
            ::astrala::test::report("undeclared listener", "listening but not declared:" + missing, std::source_location::current());
#if ASTRALA_HAVE_NETCLIENT
        CHECK(guarded_refuses(std::format("http://127.0.0.1:{}/api/status", app.port())));
#endif
        // The LAN listener, when this build has it: declared while it runs, removed when switched off.
        if (app.services().feature_loaded("lanserve")) {
            auto on = app.put("/api/lanserve", std::format(R"({{"enabled":true,"port":{},"interface":"127.0.0.1"}})", kLanPort));
            CHECK_EQ(on.status, 200);
            CHECK(declared(kLanPort));
            CHECK_EQ(undeclared(), std::string());
#if ASTRALA_HAVE_NETCLIENT
            CHECK(guarded_refuses(std::format("http://127.0.0.1:{}/healthz", kLanPort)));
#endif
            CHECK_EQ(app.put("/api/lanserve", R"({"enabled":false})").status, 200);
            CHECK(!declared(kLanPort));
        } else {
            std::fputs("  note: lanserve is not in this build; the LAN listener is covered in test_feat_publish\n", stderr);
        }
    }
    CHECK(astrala::app::own_listener_list().empty());
    CHECK(astrala::app::listening_ports_of_this_process().empty());
}

#if ASTRALA_HAVE_TLS
namespace {
// A throw-away self-signed certificate (openssl, in the test's scratch folder; no keychain is touched).
bool make_cert(const std::string& dir) {
    const std::string key = dir + "/key.pem", crt = dir + "/cert.pem";
#if ASTRALA_WINDOWS
    // openssl.exe next to the test program (the MSYS2 CLANG64 build), through the proc library.
    auto exe = astrala::proc::current_executable();
    if (!exe) return false;
    const auto ssl = (exe->parent_path() / "openssl.exe").u8string();
    astrala::proc::SpawnOptions o;
    o.argv = {std::string(ssl.begin(), ssl.end()), "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", crt,
              "-days", "1", "-subj", "/CN=localhost"};
    o.env = astrala::proc::Environment::scrubbed_parent();
    auto p = astrala::proc::Process::spawn(o);
    if (!p) return false;
    const auto st = p->wait();
    return st.success() && std::filesystem::exists(crt);
#else
    std::vector<std::string> args = {"/usr/bin/openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key,
                                     "-out", crt, "-days", "1", "-subj", "/CN=localhost"};
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) return false;
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 && std::filesystem::exists(crt);
#endif
}
}   // namespace

// The TLS listener (an ephemeral port here) and the redirect port, started as main() starts them.
TEST(tls_listener_and_redirect_port_are_own_listeners) {
    {
        const Json cfg = Json::object({{"mode", "server"},
                                       {"server", Json::object({{"allow_insecure_http", true}, {"http_redirect_port", kRedirectPort}})}});
        TestApp app({.features = astrala::server::linked_features(), .mode = "server", .config = cfg, .name = "listeners-tls",
                     .listen = false});
        REQUIRE(app.ok());
        REQUIRE(make_cert(app.folder()));
        auto identity = astrala::tls::Identity::from_files(app.folder() + "/cert.pem", app.folder() + "/key.pem");
        REQUIRE(identity.has_value());
        std::string said;
        auto started = astrala::server::start_tls_listeners(app.app(), app.services().config(), "127.0.0.1", "127.0.0.1", 0,
                                                            *identity, [&](const std::string& line) { said += line; });
        if (!started) std::fputs(std::format("  start_tls_listeners: {} {}\n", started.error().code, started.error().message).c_str(), stderr);
        REQUIRE(started.has_value());
        const std::uint16_t tls_port = started->main->port();
        REQUIRE(started->redirect != nullptr);
        CHECK(tls_port != 0);
        CHECK(declared(tls_port));
        CHECK(declared(kRedirectPort));
        CHECK_EQ(undeclared(), std::string());
#if ASTRALA_HAVE_NETCLIENT
        CHECK(guarded_refuses(std::format("https://127.0.0.1:{}/api/status", tls_port)));
        CHECK(guarded_refuses(std::format("http://localhost:{}/", kRedirectPort)));
#endif
        started->stop();
        app.app().shutdown();
        CHECK(!declared(tls_port));
        CHECK(!declared(kRedirectPort));
    }
    CHECK(astrala::app::own_listener_list().empty());
}
#endif
