// Test support for the command-line programs (NP-06): scratch folders, a raw HTTP(S) fake server whose replies the
// test writes byte by byte (hostile servers), a C++ fake Ollama (tests/fake_openai_server.py "ollama" kind, the parts
// the agent loop uses), the real astrala-server on scratch data, child-process runs of the two programs, and
// in-process runs with captured output.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/clitools/common.hpp"
#include "astrala/proc/process.hpp"

namespace tt {

// Permission bits of a test file: std::filesystem::permissions on POSIX; on Windows the DACL astrala::fs writes for the
// same bits (std::filesystem only toggles the read-only attribute there).
void set_test_mode(const std::filesystem::path& p, std::filesystem::perms perms);

using namespace std::chrono_literals;
using astrala::Json;

// Ports of this package: 19750-19799 (127.0.0.1 only).
inline constexpr std::uint16_t kServerPort = 19750;        // the real server (local mode)
inline constexpr std::uint16_t kOllamaPort = 19751;        // the fake Ollama
inline constexpr std::uint16_t kServerModePort = 19752;    // the real server (server mode)
inline constexpr std::uint16_t kHostilePort = 19760;       // hostile plain servers 19760..19769
inline constexpr std::uint16_t kOtherHostPort = 19770;     // "another host" for redirects; 19771..19773 more fakes
inline constexpr std::uint16_t kTlsPort = 19775;           // TLS fakes 19775..19779
inline constexpr std::uint16_t kDeadPort = 19799;          // nothing listens here

// <scratch root>/<name>, emptied first.
std::filesystem::path scratch(std::string_view name);
std::string read_file(const std::filesystem::path& p);
void write_file(const std::filesystem::path& p, std::string_view text);

struct RawRequest {
    std::string method, target, path;
    std::vector<std::pair<std::string, std::string>> headers;   // names lower case
    std::string body;
    [[nodiscard]] std::string header(std::string_view name) const;
};

class RawConn {
public:
    RawConn() = default;
    RawConn(const RawConn&) = delete;
    RawConn& operator=(const RawConn&) = delete;
    virtual ~RawConn() = default;
    virtual bool write(std::string_view bytes) = 0;      // false once the client is gone
    [[nodiscard]] virtual bool stopping() const = 0;     // the server is stopping: end long replies
    // Sleeps up to d, returns false when the server is stopping.
    bool pause(std::chrono::milliseconds d) const;
};

using RawHandler = std::function<void(const RawRequest&, RawConn&)>;

// One fake HTTP server on 127.0.0.1:port: reads one request per connection, calls the handler (which writes the
// whole reply, status line included), closes. TLS (astrala_tls) when cert/key PEM files are given.
class RawServer {
public:
    RawServer(std::uint16_t port, RawHandler handler, std::filesystem::path cert = {}, std::filesystem::path key = {});
    RawServer(const RawServer&) = delete;
    RawServer& operator=(const RawServer&) = delete;
    ~RawServer();
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::vector<RawRequest> requests() const;
    void stop();

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
    bool ok_ = false;
};

// HTTP reply helpers for handlers.
std::string reply(int status, std::string_view body, std::string_view content_type = "application/json",
                  std::string_view extra_headers = "");
std::string chunk(std::string_view data);   // one chunked-encoding chunk ("" = the last chunk)

// The fake Ollama: /api/version, /api/tags, /api/ps, /api/show, /api/chat (NDJSON, a tool call when tools are
// offered and the last message is the user's, "Hello from <model> on ollama." otherwise), /v1/models.
class FakeOllama {
public:
    explicit FakeOllama(std::uint16_t port = kOllamaPort);
    [[nodiscard]] bool ok() const noexcept { return server_.ok(); }
    std::atomic<int> token_delay_ms{10};   // fake_openai_server.DELAY["token"]

private:
    void handle(const RawRequest& r, RawConn& c);
    RawServer server_;
};

// Result of a program run.
struct Ran {
    int code = -1;
    std::string out, err;
};

using EnvList = std::vector<std::pair<std::string, std::string>>;

// Runs an executable to its end (stdin from a file holding `in`; empty = an empty stdin, not a terminal).
Ran run_program(const std::string& exe, const std::vector<std::string>& args, const EnvList& env, std::string_view in = {},
                std::chrono::milliseconds timeout = 90s);

// The CLI's environment as the Python test builds it (no ASTRALA_*): PATH, HOME, plus `extra`.
EnvList cli_env(const std::filesystem::path& home, const EnvList& extra = {});

// Runs astrala::clitools::cli::run in process with stdin from `in` and stdout/stderr captured.
Ran run_cli_inprocess(const std::vector<std::string>& args, const astrala::clitools::Env& env, std::string_view in = {},
                      const astrala::clitools::Seams& seams = {});
// Same for the bridge.
Ran run_bridge_inprocess(const std::vector<std::string>& args, const astrala::clitools::Env& env, std::string_view in,
                         const astrala::clitools::Seams& seams = {});

// A plain request to 127.0.0.1:port (local_owner client, no redirects). nullopt = transport failure.
struct Got {
    int status = 0;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    [[nodiscard]] Json json() const;
};
std::optional<Got> http(std::uint16_t port, std::string_view method, std::string_view path, std::string_view body = {},
                        const EnvList& headers = {});

// The real astrala-server on a scratch data folder (config.json with llama_app_imported, the fake Ollama as the
// default provider, HF_HOME, HOME and TMPDIR in scratch). Stopped (SIGTERM, then kill) by the destructor.
class ServerProc {
public:
    struct Options {
        std::uint16_t port = kServerPort;
        std::string name = "local";
        bool server_mode = false;
        std::string admin_password;   // server mode: --create-admin admin@example.com first
    };
    explicit ServerProc(Options o);
    ~ServerProc();
    ServerProc(const ServerProc&) = delete;
    ServerProc& operator=(const ServerProc&) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::string base() const;
    [[nodiscard]] std::uint16_t port() const noexcept { return o_.port; }
    [[nodiscard]] std::filesystem::path data() const { return data_; }
    [[nodiscard]] std::string log() const;

private:
    Options o_;
    std::filesystem::path root_, data_;
    std::optional<astrala::proc::Process> proc_;
    bool ok_ = false;
};

// A signed-in browser-like session on a server-mode server (cookies + CSRF header).
class Session {
public:
    Session(std::uint16_t port, std::string email, std::string password);
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    std::optional<Got> r(std::string_view method, std::string_view path, const Json& body = Json());

private:
    std::uint16_t port_;
    std::string cookie_, csrf_;
    bool ok_ = false;
};

// Paths and binaries from the build.
std::string cli_bin();
std::string bridge_bin();
std::string server_bin();   // empty when the server is not in this configure
std::filesystem::path scratch_root();

// A throwaway CA and a leaf for `dns_name`, made with /usr/bin/openssl in dir: ca.pem, leaf.pem, leaf.key.
bool make_certs(const std::filesystem::path& dir, std::string_view dns_name);

// A test seam for loopback TLS tests: every connection goes to 127.0.0.1:port, `ca` is trusted in addition.
astrala::clitools::Seams tls_seams(std::uint16_t port, const std::filesystem::path& ca);

}   // namespace tt
