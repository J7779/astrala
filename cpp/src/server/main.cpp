// astrala-server: the C++ server process. Python matched: server.py main(), _create_admin(), _watch_parent(),
// lan_ip(), the argparse definition; uvicorn's SIGINT/SIGTERM handling (graceful stop, a second signal exits).
#if ASTRALA_WINDOWS
#include "netsock.hpp"   // cpp/src/http; before windows.h (winsock2.h)

#include <windows.h>
#include <shellapi.h>
#include <stdlib.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <termios.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <format>
#include <iostream>
#include <span>
#include <string>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "astrala/app/limits.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/app/version.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/log.hpp"
#include "astrala/base/text.hpp"
#include "astrala/proc/guardian.hpp"
#if ASTRALA_HAVE_TLS
#include "astrala/tls/redirect.hpp"
#include "astrala/tls/tls.hpp"
#include "tls_listeners.hpp"
#endif

namespace astrala::server {
std::vector<const app::Feature*> linked_features();   // features_generated.cpp
}

namespace {

using namespace astrala;

constexpr std::string_view kUsage =
    "usage: astrala-server [-h] [--model MODEL] [--config CONFIG] [--host HOST] [--port PORT] [--token TOKEN] [--no-load]\n"
    "                      [--agents-lan [PORT]] [--create-admin EMAIL] [--root ROOT] [--routes] [--version]\n";

struct Cli {
    std::optional<std::string> model, config, host, token, agents_lan, create_admin, root;
    std::optional<int> port;
    bool no_load = false, routes = false, version = false, help = false;
};

void say(std::string_view text) {
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fflush(stdout);
}

[[noreturn]] void usage_error(std::string_view message) {
    std::fprintf(stderr, "%.*sastrala-server: error: %.*s\n", static_cast<int>(kUsage.size()), kUsage.data(),
                 static_cast<int>(message.size()), message.data());
    std::exit(2);
}

Cli parse_cli(std::span<char*> argv) {
    Cli cli;
    std::vector<std::string> unknown;
    for (std::size_t i = 1; i < argv.size(); ++i) {
        std::string a = argv[i];
        std::optional<std::string> inline_value;
        if (a.starts_with("--")) {
            if (const auto eq = a.find('='); eq != std::string::npos) {
                inline_value = a.substr(eq + 1);
                a.resize(eq);
            }
        }
        auto value = [&](std::string_view name) -> std::string {
            if (inline_value) return *inline_value;
            if (i + 1 >= argv.size() || (argv[i + 1][0] == '-' && argv[i + 1][1] != '\0' && !std::isdigit(static_cast<unsigned char>(argv[i + 1][1]))))
                usage_error(std::format("argument {}: expected one argument", name));
            return argv[++i];
        };
        if (a == "-h" || a == "--help") cli.help = true;
        else if (a == "--model" || a == "-m") cli.model = value("--model/-m");
        else if (a == "--config") cli.config = value("--config");
        else if (a == "--host") cli.host = value("--host");
        else if (a == "--port") {
            const std::string v = value("--port");
            auto n = text::parse_int<int>(text::trim(v));
            if (!n) usage_error(std::format("argument --port: invalid int value: '{}'", v));
            cli.port = *n;
        } else if (a == "--token") cli.token = value("--token");
        else if (a == "--no-load") cli.no_load = true;
        else if (a == "--agents-lan") {
            if (inline_value) cli.agents_lan = *inline_value;
            else if (i + 1 < argv.size() && argv[i + 1][0] != '-') cli.agents_lan = argv[++i];
            else cli.agents_lan = "1";
        } else if (a == "--create-admin") cli.create_admin = value("--create-admin");
        else if (a == "--root") cli.root = value("--root");
        else if (a == "--routes") cli.routes = true;
        else if (a == "--version") cli.version = true;
        else unknown.push_back(argv[i]);
    }
    if (!unknown.empty()) usage_error("unrecognized arguments: " + text::join(unknown, " "));
    return cli;
}

// server.lan_ip(): the address a UDP socket "connected" to a private address would use (no packet is sent).
#if ASTRALA_WINDOWS
std::optional<std::string> lan_ip() {
    if (!netsock::startup()) return std::nullopt;
    const netsock::Sock s = netsock::open_socket(AF_INET, SOCK_DGRAM, 0, false);
    if (!s.valid()) return std::nullopt;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(1);
    ::inet_pton(AF_INET, "10.255.255.255", &to.sin_addr);
    sockaddr_storage storage{};
    std::memcpy(&storage, &to, sizeof to);
    if (netsock::connect_to(s.get(), static_cast<const sockaddr*>(static_cast<const void*>(&storage)), sizeof to) != 0)
        return std::nullopt;
    sockaddr_storage me{};
    if (!netsock::local_address(s.get(), me) || me.ss_family != AF_INET) return std::nullopt;
    sockaddr_in mine{};
    std::memcpy(&mine, &me, sizeof mine);
    char buf[INET_ADDRSTRLEN] = {};
    if (::inet_ntop(AF_INET, &mine.sin_addr, buf, sizeof buf) == nullptr) return std::nullopt;
    return std::string(buf);
}
#else
std::optional<std::string> lan_ip() {
    fs::Fd s(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!s.valid()) return std::nullopt;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(1);
    ::inet_pton(AF_INET, "10.255.255.255", &to.sin_addr);
    sockaddr_storage storage{};
    std::memcpy(&storage, &to, sizeof to);
    if (::connect(s.get(), static_cast<const sockaddr*>(static_cast<const void*>(&storage)), sizeof to) != 0) return std::nullopt;
    sockaddr_storage me{};
    socklen_t len = sizeof me;
    if (::getsockname(s.get(), static_cast<sockaddr*>(static_cast<void*>(&me)), &len) != 0) return std::nullopt;
    sockaddr_in mine{};
    std::memcpy(&mine, &me, sizeof mine);
    char buf[INET_ADDRSTRLEN] = {};
    if (::inet_ntop(AF_INET, &mine.sin_addr, buf, sizeof buf) == nullptr) return std::nullopt;
    return std::string(buf);
}
#endif

// getpass(): the terminal, without echo.
#if ASTRALA_WINDOWS
// Windows: the console input mode without ENABLE_ECHO_INPUT (getpass's msvcrt path); piped input is read as is.
std::string read_password(std::string_view prompt) {
    say(prompt);
    const HANDLE in = ::GetStdHandle(STD_INPUT_HANDLE);
    DWORD old = 0;
    const bool tty = in != INVALID_HANDLE_VALUE && in != nullptr && ::GetConsoleMode(in, &old) != 0;
    if (tty) (void)::SetConsoleMode(in, old & ~static_cast<DWORD>(ENABLE_ECHO_INPUT));
    std::string line;
    std::getline(std::cin, line);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (tty) {
        (void)::SetConsoleMode(in, old);
        say("\n");
    }
    return line;
}

// SIGINT / SIGTERM / SIGHUP of the POSIX build: Ctrl-C, Ctrl-Break, closing the console window, log-off and shutdown
// (SetConsoleCtrlHandler), plus the in-process requests (restart, parent gone). The first one sets the stop event the
// main thread waits on; a second one while stopping exits at once (uvicorn: "forcing exit").
std::atomic<int> g_stop_count{0};
HANDLE g_stop_event = nullptr;

void request_stop() noexcept {
    if (g_stop_count.fetch_add(1) > 0) std::_Exit(130);
    if (g_stop_event != nullptr) (void)::SetEvent(g_stop_event);
}

BOOL WINAPI on_console_ctrl(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT: case CTRL_BREAK_EVENT: case CTRL_CLOSE_EVENT: case CTRL_LOGOFF_EVENT: case CTRL_SHUTDOWN_EVENT:
            request_stop();
            // For close / log-off / shutdown Windows ends the process when the handler returns: give the graceful
            // stop the few seconds Windows allows.
            if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT) ::Sleep(5000);
            return TRUE;
        default:
            return FALSE;
    }
}
#else
std::string read_password(std::string_view prompt) {
    say(prompt);
    termios old{};
    const bool tty = ::tcgetattr(STDIN_FILENO, &old) == 0;
    if (tty) {
        termios quiet = old;
        quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
    }
    std::string line;
    std::getline(std::cin, line);
    if (tty) {
        ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
        say("\n");
    }
    return line;
}
#endif

