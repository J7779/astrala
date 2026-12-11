// MCP transports and the client session. Python reference: astrala/mcp_manager.py (_open: streamable HTTP first,
// then legacy SSE; _result_text; _describe), astrala/mcpx.py (StdioManager._run through mcp.client.stdio with the
// SDK's default environment HOME LOGNAME PATH SHELL TERM USER, errlog to the server's log file; _tools[:500]).
#if ASTRALA_WINDOWS
#include <process.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <array>
#include <atomic>
#include <format>
#include <system_error>
#include <thread>

#include "astrala/base/fs.hpp"
#include "astrala/feat_mcp/client.hpp"
#include "astrala/feat_mcp/jsonrpc.hpp"
#include "astrala/feat_mcp/sanitize.hpp"
#include "astrala/netclient/sse.hpp"
#include "astrala/netclient/url.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::feat_mcp {
namespace stdfs = std::filesystem;
using netclient::Header;

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool visible_ascii(std::string_view s) noexcept {
    for (char c : s)
        if (c < 0x21 || c > 0x7E) return false;
    return true;
}

// Shared by the transports that receive messages asynchronously (legacy SSE, stdio).
class AsyncBase : public Connection {
public:
    [[nodiscard]] bool alive() const noexcept override { return alive_.load(); }
    [[nodiscard]] std::string closed_reason() const override {
        std::lock_guard lock(reason_mu_);
        return reason_;
    }
    void set_protocol_version(std::string) override {}

protected:
    // A message read from the server; `answer` sends text back (for server-initiated requests).
    void on_message(std::string_view text, const std::function<void(std::string)>& answer) {
        auto m = parse_message(text);
        if (!m) {
            invalid_.fetch_add(1);
            return;
        }
        switch (m->kind) {
            case MessageKind::response:
            case MessageKind::error_response: (void)pending_.deliver(*m); break;
            case MessageKind::request: answer(answer_server_request(*m)); break;
            case MessageKind::notification: break;
        }
    }
    void mark_closed(std::string why) {
        {
            std::lock_guard lock(reason_mu_);
            if (reason_.empty()) reason_ = std::move(why);
        }
        alive_.store(false);
        pending_.fail_all(Error{"closed", closed_reason(), 502});
    }
    Result<Json> send_and_wait(std::int64_t id, const std::function<Status()>& send, std::chrono::milliseconds timeout,
                               std::stop_token stop) {
        if (auto st = pending_.expect(id); !st) return std::unexpected(st.error());
        if (auto st = send(); !st) {
            pending_.forget(id);
            return std::unexpected(st.error());
        }
        return pending_.wait(id, timeout, stop);
    }
    PendingCalls pending_;
    std::atomic<bool> alive_{true};
    std::atomic<std::size_t> invalid_{0};
    mutable std::mutex reason_mu_;   // guards reason_
    std::string reason_;
};

// ------------------------------------------------------------------------------------------------ streamable HTTP

class HttpConnection final : public Connection {
public:
    HttpConnection(std::string url, std::vector<Header> headers, NetOptions net)
        : url_(std::move(url)), headers_(std::move(headers)), client_(net.policy, net.client),
          connect_timeout_(net.connect_timeout) {}

