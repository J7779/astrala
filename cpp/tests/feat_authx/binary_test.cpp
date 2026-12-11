// Through the real astrala-server binary (ports 18560-18569, scratch data folders): the OIDC state cookie is cleared
// after a successful, a failed and a replayed callback; the Orrery 2 upgrade runs before the database opens, and a
// failing upgrade stops the server with a clear message and leaves the folder untouched.
#if ASTRALA_WINDOWS
#include <optional>
#include "astrala/proc/process.hpp"
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <chrono>
#include <filesystem>
#include <format>
#include <thread>

#include "astrala/base/fs.hpp"
#include "harness.hpp"
#include "test.hpp"

#ifdef ASTRALA_AX_SERVER_BIN

using namespace axtest;
using astrala::Json;
namespace stdfs = std::filesystem;

namespace {

std::string slurp(const std::string& path) { return astrala::fs::read_file(path, 1 << 24).value_or("<missing>"); }

void put(const std::string& path, std::string_view text) {
    std::error_code ec;
    stdfs::create_directories(stdfs::path(path).parent_path(), ec);
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
}

// One astrala-server process on a scratch folder.
#if ASTRALA_WINDOWS
// Windows: the same process through proc (CreateProcessW in a job object), its output to server.log.
class Bin {
public:
    Bin(std::string folder, std::uint16_t port, std::string toml_extra = {}) : folder_(std::move(folder)), port_(port) {
        put(folder_ + "/astrala.toml",
            std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n{}", port_, toml_extra));
    }
    ~Bin() { stop(); }
    Bin(const Bin&) = delete;
    Bin& operator=(const Bin&) = delete;

    bool start(std::chrono::seconds wait = std::chrono::seconds(40)) {
        astrala::proc::SpawnOptions o;
        const std::string bin = ASTRALA_AX_SERVER_BIN;
        o.argv = {bin, "--no-load", "--port", std::to_string(port_), "--config", folder_ + "/astrala.toml"};
        o.out = astrala::proc::Stdio::file(folder_ + "/server.log");
        o.err = astrala::proc::Stdio::to_stdout();
        o.env = astrala::proc::Environment::from_parent({"SystemRoot", "SystemDrive", "windir", "TEMP", "TMP"});
        o.env.set("ASTRALA_DATA", folder_ + "/data")
            .set("ASTRALA_MODELS", folder_ + "/models")
            .set("USERPROFILE", folder_ + "/home")
            .set("HOME", folder_ + "/home")
            .set("ASTRALA_ROOT", std::string(ASTRALA_AX_ROOT))
            .set("ASTRALA_TEST_OIDC_SECRET", std::string(kClientSecret));
        auto p = astrala::proc::Process::spawn(o);
        if (!p) return false;
        proc_.emplace(std::move(*p));
        const auto until = std::chrono::steady_clock::now() + wait;
        while (std::chrono::steady_clock::now() < until) {
            if (auto st = proc_->try_wait()) {
                exit_ = st->exited ? st->code : -1;
                proc_.reset();
                return false;
            }
            if (astrala::testing::http_request(port_, "GET", "/healthz").status == 200) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        return false;
    }
    void stop() {
        if (!proc_) return;
        (void)proc_->stop(std::chrono::milliseconds(10000));
        proc_.reset();
    }
    [[nodiscard]] int exit_code() const noexcept { return exit_; }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] std::string log() const { return slurp(folder_ + "/server.log"); }

private:
    std::string folder_;
    std::uint16_t port_;
    std::optional<astrala::proc::Process> proc_;
    int exit_ = -1000;
};
#else
class Bin {
public:
    Bin(std::string folder, std::uint16_t port, std::string toml_extra = {}) : folder_(std::move(folder)), port_(port) {
        put(folder_ + "/astrala.toml",
            std::format("mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\nport = {}\n{}", port_, toml_extra));
    }
    ~Bin() { stop(); }
    Bin(const Bin&) = delete;
    Bin& operator=(const Bin&) = delete;