int create_admin(app::Config config, const app::Paths& paths, std::string_view email) {
    std::string password;
    if (const char* env = std::getenv("ASTRALA_ADMIN_PASSWORD"); env != nullptr && *env != '\0') password = env;
    else password = read_password("Password for the new administrator: ");
    app::ServerArgs args;
    args.take_lock = false;
    args.host = config.server.host;
    args.port = config.server.port;
    const auto features = server::linked_features();
    auto application = app::Application::create(std::move(config), paths, args, features);
    if (!application) {
        ids::secure_wipe(password);
        say(std::format("Could not create the administrator: {}\n", application.error().message));
        return 1;
    }
    auto user = (*application)->services().auth().create_admin(email, password);
    ids::secure_wipe(password);
    if (!user) {
        say(std::format("Could not create the administrator: {}\n", user.error().message));
        return 1;
    }
    (void)app::selfcheck::harden_data_dir(paths.data);
    say(std::format("Administrator ready: {} (id {})\n", (*user)["email"].str(), (*user)["id"].is_string() ? (*user)["id"].str() : (*user)["id"].dump()));
    return 0;
}

bool is_loopback_name(std::string_view h) { return h == "127.0.0.1" || h == "localhost" || h == "::1"; }

}   // namespace

int main(int argc, char** argv) {
    astrala::app::install_crash_reporter();   // names the feature whose hook crashes the process
    if (auto code = astrala::proc::run_builtin_mode(argc, argv)) return *code;
    using namespace astrala;
    const Cli cli = parse_cli(std::span<char*>(argv, static_cast<std::size_t>(argc)));
    if (cli.help) {
        say(kUsage);
        say(std::format("\n{}: {}. Web UI and OpenAI-compatible server for local models.\n", app::kAppName,
                        text::to_lower_ascii(app::kTagline)));
        return 0;
    }
    if (cli.version) {
        say(std::format("{} {}\n", app::kAppName, app::kVersion));
        return 0;
    }
#if ASTRALA_WINDOWS
    if (cli.agents_lan) (void)::_putenv_s("ASTRALA_AGENTS_LAN", cli.agents_lan->c_str());
#else
    if (cli.agents_lan) ::setenv("ASTRALA_AGENTS_LAN", cli.agents_lan->c_str(), 1);
#endif

    auto root = app::find_root(cli.root.value_or(""));
    if (!root) {
        std::fprintf(stderr, "  %s\n", root.error().message.c_str());
        return 2;
    }
    const app::Paths paths = app::resolve_paths(*root);
    auto loaded = app::load_config(cli.config.value_or(""), *root);
    if (!loaded) {
        std::fprintf(stderr, "  config: %s\n", loaded.error().message.c_str());
        return 2;
    }
    app::Config config = std::move(*loaded);

    if (cli.routes) {
        app::ServerArgs args;
        args.in_memory = true;
        args.host = "127.0.0.1";
        auto application = app::Application::create(std::move(config), paths, args, server::linked_features());
        if (!application) {
            std::fprintf(stderr, "  %s\n", application.error().message.c_str());
            return 1;
        }
        say(python_json_dumps((*application)->route_table(), PythonDumpOptions{.indent = 1}) + "\n");
        const auto& report = (*application)->feature_report();
        for (const auto& [name, err] : report.errors) std::fprintf(stderr, "  feature %s: %s\n", name.c_str(), err.c_str());
        return 0;
    }
    if (cli.create_admin) return create_admin(std::move(config), paths, *cli.create_admin);

    app::ServerArgs args;
    args.host = cli.host.value_or(config.server.host);
    args.host_given = cli.host.has_value();
    args.port = cli.port.value_or(0) != 0 ? *cli.port : config.server.port;
    args.token = cli.token;
    args.no_load = cli.no_load;
    args.model = cli.model.value_or("");
    for (const auto& w : config.warnings) say(std::format("  config: {}\n", w));
    {
        // uvicorn.run(log_level="info" if server mode else "warning", log_config=JSON formatter when log_format=json),
        // every line redacted (base log always redacts).
        log::Options lo = log::options();
        lo.min_level = config.is_server() ? log::Level::info : log::Level::warning;
        lo.format = config.server.log_format == "json" ? log::Format::json : log::Format::text;
        log::configure(lo);
    }

    const bool tls = !config.server.tls_cert.empty() && !config.server.tls_key.empty();
    const std::string scheme = tls ? "https" : "http";
    const bool exposed = !is_loopback_name(args.host);
    if (config.is_server()) {
        args.token.reset();
        args.no_load = true;
    } else if (exposed && !args.token) {
        args.token = ids::token_urlsafe(18);
    }
    if (args.port < 0 || args.port > 65535) {
        std::fprintf(stderr, "  Port %d is out of range.\n", args.port);
        return 2;
    }
#if !ASTRALA_HAVE_TLS
    if (tls) {
        say("\n  Refusing to start: Built-in TLS is not available in this build; put a TLS-terminating proxy in front and "
            "list it in server.trusted_proxies (or build with the astrala_tls library).\n\n");
        return 2;
    }
#endif
    // The listener needs a numeric address (no name lookups): "localhost" is the IPv4 loopback, as uvicorn binds it.
    std::string bind_host = args.host == "localhost" ? std::string("127.0.0.1") : args.host;
    if (bind_host.empty()) bind_host = "0.0.0.0";

#if ASTRALA_WINDOWS
    g_stop_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_stop_event == nullptr || ::SetConsoleCtrlHandler(on_console_ctrl, TRUE) == 0) {
        say("\n  Refusing to start: the console stop handler could not be installed.\n\n");
        return 1;
    }