    Result<Json> request(std::string_view method, const Json& params, std::chrono::milliseconds timeout,
                         std::stop_token stop) override {
        const std::int64_t id = next_.fetch_add(1) + 1;
        return post(request_text(id, method, params), id, timeout, stop);
    }
    Status notify(std::string_view method, const Json& params) override {
        auto r = post(notification_text(method, params), std::nullopt, std::chrono::milliseconds(30'000), {});
        if (!r) return std::unexpected(r.error());
        return {};
    }
    void set_protocol_version(std::string version) override {
        std::lock_guard lock(mu_);
        version_ = std::move(version);
    }
    [[nodiscard]] bool alive() const noexcept override { return alive_.load(); }
    [[nodiscard]] std::string closed_reason() const override {
        std::lock_guard lock(mu_);
        return reason_;
    }
    void close() noexcept override { alive_.store(false); }
    [[nodiscard]] std::string_view transport() const noexcept override { return "http"; }

private:
    Result<Json> post(std::string body, std::optional<std::int64_t> id, std::chrono::milliseconds timeout,
                      std::stop_token stop) {
        if (!alive_.load()) return fail("closed", "The MCP session is closed.", 502);
        netclient::Request req;
        req.method = "POST";
        req.url = url_;
        req.headers = headers_;
        req.headers.push_back({"Accept", "application/json, text/event-stream"});
        req.headers.push_back({"Content-Type", "application/json"});
        {
            std::lock_guard lock(mu_);
            if (!session_.empty()) req.headers.push_back({"Mcp-Session-Id", session_});
            if (!version_.empty()) req.headers.push_back({"MCP-Protocol-Version", version_});
        }
        req.body = std::move(body);
        netclient::Limits limits;
        limits.total_timeout = timeout;
        limits.connect_timeout = connect_timeout_;

        int status = 0;
        bool sse = false, too_big = false;
        std::string buffer;
        netclient::SseParser parser;
        std::optional<Result<Json>> answer;
        auto handle = [&](std::string_view text) -> bool {   // false: stop reading
            auto m = parse_message(text);
            if (!m) return true;   // junk inside a stream is skipped
            if (m->kind == MessageKind::request) {
                answer_async(answer_server_request(*m));
                return true;
            }
            if (m->kind == MessageKind::notification || !id) return true;
            if (!m->id.is_int() || m->id.int_or(0) != *id) return true;   // someone else's (or a wrong) id
            if (m->kind == MessageKind::response)
                answer = m->result;
            else
                answer = fail("rpc", m->error_message.empty() ? std::string("The MCP server returned an error.")
                                                               : m->error_message.substr(0, 2000), 502);
            return false;
        };
        netclient::StreamHandlers h;
        h.on_head = [&](const netclient::ResponseHead& head) {
            status = head.status;
            if (auto sid = head.header("mcp-session-id"); sid && !sid->empty()) {
                std::lock_guard lock(mu_);
                if (session_.empty() && sid->size() <= kMaxSessionId && visible_ascii(*sid)) session_ = *sid;
            }
            sse = lower(head.header("content-type").value_or("")).starts_with("text/event-stream");
            return status >= 200 && status < 300 && status != 202;
        };
        h.on_data = [&](std::span<const char> chunk) {
            const std::string_view c(chunk.data(), chunk.size());
            if (sse) {
                auto r = parser.feed(c, [&](const netclient::SseEvent& ev) {
                    if (ev.event != "message" && !ev.event.empty()) return true;
                    return handle(ev.data);
                });
                if (!r) {
                    too_big = true;
                    return false;
                }
                return *r;
            }
            if (buffer.size() + c.size() > kMaxMessageBytes) {
                too_big = true;
                return false;
            }
            buffer.append(c);
            return true;
        };
        auto head = client_.stream(req, limits, h, stop);
        if (!head) return std::unexpected(head.error());
        if (too_big) return fail("limit", "The MCP server sent a message that is too large.", 502);
        if (status == 404 && !session_empty()) {
            mark_closed("The MCP session expired (HTTP 404).");
            return fail("closed", "The MCP session expired (HTTP 404).", 502);
        }
        if (status < 200 || status >= 300) return fail("http", std::format("The MCP server answered HTTP {}.", status), 502);
        if (!id) return Json();
        if (status == 202) return fail("invalid", "The MCP server accepted a request without answering it.", 502);
        if (sse) {
            if (answer) return std::move(*answer);
            return fail("closed", "The MCP server ended its answer without a response.", 502);
        }
        auto m = parse_message(buffer);
        if (!m) return std::unexpected(m.error());
        if (m->kind != MessageKind::response && m->kind != MessageKind::error_response)
            return fail("invalid", "The MCP server did not answer with a response.", 502);
        if (!m->id.is_int() || m->id.int_or(0) != *id) return fail("invalid", "The MCP server answered with a wrong id.", 502);
        if (m->kind == MessageKind::error_response)
            return fail("rpc", m->error_message.empty() ? std::string("The MCP server returned an error.")
                                                        : m->error_message.substr(0, 2000), 502);
        return m->result;
    }
    // Answers a server-initiated request (ping) without waiting for anything.
    void answer_async(std::string text) {
        netclient::Request req;
        req.method = "POST";
        req.url = url_;
        req.headers = headers_;
        req.headers.push_back({"Content-Type", "application/json"});
        req.headers.push_back({"Accept", "application/json, text/event-stream"});
        {
            std::lock_guard lock(mu_);
            if (!session_.empty()) req.headers.push_back({"Mcp-Session-Id", session_});
        }
        req.body = std::move(text);
        netclient::Limits limits;
        limits.max_body = kMaxPostAnswer;
        limits.total_timeout = std::chrono::milliseconds(10'000);
        (void)client_.fetch(req, limits);
    }
    bool session_empty() const {
        std::lock_guard lock(mu_);
        return session_.empty();
    }
    void mark_closed(std::string why) {
        std::lock_guard lock(mu_);
        reason_ = std::move(why);
        alive_.store(false);
    }

    std::string url_;
    std::vector<Header> headers_;
    netclient::Client client_;
    std::chrono::milliseconds connect_timeout_;
    std::atomic<std::int64_t> next_{0};
    std::atomic<bool> alive_{true};
    mutable std::mutex mu_;   // guards session_, version_, reason_
    std::string session_, version_, reason_;
};

// ------------------------------------------------------------------------------------------------ legacy SSE

class SseConnection final : public AsyncBase {
public:
    SseConnection(std::string url, std::vector<Header> headers, NetOptions net)
        : url_(std::move(url)), headers_(std::move(headers)), client_(net.policy, net.client),
          connect_timeout_(net.connect_timeout) {}
    ~SseConnection() override { close(); }

    Status start(std::stop_token stop) {
        auto origin = netclient::check_url(url_, {});
        if (!origin) return std::unexpected(origin.error());
        origin_ = *origin;
        reader_ = std::jthread([this](std::stop_token st) { read(st); });
        std::unique_lock lock(ep_mu_);
        const auto deadline = std::chrono::steady_clock::now() + kEndpointWait;
        while (endpoint_.empty() && alive_.load() && !stop.stop_requested() && std::chrono::steady_clock::now() < deadline)
            ep_cv_.wait_for(lock, std::chrono::milliseconds(50));
        if (!endpoint_.empty()) return {};
        lock.unlock();
        std::string why = closed_reason();
        if (why.empty()) why = stop.stop_requested() ? "The connection was cancelled." : "The MCP server sent no endpoint event.";
        close();
        return fail("closed", why, 502);
    }

    Result<Json> request(std::string_view method, const Json& params, std::chrono::milliseconds timeout,
                         std::stop_token stop) override {
        const std::int64_t id = pending_.next_id();
        std::string text = request_text(id, method, params);
        return send_and_wait(id, [&] { return post(text, stop); }, timeout, stop);
    }
    Status notify(std::string_view method, const Json& params) override { return post(notification_text(method, params), {}); }
    void close() noexcept override {
        reader_.request_stop();
        if (reader_.joinable() && reader_.get_id() != std::this_thread::get_id()) reader_.join();
        mark_closed("The MCP connection was closed.");
    }
    [[nodiscard]] std::string_view transport() const noexcept override { return "sse"; }

private:
    Status post(std::string_view body, std::stop_token stop) {
        if (!alive_.load()) return fail("closed", closed_reason(), 502);
        std::string ep;
        {
            std::lock_guard lock(ep_mu_);
            ep = endpoint_;
        }
        netclient::Request req;
        req.method = "POST";
        req.url = ep;
        req.headers = headers_;
        req.headers.push_back({"Content-Type", "application/json"});
        req.body = std::string(body);
        netclient::Limits limits;
        limits.max_body = kMaxPostAnswer;
        limits.total_timeout = std::chrono::milliseconds(30'000);
        limits.connect_timeout = connect_timeout_;
        auto r = client_.fetch(req, limits, stop);
        if (!r) return std::unexpected(r.error());
        if (r->status < 200 || r->status >= 300)
            return fail("http", std::format("The MCP server answered HTTP {}.", r->status), 502);
        return {};
    }
    void read(std::stop_token stop) {
        netclient::Request req;
        req.url = url_;
        req.headers = headers_;
        req.headers.push_back({"Accept", "text/event-stream"});
        netclient::Limits limits;
        limits.total_timeout = std::chrono::milliseconds(0);
        limits.connect_timeout = connect_timeout_;
        netclient::SseParser parser;
        std::string failure;
        netclient::StreamHandlers h;
        h.on_head = [&](const netclient::ResponseHead& head) {
            if (head.status != 200) {
                failure = std::format("The MCP server answered HTTP {}.", head.status);
                return false;
            }
            if (!lower(head.header("content-type").value_or("")).starts_with("text/event-stream")) {
                failure = "The MCP server did not answer with an event stream.";
                return false;
            }
            return true;
        };
        h.on_data = [&](std::span<const char> chunk) {
            auto r = parser.feed({chunk.data(), chunk.size()}, [&](const netclient::SseEvent& ev) {
                if (ev.event == "endpoint") return on_endpoint(ev.data, failure);
                if (ev.event == "message") on_message(ev.data, [this](std::string text) { (void)post(text, {}); });
                return true;
            });
            if (!r) failure = "The MCP server sent an event that is too large.";
            return r && *r;
        };
        auto r = client_.stream(req, limits, h, stop);
        if (failure.empty()) failure = r ? std::string("The MCP server closed the event stream.") : describe(r.error());
        mark_closed(failure);
        ep_cv_.notify_all();
    }
    bool on_endpoint(std::string_view data, std::string& failure) {
        std::lock_guard lock(ep_mu_);
        if (!endpoint_.empty()) return true;   // a second endpoint event is ignored
        const std::string full = netclient::url_join(url_, py_strip(data));
        auto checked = netclient::check_url(full, {});
        if (!checked || checked->scheme != origin_.scheme || checked->host != origin_.host || checked->port != origin_.port) {
            failure = "The MCP server named a message endpoint on another origin.";
            return false;
        }
        endpoint_ = full;
        ep_cv_.notify_all();
        return true;
    }

    std::string url_;
    std::vector<Header> headers_;
    netclient::Client client_;
    std::chrono::milliseconds connect_timeout_;
    netclient::CheckedUrl origin_{};
    std::mutex ep_mu_;   // guards endpoint_
    std::condition_variable ep_cv_;
    std::string endpoint_;
    std::jthread reader_;
};

// ------------------------------------------------------------------------------------------------ stdio

std::atomic<std::uint64_t> g_profile_counter{0};

class StdioConnection final : public AsyncBase {
public:
    ~StdioConnection() override { close(); }

    Status start(const StdioSpec& spec) {
        proc::SpawnOptions o;
        o.argv.push_back(spec.program.string());
        for (const auto& a : spec.args) o.argv.push_back(a);
#if ASTRALA_WINDOWS
        // The Windows counterparts of the SDK's default set (proc adds SystemRoot to every environment block).
        o.env = proc::Environment::from_parent({"APPDATA", "HOMEDRIVE", "HOMEPATH", "LOCALAPPDATA", "PATH", "PATHEXT",
                                                "PROCESSOR_ARCHITECTURE", "SYSTEMDRIVE", "SYSTEMROOT", "TEMP", "USERNAME",
                                                "USERPROFILE"});
#else
        o.env = proc::Environment::from_parent({"HOME", "LOGNAME", "PATH", "SHELL", "TERM", "USER"});
#endif
        for (const auto& [k, v] : spec.env) o.env.set(k, v);
        o.cwd = spec.cwd;
        o.in = proc::Stdio::pipe();
        o.out = proc::Stdio::pipe();
        o.err = proc::Stdio::pipe();
        o.group = proc::Group::new_session;
        o.kill_group_on_exit = true;
        if (spec.sandbox) {
            auto profile = stdio_policy(spec);
            if (!profile) return std::unexpected(profile.error());
            std::error_code ec;
            stdfs::create_directories(spec.profile_dir, ec);
#if ASTRALA_WINDOWS
            (void)astrala::fs::set_mode(spec.profile_dir, 0700);   // an explicit DACL: this user and SYSTEM
            profile_path_ = spec.profile_dir / std::format("stdio-{}-{}.sb", ::_getpid(), g_profile_counter.fetch_add(1));
#else
            ::chmod(spec.profile_dir.c_str(), 0700);
            profile_path_ = spec.profile_dir / std::format("stdio-{}-{}.sb", ::getpid(), g_profile_counter.fetch_add(1));
#endif
            auto wrapped = proc::wrap_in_sandbox(std::move(o), *profile, profile_path_);
            if (!wrapped) return std::unexpected(wrapped.error());
            o = std::move(*wrapped);
        }
        auto p = proc::Process::spawn(o);
        if (!p) {
            remove_profile();
            return std::unexpected(p.error());
        }
        proc_.emplace(std::move(*p));
        in_ = proc_->take_stdin();
        proc::UniqueFd out = proc_->take_stdout();
        proc::UniqueFd err = proc_->take_stderr();
        reader_ = std::jthread([this, fd = std::move(out)](std::stop_token st) mutable { read(std::move(fd), st); });
        err_reader_ = std::jthread([fd = std::move(err), log = spec.log_path](std::stop_token st) mutable {
            drain_stderr(std::move(fd), log, st);
        });
        return {};
    }

    Result<Json> request(std::string_view method, const Json& params, std::chrono::milliseconds timeout,
                         std::stop_token stop) override {
        const std::int64_t id = pending_.next_id();
        std::string text = request_text(id, method, params) + "\n";
        return send_and_wait(id, [&] { return write(text, stop); }, timeout, stop);
    }
    Status notify(std::string_view method, const Json& params) override {
        return write(notification_text(method, params) + "\n", {});
    }
    void close() noexcept override {
        {
            std::lock_guard lock(write_mu_);
            in_.reset();
        }
        if (proc_) (void)proc_->stop(kCloseGrace);   // SIGTERM to the group, then every descendant is killed
        reader_.request_stop();
        err_reader_.request_stop();
        if (reader_.joinable()) reader_.join();
        if (err_reader_.joinable()) err_reader_.join();
        mark_closed("The MCP server was stopped.");
        remove_profile();
    }
    [[nodiscard]] std::string_view transport() const noexcept override { return "stdio"; }

private:
    Status write(std::string_view text, std::stop_token stop) {
        std::lock_guard lock(write_mu_);
        if (!alive_.load() || !in_.valid()) return fail("closed", "The MCP server is not running.", 502);
        return proc::write_all(in_.get(), text, kWriteTimeout, stop);
    }
    void answer(std::string text) { (void)write(text + "\n", {}); }
    void read(proc::UniqueFd fd, std::stop_token stop) {
        proc::LineReader reader(std::move(fd), proc::LineLimits{.max_line = kMaxMessageBytes, .max_total = 0, .split_on_cr = false});
        std::string why;
        while (true) {
            auto line = reader.next(std::chrono::milliseconds(200), stop);
            if (!line) {
                if (line.error().code == "timeout") continue;
                why = line.error().code == "cancelled" ? "The MCP server was stopped." : "The MCP server's output failed.";
                break;
            }
            if (!*line) {
                why = "The MCP server process exited";
                break;
            }
            if ((*line)->truncated) {   // a message over the limit: the stream cannot be trusted any more
                why = "The MCP server wrote a message larger than the limit; it was stopped.";
                if (proc_) proc_->kill_tree();
                break;
            }
            if (py_strip((*line)->text).empty()) continue;
            on_message((*line)->text, [this](std::string text) { answer(std::move(text)); });
        }
        if (why == "The MCP server process exited" && proc_) {
            auto st = proc_->wait_for(std::chrono::milliseconds(500));
            why += st ? std::format(" (code {}).", st->returncode()) : std::string(".");
        }
        mark_closed(std::move(why));
    }
    static void drain_stderr(proc::UniqueFd fd, const stdfs::path& log, std::stop_token stop) {
        proc::UniqueFd out;
#if ASTRALA_WINDOWS
        if (!log.empty()) out = proc::open_append_private(log);
#else
        if (!log.empty()) out.reset(::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600));
#endif
        std::size_t written = 0;
        bool noted = false;
        std::array<char, 16 * 1024> buf{};
        while (!stop.stop_requested()) {
            auto ready = proc::wait_readable(fd.get(), std::chrono::milliseconds(200), stop);
            if (!ready) break;
            if (!*ready) continue;
#if ASTRALA_WINDOWS
            auto got = proc::read_some(fd.get(), buf);
            if (!got) break;
            if (!*got) continue;   // nothing yet
            if (**got == 0) break;
            const auto len = **got;
#else
            const ssize_t n = ::read(fd.get(), buf.data(), buf.size());
            if (n == 0) break;
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                break;
            }
            const auto len = static_cast<std::size_t>(n);
#endif
            if (!out.valid()) continue;
            if (written + len <= kLogMaxBytes) {
                (void)proc::write_all(out.get(), std::string_view(buf.data(), len), std::chrono::milliseconds(2000));
                written += len;
            } else if (!noted) {
                noted = true;
                (void)proc::write_all(out.get(), "\n[more output from this start was discarded]\n", std::chrono::milliseconds(2000));
            }
        }
    }
    void remove_profile() noexcept {
        if (profile_path_.empty()) return;
        std::error_code ec;
        stdfs::remove(profile_path_, ec);
        profile_path_.clear();
    }

    std::optional<proc::Process> proc_;
    std::mutex write_mu_;   // guards in_ and writes to it
    proc::UniqueFd in_;
    std::jthread reader_, err_reader_;
    stdfs::path profile_path_;
};

std::string sbpl_quote(const stdfs::path& p, bool& ok) {
    std::error_code ec;
    stdfs::path canon = stdfs::weakly_canonical(p, ec);
    if (ec) canon = p;
    std::string out = "\"";
    for (char c : canon.string()) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) ok = false;
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    return out + "\"";
}

}   // namespace