    // true once /healthz answers 200; false when the process exits first (exit_code() then holds its status).
    bool start(std::chrono::seconds wait = std::chrono::seconds(40)) {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
        const std::string log = folder_ + "/server.log";
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        const std::string bin = ASTRALA_AX_SERVER_BIN;
        std::vector<std::string> args{bin, "--no-load", "--port", std::to_string(port_), "--config", folder_ + "/astrala.toml"};
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        std::vector<std::string> env{"ASTRALA_DATA=" + folder_ + "/data", "ASTRALA_MODELS=" + folder_ + "/models",
                                     "HOME=" + folder_ + "/home", "PATH=/usr/bin:/bin",
                                     // The program files (static/): the build folder need not be inside the repository
                                     // (the Linux Docker build keeps it in a volume).
                                     "ASTRALA_ROOT=" + std::string(ASTRALA_AX_ROOT),
                                     "ASTRALA_TEST_OIDC_SECRET=" + std::string(kClientSecret)};
        std::vector<char*> envp;
        for (auto& e : env) envp.push_back(e.data());
        envp.push_back(nullptr);
        const int rc = posix_spawn(&pid_, bin.c_str(), &fa, nullptr, argv.data(), envp.data());
        posix_spawn_file_actions_destroy(&fa);
        if (rc != 0) {
            pid_ = -1;
            return false;
        }
        const auto until = std::chrono::steady_clock::now() + wait;
        while (std::chrono::steady_clock::now() < until) {
            int status = 0;
            if (::waitpid(pid_, &status, WNOHANG) == pid_) {
                exit_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
                pid_ = -1;
                return false;
            }
            if (astrala::testing::http_request(port_, "GET", "/healthz").status == 200) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        return false;
    }
    void stop() {
        if (pid_ <= 0) return;
        ::kill(pid_, SIGTERM);
        for (int i = 0; i < 100; ++i) {
            int status = 0;
            if (::waitpid(pid_, &status, WNOHANG) == pid_) {
                pid_ = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        ::kill(pid_, SIGKILL);
        ::waitpid(pid_, nullptr, 0);
        pid_ = -1;
    }
    [[nodiscard]] int exit_code() const noexcept { return exit_; }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] std::string log() const { return slurp(folder_ + "/server.log"); }

private:
    std::string folder_;
    std::uint16_t port_;
    pid_t pid_ = -1;
    int exit_ = -1000;
};
#endif

// The Set-Cookie line for `name` in a reply ("" if none).
std::string set_cookie_of(const HttpReply& r, std::string_view name) {
    for (const auto& [k, v] : r.headers) {
        if (k == "set-cookie" && v.starts_with(std::string(name) + "=")) return v;
    }
    return {};
}

bool clears(const HttpReply& r, std::string_view name) {
    const std::string c = set_cookie_of(r, name);
    return !c.empty() && c.find("Max-Age=0") != std::string::npos;
}

std::string cookie_value(const std::string& set_cookie) {
    const auto eq = set_cookie.find('=');
    const auto semi = set_cookie.find(';');
    return eq == std::string::npos ? std::string() : set_cookie.substr(eq + 1, semi == std::string::npos ? std::string::npos : semi - eq - 1);
}

constexpr std::string_view kOidcToml =
    "[[auth.oidc]]\nid = \"mock\"\npreset = \"generic\"\nname = \"Mock IdP\"\nissuer = \"http://127.0.0.1:18550\"\n"
    "client_id = \"astrala-test-client\"\nclient_secret_env = \"ASTRALA_TEST_OIDC_SECRET\"\n";

}   // namespace

TEST(binary_oidc_state_cookie_is_cleared_after_every_callback) {
    REQUIRE(Idp::get().ok());
    Idp::get().knobs(Json::object());
    // public_url is required with a provider (config.py); here it is the server's own plain-http loopback address.
    Bin server(scratch("bin-oidc"), 18560, "public_url = \"http://127.0.0.1:18560\"\n" + std::string(kOidcToml));
    REQUIRE(server.start());
    const auto port = server.port();
    // One flow up to the callback: (callback path, state cookie value).
    auto begin = [&]() -> std::pair<std::string, std::string> {
        auto start = astrala::testing::http_request(port, "GET", "/auth/oidc/mock/start");
        if (start.status != 302) std::fputs(std::format("  start: {} {}\n", start.status, start.body.substr(0, 200)).c_str(), stderr);
        const std::string state = cookie_value(set_cookie_of(start, "astrala_oidc"));
        auto at_idp = idp_get(path_of(start.header("location")));
        return {path_of(at_idp.header("location")), state};
    };
    // success
    auto [cb, state] = begin();
    REQUIRE(!state.empty());
    auto ok = astrala::testing::http_request(port, "GET", cb, {}, "Cookie: astrala_oidc=" + state + "\r\n");
    CHECK_EQ(ok.status, 303);
    CHECK_EQ(ok.header("location"), std::string("/"));
    CHECK(clears(ok, "astrala_oidc"));
    const std::string session = set_cookie_of(ok, "astrala_session");
    CHECK(!session.empty() && session.find("Max-Age=0") == std::string::npos);
    auto me = astrala::testing::http_request(port, "GET", "/api/me", {}, "Cookie: astrala_session=" + cookie_value(session) + "\r\n");
    CHECK_EQ(me.jstr("email"), std::string("alice@example.com"));
    // replay of the same callback with the same cookie
    auto replay = astrala::testing::http_request(port, "GET", cb, {}, "Cookie: astrala_oidc=" + state + "\r\n");
    CHECK_EQ(replay.status, 303);
    CHECK_EQ(replay.header("location"), std::string("/login?error=failed"));
    CHECK(clears(replay, "astrala_oidc"));
    CHECK(set_cookie_of(replay, "astrala_session").empty());
    // failure: a tampered state
    auto [cb2, state2] = begin();
    std::string bad = cb2;
    bad.replace(bad.find("state="), 6, "state=x");
    auto failed = astrala::testing::http_request(port, "GET", bad, {}, "Cookie: astrala_oidc=" + state2 + "\r\n");
    CHECK_EQ(failed.status, 303);
    CHECK(failed.header("location").starts_with("/login?error="));
    CHECK(clears(failed, "astrala_oidc"));
    // failure at the provider (an error answer) also clears it
    Idp::get().knobs(Json::object({{"authorize_error", Json("access_denied")}}));
    auto [cb3, state3] = begin();
    auto denied = astrala::testing::http_request(port, "GET", cb3, {}, "Cookie: astrala_oidc=" + state3 + "\r\n");
    CHECK_EQ(denied.header("location"), std::string("/login?error=provider_error"));
    CHECK(clears(denied, "astrala_oidc"));
    Idp::get().knobs(Json::object());
    server.stop();
}

TEST(binary_upgrades_an_orrery_folder_before_the_database_opens) {
    const std::string folder = scratch("bin-orrery");
    const std::string data = folder + "/data";
    install_fixture("orrery_legacy", data);   // the Orrery 2.x folder Python wrote (tests/unit/test_migration.py)
    {
        Bin server(folder, 18561);
        const bool up = server.start();
        if (!up) std::fputs(server.log().substr(0, 3000).c_str(), stderr);
        REQUIRE(up);
        server.stop();
    }
    CHECK(!stdfs::exists(data + "/orrery.db"));
    CHECK(stdfs::exists(data + "/astrala.db"));
    CHECK(slurp(data + "/models.ini").find("astrala-system-prompt = Be brief.") != std::string::npos);
    std::size_t backups = 0;
    for ([[maybe_unused]] const auto& e : stdfs::directory_iterator(data + "/backups")) ++backups;
    CHECK_EQ(backups, std::size_t{1});
    // the server's database is the upgraded one: the 2.x chat is in it, owned by the owner (the checks Python's 3.0
    // code made, see harness.hpp)
    auto checks = upgraded_folder_checks(data);
    for (const char* k : {"chat_ok", "replies_ok", "kb_ok", "backup_names_ok"}) {
        if (!checks[k].bool_or(false)) std::fputs(std::format("  {} failed: {}\n", k, checks.dump()).c_str(), stderr);
        CHECK(checks[k].bool_or(false));
    }
}

TEST(binary_failed_upgrade_stops_the_server_and_changes_nothing) {
    const std::string folder = scratch("bin-orrery-bad");
    const std::string data = folder + "/data";
    install_fixture("orrery_legacy", data);
    put(data + "/models.ini", "[x]\norrery-context = 1\nname = caf\xe9\n");   // Latin-1, not UTF-8
    const std::string ini0 = slurp(data + "/models.ini"), cfg0 = slurp(data + "/config.json"), db0 = slurp(data + "/orrery.db");
    Bin server(folder, 18562);
    CHECK(!server.start(std::chrono::seconds(20)));
    CHECK_EQ(server.exit_code(), 1);
    const std::string log = server.log();
    if (log.find("authx: could not upgrade the Orrery 2 data folder") == std::string::npos) std::fputs(log.substr(0, 2000).c_str(), stderr);
    CHECK(log.find("authx: could not upgrade the Orrery 2 data folder") != std::string::npos);
    CHECK(log.find("models.ini is not valid UTF-8.") != std::string::npos);
    CHECK_EQ(slurp(data + "/models.ini"), ini0);
    CHECK_EQ(slurp(data + "/config.json"), cfg0);
    CHECK(slurp(data + "/orrery.db") == db0);
    CHECK(!stdfs::exists(data + "/astrala.db"));
    CHECK(!stdfs::exists(data + "/backups"));
    CHECK(astrala::testing::http_request(18562, "GET", "/healthz").status == 0);   // nothing listening
}

#endif   // ASTRALA_AX_SERVER_BIN