#else
    // Signals are handled by sigwait on this thread; every thread started from here on inherits the blocked mask.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    ::signal(SIGPIPE, SIG_IGN);
#endif

    app::ServerArgs effective = args;
    effective.host = bind_host;
    auto created = app::Application::create(config, paths, effective, server::linked_features());
    if (!created) {
        say(std::format("\n  Refusing to start: {}\n\n", created.error().message));
        return created.error().code == "busy" ? 2 : 1;
    }
    std::unique_ptr<app::Application> application = std::move(*created);
    app::Services& svc = application->services();

    if (config.is_server()) {
        say(std::format("\n  {} {}  ·  server mode  ·  {}://{}:{}{}\n", app::kAppName, app::kVersion, scheme, args.host, args.port,
                        config.server.public_url.empty() ? std::string() : std::format("  (public: {})", config.server.public_url)));
        if (!svc.auth().owner_claimed() && config.auth.admin_emails.empty())
            say("  No administrator yet. Create one:  astrala-server --config <file> --create-admin you@example.com\n");
        if (exposed && !tls && config.server.trusted_proxies.empty())
            say("  WARNING: listening on the network without TLS. Set server.tls_cert/tls_key, or put a TLS-terminating\n"
                "  reverse proxy in front and list it in server.trusted_proxies.\n");
    } else {
        const std::string suffix = args.token ? std::format("/?token={}", *args.token) : std::string("/");
        say(std::format("\n  {} {}  ·  {}\n  Local:   {}://127.0.0.1:{}{}\n", app::kAppName, app::kVersion,
                        text::to_lower_ascii(app::kTagline), scheme, args.port, suffix));
        if (exposed) {
            if (auto ip = lan_ip()) say(std::format("  Network: {}://{}:{}{}\n", scheme, *ip, args.port, suffix));
            say("  Anyone with this link can run tools on this Mac. Keep the token private.\n"
                "  For accounts, roles and HTTPS use server mode: see docs/DEPLOYMENT.md.\n");
        }
        say(std::format("  API:     {}://127.0.0.1:{}/v1/chat/completions\n\n", scheme, args.port));
    }
    (void)app::selfcheck::harden_data_dir(paths.data);
    const auto checks = app::selfcheck::run(config, args.host, args.token ? std::optional<std::string_view>(*args.token) : std::nullopt,
                                            &svc.db(), paths.data);
    for (const auto& c : checks) {
        const auto& level = c["level"].str();
        if (level == "critical" || level == "warning") {
            std::string line = std::format("  security {}: {}. {} {}", level, c["title"].str(), c["detail"].str(), c["fix"].str());
            while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
            say(line + "\n");
        }
    }
    if (const auto refused = app::selfcheck::fatal(config, checks); !refused.empty()) {
        std::vector<std::string> titles;
        for (const auto& c : refused) titles.push_back(c["title"].str());
        say("\n  Refusing to start: " + text::join(titles, "; ") + ".\n\n");
        return 2;
    }