// ------------------------------------------------------------------------------------------------ public

Result<netclient::Policy> policy_for_url(std::string_view url, bool server_mode) {
    if (!server_mode) return netclient::Policy::local_owner();
    auto checked = netclient::check_url(url, {});
    if (!checked) return std::unexpected(checked.error());
    const std::string host = checked->host.find(':') != std::string::npos ? "[" + checked->host + "]" : checked->host;
    auto origin = netclient::parse_origin(std::format("{}://{}:{}", checked->scheme, host, checked->port));
    if (!origin) return std::unexpected(origin.error());
    netclient::Policy p = netclient::Policy::public_only();
    p.trusted_origins.push_back(*origin);
    p.allowed_ports.push_back(checked->port);
    return p;
}

Result<std::unique_ptr<Connection>> open_http(std::string url, std::vector<Header> headers, NetOptions net) {
    return std::unique_ptr<Connection>(std::make_unique<HttpConnection>(std::move(url), std::move(headers), std::move(net)));
}

Result<std::unique_ptr<Connection>> open_sse(std::string url, std::vector<Header> headers, NetOptions net,
                                             std::stop_token stop) {
    auto c = std::make_unique<SseConnection>(std::move(url), std::move(headers), std::move(net));
    if (auto st = c->start(stop); !st) return std::unexpected(st.error());
    return std::unique_ptr<Connection>(std::move(c));
}

Result<std::string> stdio_profile(const StdioSpec& spec) {
    bool ok = true;
    std::string out = "(version 1)\n(allow default)\n";
    for (const auto& d : spec.deny_paths) out += std::format("(deny file-read* file-write* (subpath {}))\n", sbpl_quote(d, ok));
    for (const auto& a : spec.allow_paths) out += std::format("(allow file-read* file-write* (subpath {}))\n", sbpl_quote(a, ok));
    if (!ok) return fail("invalid", "A folder name cannot be used in a sandbox profile.", 400);
    return out;
}

Result<proc::SandboxPolicy> stdio_policy(const StdioSpec& spec) {
    auto text = stdio_profile(spec);
    if (!text) return std::unexpected(text.error());
    // Linux (bubblewrap): what "(allow default)" with the deny / re-allow rules means: the whole file system as usual
    // (the server is the user's own tool: npx, uvx, ...), Astrala's data folder masked, the server's own folder
    // inside it visible again, the network as usual.
    proc::SandboxPolicy p;
    p.seatbelt = std::move(*text);
    p.files = proc::SandboxPolicy::Files::write_all;
    p.network = proc::SandboxPolicy::Network::full;
    p.hide = spec.deny_paths;
    p.write = spec.allow_paths;
    return p;
}

Result<std::unique_ptr<Connection>> open_stdio(const StdioSpec& spec) {
    auto c = std::make_unique<StdioConnection>();
    if (auto st = c->start(spec); !st) return std::unexpected(st.error());
    return std::unique_ptr<Connection>(std::move(c));
}