#if ASTRALA_HAVE_TLS
    server::TlsListeners tls_listeners;
#endif
    if (tls) {
#if ASTRALA_HAVE_TLS
        std::string why;
        if (!tls::available(&why)) {
            say(std::format("\n  Refusing to start: built-in TLS is not available on this system ({}).\n\n", why));
            return 2;
        }
        auto identity = tls::Identity::from_files(config.server.tls_cert, config.server.tls_key);
        if (!identity) {
            say(std::format("\n  TLS certificate or key could not be loaded: {}\n\n", identity.error().message));
            return 1;
        }
        // Item 35: the TLS listener and the redirect port, each declared to the guarded clients' registry.
        auto started = server::start_tls_listeners(*application, config, bind_host, args.host, static_cast<std::uint16_t>(args.port),
                                                   std::move(*identity), [](const std::string& line) { say(line); });
        if (!started) {
            if (started.error().code == "listen")
                say(std::format("\n  Could not listen on {}:{}: {}\n\n", args.host, args.port, started.error().message));
            else
                say(std::format("\n  Refusing to start: {}\n\n", started.error().message));
            return 1;
        }
        tls_listeners = std::move(*started);
#endif
    } else if (auto st = application->listen(); !st) {
        say(std::format("\n  Could not listen on {}:{}: {}\n\n", args.host, args.port, st.error().message));
        return 1;
    }

    // engines.request_restart: graceful stop, then exec of the same binary with the same arguments (same pid, so the
    // Mac app's parent watch and a supervisor keep their handle; Python's _reexec). The stop starts 0.5 s later so
    // the HTTP reply of POST /api/engines/restart is sent first.