// ------------------------------------------------------------------------------------------------ McpClient

McpClient::McpClient(std::unique_ptr<Connection> connection) : conn_(std::move(connection)) {}
McpClient::~McpClient() { close(); }

Status McpClient::initialize(std::chrono::milliseconds timeout, std::stop_token stop) {
    Json params = Json::object({{"protocolVersion", kProtocolVersion}, {"capabilities", Json::object()},
                                {"clientInfo", Json::object({{"name", "astrala"}, {"version", "1"}})}});
    auto r = conn_->request("initialize", params, timeout, stop);
    if (!r) return std::unexpected(r.error());
    if (!r->is_object()) return fail("invalid", "The MCP server answered initialize with something else.", 502);
    const Json& v = (*r)["protocolVersion"];
    bool known = false;
    for (auto k : kProtocolVersions)
        if (v.is_string() && v.str() == k) known = true;
    if (!known)
        return fail("invalid", std::format("Unsupported protocol version from the server: {}",
                                           py_prefix(v.is_string() ? v.str() : v.dump(), 60)), 502);
    conn_->set_protocol_version(v.str());
    server_info_ = (*r)["serverInfo"];
    return conn_->notify("notifications/initialized", Json());
}

Result<std::vector<ToolInfo>> McpClient::list_tools(std::chrono::milliseconds timeout, std::stop_token stop) {
    std::vector<ToolInfo> out;
    Json cursor;
    for (std::size_t page = 0; page < kMaxListPages && out.size() < kMaxTools; ++page) {
        Json params = cursor.is_string() ? Json::object({{"cursor", cursor}}) : Json();
        auto r = conn_->request("tools/list", params, timeout, stop);
        if (!r) return std::unexpected(r.error());
        if (!r->is_object() || !(*r)["tools"].is_array()) return fail("invalid", "The MCP server sent an invalid tool list.", 502);
        for (const auto& t : (*r)["tools"].items()) {
            if (out.size() >= kMaxTools) break;
            if (!t.is_object() || !t["name"].is_string() || t["name"].str().empty() || t["name"].str().size() > 1024) continue;
            ToolInfo info;
            info.name = t["name"].str();
            info.description = t["description"].is_string() ? py_strip(t["description"].str()) : std::string();
            const Json& s = t["inputSchema"];
            info.schema = s.truthy() ? s : Json::object({{"type", "object"}, {"properties", Json::object()}});
            out.push_back(std::move(info));
        }
        cursor = (*r)["nextCursor"];
        if (!cursor.is_string() || cursor.str().empty() || cursor.str().size() > 4096) break;
    }
    return out;
}

Result<std::pair<std::string, bool>> McpClient::call_tool(std::string_view name, const Json& args,
                                                          std::chrono::milliseconds timeout, std::stop_token stop) {
    auto r = conn_->request("tools/call", Json::object({{"name", name}, {"arguments", args.is_object() ? args : Json::object()}}),
                            timeout, stop);
    if (!r) return std::unexpected(r.error());
    if (!r->is_object()) return fail("invalid", "The MCP server sent an invalid tool result.", 502);
    return result_text(*r);
}

namespace {
Result<Json> object_result(Result<Json> r) {
    if (!r) return r;
    if (!r->is_object()) return fail("invalid", "The MCP server sent an invalid answer.", 502);
    return r;
}
}   // namespace

Result<Json> McpClient::list_resources(std::chrono::milliseconds timeout, std::stop_token stop) {
    return object_result(conn_->request("resources/list", Json(), timeout, stop));
}
Result<Json> McpClient::read_resource(std::string_view uri, std::chrono::milliseconds timeout, std::stop_token stop) {
    return object_result(conn_->request("resources/read", Json::object({{"uri", uri}}), timeout, stop));
}
Result<Json> McpClient::list_prompts(std::chrono::milliseconds timeout, std::stop_token stop) {
    return object_result(conn_->request("prompts/list", Json(), timeout, stop));
}
Result<Json> McpClient::get_prompt(std::string_view name, const Json& args, std::chrono::milliseconds timeout,
                                   std::stop_token stop) {
    return object_result(conn_->request("prompts/get", Json::object({{"name", name}, {"arguments", args}}), timeout, stop));
}
bool McpClient::alive() const noexcept { return conn_ && conn_->alive(); }
std::string McpClient::closed_reason() const { return conn_ ? conn_->closed_reason() : std::string("closed"); }
std::string_view McpClient::transport() const noexcept { return conn_ ? conn_->transport() : std::string_view("http"); }
void McpClient::close() noexcept {
    if (conn_) conn_->close();
}