#if ASTRALA_WINDOWS
    // engines.request_restart needs exec() (the same process image and pid, so the parent watch and a supervisor
    // keep their handle). Windows has no exec: the request is refused with an explanation instead of half-working.
    svc.set_restart_handler([]() -> Status {
        return fail("unavailable", "Restarting the server in place is not available on Windows. Stop Astrala and start it again.");
    });
    std::optional<proc::ParentWatch> parent;
    if (auto pid = proc::parent_pid_from_env()) {
        parent.emplace(*pid, [] { request_stop(); });
    }
    application->startup();

    (void)::WaitForSingleObject(g_stop_event, INFINITE);
#else
    static std::atomic<bool> restart_requested{false};
    svc.set_restart_handler([]() -> Status {
        if (restart_requested.exchange(true)) return {};
        std::jthread([] {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            ::kill(::getpid(), SIGTERM);   // the sigwait below runs the normal graceful stop
        }).detach();
        return {};
    });
    std::optional<proc::ParentWatch> parent;
    if (auto pid = proc::parent_pid_from_env()) {
        parent.emplace(*pid, [] { ::kill(::getpid(), SIGTERM); });
    }
    application->startup();

    int sig = 0;
    sigwait(&signals, &sig);
    // A second signal while stopping exits at once (uvicorn: "forcing exit").
    std::jthread force([signals]() mutable {
        int again = 0;
        sigwait(&signals, &again);
        std::_Exit(130);
    });
    force.detach();
#endif
    parent.reset();
#if ASTRALA_HAVE_TLS
    tls_listeners.stop();
#endif
    application->shutdown();
    application.reset();   // releases the data-folder lock and every socket before the exec
#if !ASTRALA_WINDOWS
    if (restart_requested.load()) {
        std::fflush(stdout);
        std::fflush(stderr);
        auto exe = proc::current_executable();
        if (exe) {
            // Nothing of this process may leak into the new one (listeners are already closed; this is a backstop).
            for (int fd = 3, top = ::getdtablesize(); fd < top; ++fd) (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
            pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
            ::execv(exe->c_str(), argv);
        }
        say("  Could not restart: start Astrala again by hand.\n");
        return 1;
    }
#endif
    return 0;
}