std::pair<std::string, bool> result_text(const Json& result) {
    std::vector<std::string> parts;
    for (const auto& block : result["content"].items()) {
        const std::string_view kind = block["type"].string_or("");
        if (kind == "text") {
            parts.push_back(block["text"].is_string() ? block["text"].str() : block["text"].dump());
        } else if (kind == "image") {
            parts.emplace_back("[image result omitted]");
        } else if (kind == "resource") {
            const Json& res = block["resource"];
            if (res["text"].is_string() && !res["text"].str().empty())
                parts.push_back(res["text"].str());
            else
                parts.push_back(std::format("[resource {}]", res["uri"].string_or("")));
        } else {
            parts.push_back(std::format("[{} result omitted]", py_prefix(kind.empty() ? std::string_view("unknown") : kind, 40)));
        }
    }
    if (parts.empty()) {
        const Json* s = result.find("structuredContent");
        if (s != nullptr && !s->is_null()) {
            PythonDumpOptions o;
            o.ensure_ascii = false;
            o.indent = 1;
            parts.push_back(python_json_dumps(*s, o));
        }
    }
    std::string text;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i) text.push_back('\n');
        text += parts[i];
    }
    if (text.empty()) text = "[empty result]";
    return {std::move(text), result["isError"].truthy()};
}

std::string describe(const Error& e) {
    std::string_view kind = "ConnectError";
    if (e.code == "rpc") kind = "McpError";
    else if (e.code == "timeout") kind = "TimeoutError";
    else if (e.code == "closed") kind = "ConnectionError";
    else if (e.code == "blocked") kind = "Blocked";
    else if (e.code == "not_found") kind = "FileNotFoundError";
    else if (e.code == "invalid" || e.code == "parse" || e.code == "limit") kind = "ProtocolError";
    else if (e.code == "cancelled") kind = "CancelledError";
    return py_prefix(std::format("{}: {}", kind, e.message), 400);
}

}   // namespace astrala::feat_mcp
