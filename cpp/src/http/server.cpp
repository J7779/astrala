// Listener, accept loop, per-connection HTTP/1.1 exchange loop, response writing, graceful shutdown.
// Python reference: uvicorn as server.py and astrala/lanserve.py run it (timeout_keep_alive=5, limit_concurrency ->
// 503, graceful shutdown), security.BodyLimitMiddleware (413 body {"error":..,"detail":..} with Connection: close
// is the application's renderer; the server refuses bodies over the limit before reading them).
#include "astrala/http/server.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <format>
#include <list>
#include <mutex>
#include <thread>

#include "astrala/http/parser.hpp"
#include "connection.hpp"
#include "gzip.hpp"
#include "netsock.hpp"

namespace astrala::http {

using detail::Clock;
using detail::Connection;

namespace {

constexpr std::string_view kBusyResponse =
    "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\nContent-Length: 28\r\n"
    "Retry-After: 1\r\nConnection: close\r\n\r\n{\"detail\":\"Server is busy.\"}";
static_assert(std::string_view("{\"detail\":\"Server is busy.\"}").size() == 28);
constexpr std::string_view kContinue = "HTTP/1.1 100 Continue\r\n\r\n";
constexpr std::size_t kGzipMinBytes = 1024;
constexpr std::chrono::milliseconds kAcceptBackoff{100};
constexpr std::chrono::milliseconds kLinger{500};   // lingering close after the last response

using netsock::set_cloexec_nonblock;
using netsock::set_int_opt;

// Request body read from the connection (Content-Length or chunked), with 100-continue and limits.
class ConnBody final : public BodySource {
public:
    ConnBody(Connection& c, const RequestHead& head, const Timeouts& t, const Limits& limits)
        : c_(c), head_(head), timeouts_(t), limits_(limits), remaining_(head.content_length) {}

    Result<std::size_t> read_body(std::span<char> into, std::uint64_t limit) override {
        if (failed_) return fail("io", "Request body unavailable.", 400);
        if (head_.framing == BodyFraming::none || into.empty()) return std::size_t{0};
        if (head_.framing == BodyFraming::length && head_.content_length > limit) {
            failed_ = true;
            return fail("limit", "Request body too large.", 413);
        }
        if (head_.expect_continue && !sent_continue_) {
            sent_continue_ = true;
            if (auto st = c_.send_all(kContinue, timeouts_.write); !st) {
                failed_ = true;
                return fail("io", "Connection closed.", 400);
            }
        }
        auto r = head_.framing == BodyFraming::length ? read_length(into) : read_chunked(into, limit);
        if (!r) failed_ = true;
        return r;
    }

    bool finished() const noexcept override {
        if (head_.framing == BodyFraming::none) return true;
        if (head_.framing == BodyFraming::length) return remaining_ == 0;
        return decoder_ && decoder_->done() && pending_.size() == pending_pos_;
    }

    [[nodiscard]] bool failed() const noexcept { return failed_; }
    [[nodiscard]] bool continue_pending() const noexcept { return head_.expect_continue && !sent_continue_; }

    // Reads and discards the rest of the body if it is small; false if the connection cannot be reused.
    [[nodiscard]] bool drain() {
        if (finished()) return true;
        if (failed_ || continue_pending()) return false;
        if (head_.framing == BodyFraming::length && remaining_ > limits_.max_drain_bytes) return false;
        std::string sink(16 * 1024, '\0');
        std::uint64_t seen = 0;
        while (!finished()) {
            auto n = read_body(std::span<char>(sink), UINT64_MAX);
            if (!n || *n == 0) return finished();
            seen += *n;
            if (seen > limits_.max_drain_bytes) return false;
        }
        return true;
    }

private:
    void set_min_rate(std::uint64_t bytes_per_second, std::chrono::milliseconds grace) noexcept override {
        rate_ = bytes_per_second;
        grace_ = grace;
    }

    Result<std::size_t> more() {
        if (!started_) {
            started_ = true;
            start_ = Clock::now();
        }
        auto deadline = Clock::now() + timeouts_.read;
        bool rate_bound = false;
        if (rate_ != 0) {
            // the time by which one more byte must arrive to keep the average rate
            const auto due = start_ + grace_ + std::chrono::milliseconds(received_ / rate_ * 1000 + (received_ % rate_) * 1000 / rate_);
            if (due < deadline) {
                deadline = due;
                rate_bound = true;
            }
        }
        auto n = c_.fill(deadline, false, SIZE_MAX);
        if (n) received_ += *n;
        if (!n) {
            if (n.error().code == "timeout" && rate_bound) return fail("timeout", "Request body arrives too slowly.", 408);
            if (n.error().code == "timeout") return fail("timeout", "Timed out reading the request body.", 408);
            return fail("io", "Connection lost while reading the request body.", 400);
        }
        if (*n == 0) return fail("io", "Request body ended early.", 400);
        return *n;
    }

    Result<std::size_t> read_length(std::span<char> into) {
        if (remaining_ == 0) return std::size_t{0};
        if (c_.buffered().empty()) {
            if (auto n = more(); !n) return std::unexpected(n.error());
        }
        const auto buf = c_.buffered();
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>({remaining_, buf.size(), into.size()}));
        std::copy_n(buf.begin(), n, into.begin());
        c_.consume(n);
        remaining_ -= n;
        return n;
    }

    Result<std::size_t> read_chunked(std::span<char> into, std::uint64_t limit) {
        if (!decoder_) decoder_.emplace(limit, limits_);
        for (;;) {
            if (pending_pos_ < pending_.size()) {
                const auto n = std::min(into.size(), pending_.size() - pending_pos_);
                std::copy_n(pending_.begin() + static_cast<std::ptrdiff_t>(pending_pos_), n, into.begin());
                pending_pos_ += n;
                if (pending_pos_ == pending_.size()) {
                    pending_.clear();
                    pending_pos_ = 0;
                }
                return n;
            }
            if (decoder_->done()) return std::size_t{0};
            if (c_.buffered().empty()) {
                if (auto n = more(); !n) return std::unexpected(n.error());
            }
            auto p = decoder_->decode(c_.buffered(), pending_, into.size());
            if (!p) return std::unexpected(p.error());
            c_.consume(p->consumed);
        }
    }

    Connection& c_;
    const RequestHead& head_;
    const Timeouts& timeouts_;
    const Limits& limits_;
    std::uint64_t remaining_;
    std::optional<ChunkedDecoder> decoder_;
    std::string pending_;
    std::size_t pending_pos_ = 0;
    bool sent_continue_ = false;
    bool failed_ = false;
    std::uint64_t rate_ = 0;                       // minimum bytes/s (0 = off)
    std::chrono::milliseconds grace_{0};
    bool started_ = false;
    Clock::time_point start_{};
    std::uint64_t received_ = 0;                   // bytes read from the socket for this body (framing included)
};

class ConnWriter final : public StreamWriter {
public:
    ConnWriter(Connection& c, bool chunked, std::chrono::milliseconds timeout, Gzip* gz)
        : c_(c), chunked_(chunked), timeout_(timeout), gz_(gz) {}

    Status write(std::string_view data) override {
        if (data.empty()) return {};
        if (gz_ != nullptr) {
            auto z = gz_->update(data, false);
            if (!z) return fail("io", "Compression failed.");
            if (z->empty()) return {};
            return send(*z);
        }
        return send(data);
    }
    bool client_connected() override { return !c_.peer_gone(); }
    bool stop_requested() const noexcept override { return c_.stopping(); }
    bool wait(std::chrono::milliseconds d) override { return c_.wait_alive(d); }

    Status finish() {
        if (gz_ != nullptr) {
            auto z = gz_->update({}, true);
            if (!z) return fail("io", "Compression failed.");
            if (!z->empty()) {
                if (auto st = send(*z); !st) return st;
            }
        }
        if (chunked_) return c_.send_all("0\r\n\r\n", timeout_);
        return {};
    }

private:
    Status send(std::string_view data) {
        Status st = chunked_ ? c_.send_all(std::format("{:x}\r\n{}\r\n", data.size(), data), timeout_)
                             : c_.send_all(data, timeout_);
        if (!st) return fail("closed", "Client disconnected.");
        return {};
    }
    Connection& c_;
    bool chunked_;
    std::chrono::milliseconds timeout_;
    Gzip* gz_;
};

bool wants_gzip(const Request& req) {
    for (const auto v : req.headers().get_all("accept-encoding")) {
        std::string_view rest = v;
        while (!rest.empty()) {
            const auto comma = rest.find(',');
            auto item = rest.substr(0, comma);
            while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
            const auto semi = item.find(';');
            auto name = item.substr(0, semi);
            while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
            if (iequals(name, "gzip")) {
                const auto q = semi == std::string_view::npos ? std::string_view() : item.substr(semi + 1);
                return q.find("q=0") == std::string_view::npos || q.find("q=0.") != std::string_view::npos;
            }
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    return false;
}

bool compressible(std::string_view ct) {
    if (ct.starts_with("text/event-stream")) return false;
    return ct.starts_with("text/") || ct.starts_with("application/json") || ct.starts_with("application/javascript") ||
           ct.starts_with("image/svg+xml") || ct.starts_with("application/manifest+json") ||
           ct.starts_with("application/xml");
}

}   // namespace

// ---------------------------------------------------------------- server state

struct Server::Impl {
    std::shared_ptr<const Router> router;
    ServerOptions opt;
    struct Listener {
        netsock::Sock fd;
        std::uint16_t port = 0;
        ListenerOptions opt;
    };
    std::vector<Listener> listeners;
    netsock::WakePair wake;   // wake.r readable once stop() signalled
    std::atomic<bool> stopping{false};
    bool started = false;
    bool stopped = false;
    std::jthread accept_thread;

    struct Worker {
        std::shared_ptr<Connection> conn;
        bool done = false;   // guarded by mu
        std::jthread thread;
    };
    // Invariant: a Worker stays in `workers` until its thread set done (under mu) and will touch nothing else;
    // only then may it be removed (which joins the thread). conn stays valid while the Worker is listed.
    mutable std::mutex mu;
    std::condition_variable cv;
    std::list<Worker> workers;

    void report(std::string_view what) const {
        if (opt.on_internal_error) {
            try {
                opt.on_internal_error(what);
            } catch (...) {
            }
        }
    }

    std::size_t live_count() const {
        std::lock_guard g(mu);
        return static_cast<std::size_t>(std::ranges::count_if(workers, [](const Worker& w) { return !w.done; }));
    }

    void reap() {
        std::list<Worker> finished;
        {
            std::lock_guard g(mu);
            for (auto it = workers.begin(); it != workers.end();) {
                auto next = std::next(it);
                if (it->done) finished.splice(finished.end(), workers, it);
                it = next;
            }
        }
        // destroyed here, outside the lock: joins threads that already finished their work
    }

    struct Origin {
        std::string tag;
        bool tls = false;
        StreamFactory factory;
    };
    void accept_loop();
    void accept_from(Listener& l);
    Status spawn(std::shared_ptr<Connection> conn, Origin origin);
    void serve(Connection& c, const Origin& origin);
    bool exchange(Connection& c, const Origin& origin, std::size_t served, bool& keep);
    void send_error_and_close(Connection& c, int status, std::string_view message);
    bool write_response(Connection& c, Request& req, Response& resp, bool keep);
};

void Server::Impl::send_error_and_close(Connection& c, int status, std::string_view message) {
    const std::string body = std::format("{{\"detail\":{}}}", json_quote(message));
    const std::string out = std::format(
        "HTTP/1.1 {} {}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nDate: {}\r\nConnection: close\r\n\r\n{}",
        status, reason_phrase(status), body.size(), http_date_now(), body);
    (void)c.send_all(out, opt.timeouts.write);
}

void Server::Impl::accept_loop() {
    for (;;) {
        std::vector<pollfd> fds;   // Winsock: the same struct (WSAPOLLFD)
        for (const auto& l : listeners) fds.push_back(pollfd{l.fd.get(), POLLIN, 0});
        fds.push_back(pollfd{wake.r.get(), POLLIN, 0});
        const int rc = netsock::poll(fds.data(), fds.size(), 1000);
        if (stopping.load()) return;
        if (rc < 0) {
            if (netsock::err() == EINTR) continue;
            report("poll on the listeners failed");
            return;
        }
        reap();
        if ((fds.back().revents & POLLIN) != 0) return;
        for (std::size_t i = 0; i < listeners.size(); ++i) {
            if ((fds[i].revents & POLLIN) != 0) accept_from(listeners[i]);
        }
    }
}

void Server::Impl::accept_from(Listener& l) {
    for (;;) {
        sockaddr_storage addr{};
        netsock::Sock sock = netsock::accept_socket(l.fd.get(), addr);   // not inherited, non-blocking
        if (!sock.valid()) {
            const int e = netsock::err();
            if (e == EINTR) continue;
            if (e == EMFILE || e == ENFILE || e == ENOBUFS || e == ENOMEM) {
                report("accept: out of descriptors");
                pollfd w{wake.r.get(), POLLIN, 0};
                (void)netsock::poll(&w, 1, static_cast<int>(kAcceptBackoff.count()));
            }
            return;   // EAGAIN or backoff done
        }
        const netsock::sock_t fd = sock.get();
        set_int_opt(fd, IPPROTO_TCP, TCP_NODELAY, 1);
        std::array<char, INET6_ADDRSTRLEN> text{};
        std::uint16_t port = 0;
        if (addr.ss_family == AF_INET) {
            const auto* a = reinterpret_cast<const sockaddr_in*>(&addr);   // C API: family checked above
            ::inet_ntop(AF_INET, &a->sin_addr, text.data(), text.size());
            port = ntohs(a->sin_port);
        } else if (addr.ss_family == AF_INET6) {
            const auto* a = reinterpret_cast<const sockaddr_in6*>(&addr);  // C API: family checked above
            ::inet_ntop(AF_INET6, &a->sin6_addr, text.data(), text.size());
            port = ntohs(a->sin6_port);
        }
        const std::string address(text.data(), ::strnlen(text.data(), text.size()));
        if (live_count() >= opt.max_connections) {
            // Plain-text 503 only on a plain listener (a TLS client would not understand it).
            if (!l.opt.stream_factory) (void)netsock::send_some(fd, kBusyResponse.data(), kBusyResponse.size(), netsock::kDontWait);
            netsock::shutdown(fd, netsock::shut_rdwr);
            continue;   // `sock` closes it
        }
        auto conn = std::make_shared<Connection>(std::move(sock), wake.r.get(), stopping, address, port);
        if (auto st = spawn(std::move(conn), Origin{l.opt.tag, l.opt.is_tls, l.opt.stream_factory}); !st) {
            if (!l.opt.stream_factory) (void)netsock::send_some(fd, kBusyResponse.data(), kBusyResponse.size(), netsock::kDontWait);
        }
    }
}

Status Server::Impl::spawn(std::shared_ptr<Connection> conn, Origin origin) {
    conn->set_timeouts(opt.timeouts.read, opt.timeouts.write);
    std::lock_guard g(mu);
    if (stopping.load()) return fail("busy", "Server is stopping.", 503);
    auto& w = workers.emplace_back();
    w.conn = conn;
    try {
        w.thread = std::jthread([this, &w, c = conn, o = std::move(origin)] {
            try {
                bool ready = true;
                if (o.factory) {
                    auto stream = o.factory(c->raw_fd());
                    if (stream && *stream) {
                        c->attach_stream(std::move(*stream));
                        c->set_timeouts(opt.timeouts.read, opt.timeouts.write);
                    } else {
                        ready = false;
                    }
                }
                if (ready) serve(*c, o);
                else c->close_now();
            } catch (...) {
                report("exception escaped a connection");
            }
            {
                std::lock_guard lock(mu);
                w.done = true;
            }
            cv.notify_all();
        });
    } catch (...) {
        report("could not start a connection thread");
        w.done = true;
        return fail("busy", "Could not start a connection thread.", 503);
    }
    return {};
}

void Server::Impl::serve(Connection& c, const Origin& origin) {
    std::size_t served = 0;
    bool keep = true;
    while (keep) {
        if (!exchange(c, origin, served, keep)) break;
        ++served;
    }
    c.linger(kLinger);
    c.close_now();
}

// One request/response. Returns false when the connection must end now.
bool Server::Impl::exchange(Connection& c, const Origin& origin, std::size_t served, bool& keep) {
    const Limits& lim = opt.limits;
    // 1. wait for the start of a request
    if (c.buffered().empty()) {
        const auto wait = served == 0 ? opt.timeouts.header : opt.timeouts.idle;
        auto n = c.fill(Clock::now() + wait, true, lim.max_header_bytes);
        if (!n || *n == 0) return false;   // idle timeout, stop, EOF: close quietly
    }
    // 2. the head, bounded in size and time
    const auto head_deadline = Clock::now() + opt.timeouts.header;
    std::size_t scanned = 0;
    std::size_t head_len = 0;
    for (;;) {
        const auto buf = c.buffered();
        for (std::size_t i = scanned; i < buf.size(); ++i) {
            if (buf[i] != '\n') continue;
            if (i == 0 || buf[i - 1] != '\r') {
                send_error_and_close(c, 400, "Bare LF in request head.");
                return false;
            }
            if (i >= 3 && buf[i - 2] == '\n' && buf[i - 3] == '\r') {
                // "\r\n\r\n" — unless these are leading empty lines before the request line
                const auto before = buf.substr(0, i + 1);
                const auto first_non_crlf = before.find_first_not_of("\r\n");
                if (first_non_crlf != std::string_view::npos) {
                    head_len = i + 1;
                    break;
                }
            }
        }
        if (head_len != 0) break;
        scanned = buf.size();
        if (buf.size() > lim.max_header_bytes) {
            send_error_and_close(c, 431, "Request head too large.");
            return false;
        }
        auto n = c.fill(head_deadline, false, lim.max_header_bytes + 4 - std::min(buf.size(), lim.max_header_bytes));
        if (!n) {
            if (n.error().code == "timeout") send_error_and_close(c, 408, "Request head timed out.");
            return false;
        }
        if (*n == 0) return false;
    }
    auto head = parse_request_head(c.buffered().substr(0, head_len), lim);
    if (!head) {
        send_error_and_close(c, head.error().status == 0 ? 400 : head.error().status, head.error().message);
        return false;
    }
    c.consume(head_len);

    std::string path = "*";
    bool encoded_separator = false;
    if (!head->asterisk) {
        auto p = normalize_path_flagged(head->raw_path);
        if (!p) {
            send_error_and_close(c, p.error().status == 0 ? 400 : p.error().status, p.error().message);
            return false;
        }
        path = std::move(p->path);
        encoded_separator = p->encoded_separator;
    }
    auto query = parse_query(head->raw_query, lim.max_query_params);
    if (!query) {
        send_error_and_close(c, 400, query.error().message);
        return false;
    }

    Request req(std::move(*head), std::move(path), std::move(*query), c.address(), c.port(), lim.default_body_limit);
    ConnBody body(c, req.head(), opt.timeouts, lim);
    req.set_body_source(&body);
    req.set_listener(origin.tag, origin.tls);
    req.set_encoded_separator(encoded_separator);

    Response resp = router->handle(req);
    // A WebSocket (or other) upgrade request that no handler accepted: 403, as uvicorn + Starlette answer when no
    // WebSocket route matches (docs/status/ws.md row 1).
    if (req.headers().contains("upgrade") && req.headers().has_token("connection", "upgrade") &&
        resp.kind() != Response::Kind::upgrade) {
        resp = router->error_response(req, 403, "Forbidden");
        resp.close_connection();
    }
    if (!resp.valid()) {
        report(std::format("refused response: {}", resp.why()));
        resp = router->error_response(req, 500, "Internal Server Error");
        if (!resp.valid()) resp = Response::detail(500, "Internal Server Error");
    }

    keep = req.head().keep_alive && !resp.closes_connection() && !c.stopping() &&
           served + 1 < lim.max_requests_per_connection;
    if (keep && !body.finished()) {
        // A small unread body is drained after the response; a large one, a failed one, or one the client is
        // still waiting to send (100-continue never sent) ends the connection.
        if (body.failed() || body.continue_pending() ||
            (!req.chunked() && req.content_length().value_or(0) > lim.max_drain_bytes)) {
            keep = false;
        }
    }
    if (body.failed()) keep = false;
    if (!write_response(c, req, resp, keep)) return false;
    if (resp.kind() == Response::Kind::upgrade && resp.status() == 101) return false;
    if (keep && !body.finished() && !body.drain()) keep = false;
    return keep;
}

bool Server::Impl::write_response(Connection& c, Request& req, Response& resp, bool keep) {
    const bool head_only = req.method() == "HEAD";
    int status = resp.status();
    if (status < 100 || status > 999) status = 500;
    auto kind = resp.kind();
    if (kind == Response::Kind::upgrade && (req.http_minor() == 0 || status != 101 || !resp.upgrade_handler())) {
        resp = router->error_response(req, 400, "Upgrade not possible.");
        status = resp.status();
        kind = resp.kind();
        keep = false;
    }
    const bool no_body = (status >= 100 && status < 200) || status == 204 || status == 304;

    std::string body_out;
    bool gz_stream = false;
    std::optional<Gzip> gz;
    const auto ctype = resp.headers().get_or("content-type", "");
    const bool can_gzip = opt.gzip && resp.compression_allowed() && !no_body && !resp.headers().contains("content-encoding") &&
                          compressible(ctype) && wants_gzip(req);
    if (kind == Response::Kind::buffer && !no_body) {
        if (can_gzip && resp.body().size() >= kGzipMinBytes) {
            Gzip z;
            auto out = z.update(resp.body(), true);
            if (out) {
                body_out = std::move(*out);
                resp.header("Content-Encoding", "gzip");
                resp.add_header("Vary", "Accept-Encoding");
            } else {
                body_out = resp.body();
            }
        } else {
            body_out = resp.body();
        }
    } else if (kind == Response::Kind::stream && can_gzip && !head_only) {
        gz.emplace();
        gz_stream = true;
        resp.header("Content-Encoding", "gzip");
        resp.add_header("Vary", "Accept-Encoding");
    }

    const bool chunked = kind == Response::Kind::stream && !no_body && req.http_minor() == 1;
    if (kind == Response::Kind::stream && !no_body && !chunked) keep = false;   // HTTP/1.0: the close ends the body
    if (kind == Response::Kind::upgrade) keep = false;

    std::string out = std::format("HTTP/1.1 {} {}\r\n", status, reason_phrase(status));
    for (const auto& [n, v] : resp.headers().fields()) out += std::format("{}: {}\r\n", n, v);
    out += std::format("Date: {}\r\n", http_date_now());
    if (kind == Response::Kind::upgrade) {
        out += "Connection: Upgrade\r\n";
    } else {
        if (!no_body) {
            if (kind == Response::Kind::buffer) out += std::format("Content-Length: {}\r\n", body_out.size());
            if (kind == Response::Kind::file) {
                out += std::format("Content-Length: {}\r\n", resp.file_body()->length);
            }
            if (chunked) out += "Transfer-Encoding: chunked\r\n";
        }
        if (!keep) out += "Connection: close\r\n";
        else if (req.http_minor() == 0) out += "Connection: keep-alive\r\n";
    }
    out += "\r\n";

    const auto wt = opt.timeouts.write;
    switch (kind) {
        case Response::Kind::buffer:
            if (!head_only && !no_body) out += body_out;
            if (!c.send_all(out, wt)) return false;
            break;
        case Response::Kind::file: {
            if (!c.send_all(out, wt)) return false;
            if (!head_only && !no_body) {
                const auto* f = resp.file_body();
                if (!c.send_file(f->fd.get(), f->offset, f->length, wt)) return false;
            }
            break;
        }
        case Response::Kind::stream: {
            if (!c.send_all(out, wt)) return false;
            if (head_only || no_body || !resp.producer()) break;
            ConnWriter w(c, chunked, wt, gz_stream ? &*gz : nullptr);
            Status st;
            try {
                st = resp.producer()(w);
            } catch (...) {
                report("exception escaped a stream producer");
                st = fail("io", "producer threw");
            }
            if (!st) return false;   // the client sees a truncated body (no final chunk)
            if (!w.finish()) return false;
            break;
        }
        case Response::Kind::upgrade: {
            if (!c.send_all(out, wt)) return false;
            c.set_timeouts(std::chrono::milliseconds(0), wt);
            try {
                resp.upgrade_handler()(c);
            } catch (...) {
                report("exception escaped an upgrade handler");
            }
            return false;
        }
    }
    return keep;
}

// ---------------------------------------------------------------- public API

Server::Server(std::shared_ptr<const Router> router, ServerOptions options) : impl_(std::make_unique<Impl>()) {
    impl_->router = std::move(router);
    impl_->opt = std::move(options);
}

Server::~Server() { stop(); }

namespace {

Result<netsock::Sock> open_listener(const ListenerOptions& l, int backlog, std::uint16_t& bound_port) {
    if (!netsock::startup()) return fail("io", "The socket library could not be started.");
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV | AI_PASSIVE;
    addrinfo* res = nullptr;
    const std::string port = std::to_string(l.port);
    if (::getaddrinfo(l.host.c_str(), port.c_str(), &hints, &res) != 0 || res == nullptr) {
        return fail("io", std::format("Invalid listen address {:?} (numeric addresses only).", l.host));
    }
    struct Free {
        void operator()(addrinfo* a) const noexcept { ::freeaddrinfo(a); }
    };
    const std::unique_ptr<addrinfo, Free> guard(res);
    netsock::Sock sock = netsock::open_socket(res->ai_family, res->ai_socktype, res->ai_protocol);   // not inherited, non-blocking
    if (!sock.valid()) return fail("io", "socket() failed.");
    netsock::exclusive_bind(sock.get());   // POSIX SO_REUSEADDR; Windows SO_EXCLUSIVEADDRUSE (a busy port stays refused)
    if (res->ai_family == AF_INET6) set_int_opt(sock.get(), IPPROTO_IPV6, IPV6_V6ONLY, 1);
    if (netsock::bind_to(sock.get(), res->ai_addr, res->ai_addrlen) != 0) {
        return fail("io", std::format("Cannot bind {}:{}: {}", l.host, l.port, netsock::error_text(netsock::err())));
    }
    if (::listen(sock.get(), backlog) != 0) return fail("io", "listen() failed.");
    sockaddr_storage bound{};
    if (netsock::local_address(sock.get(), bound)) bound_port = netsock::port_of(bound);
    return sock;
}

}   // namespace

Status Server::start() {
    Impl& s = *impl_;
    if (s.started) return fail("invalid", "Server already started.");
    if (!s.router) return fail("invalid", "No router.");
    if (!netsock::make_wake_pair(s.wake)) return fail("io", "pipe() failed.");
    std::vector<ListenerOptions> wanted = s.opt.streams_only ? std::vector<ListenerOptions>{} : s.opt.listeners;
    if (wanted.empty() && !s.opt.streams_only) wanted.push_back(ListenerOptions{s.opt.host, s.opt.port, "main", false, {}});
    std::vector<Impl::Listener> opened;
    for (auto& l : wanted) {
        std::uint16_t bound = 0;
        auto fd = open_listener(l, s.opt.backlog, bound);
        if (!fd) return std::unexpected(fd.error());   // already opened listeners close with `opened`
        opened.push_back(Impl::Listener{std::move(*fd), bound, std::move(l)});
    }
    s.listeners = std::move(opened);
    s.started = true;
    s.accept_thread = std::jthread([&s] { s.accept_loop(); });
    return {};
}

std::uint16_t Server::port(std::size_t i) const noexcept {
    return i < impl_->listeners.size() ? impl_->listeners[i].port : 0;
}

Status Server::serve_stream(std::unique_ptr<ByteStream> stream, std::string peer_address, std::uint16_t peer_port,
                            std::string listener_tag, bool is_tls) {
    Impl& s = *impl_;
    if (!stream) return fail("invalid", "No stream.");
    if (!s.started || s.stopping.load()) return fail("busy", "Server is not running.", 503);
    s.reap();
    if (s.live_count() >= s.opt.max_connections) return fail("busy", "Server is busy.", 503);
    auto conn = std::make_shared<Connection>(std::move(stream), netsock::Sock(), s.wake.r.get(), s.stopping,
                                             std::move(peer_address), peer_port);
    return s.spawn(std::move(conn), Impl::Origin{std::move(listener_tag), is_tls, {}});
}

std::size_t Server::active_connections() const { return impl_->live_count(); }

void Server::stop() { stop(impl_->opt.shutdown_grace); }

void Server::stop(std::chrono::milliseconds grace) {
    Impl& s = *impl_;
    if (!s.started || s.stopped) return;
    s.stopped = true;
    s.stopping.store(true, std::memory_order_release);
    s.wake.signal();   // the wake end stays readable: a broadcast to every poller
    if (s.accept_thread.joinable()) s.accept_thread.join();
    for (auto& l : s.listeners) l.fd.reset();
    {
        std::unique_lock lock(s.mu);
        s.cv.wait_until(lock, Clock::now() + grace, [&] {
            return std::ranges::all_of(s.workers, [](const Impl::Worker& w) { return w.done; });
        });
        for (auto& w : s.workers) {
            if (!w.done) w.conn->hard_shutdown();
        }
    }
    std::list<Impl::Worker> all;
    {
        std::lock_guard g(s.mu);
        all.splice(all.end(), s.workers);
    }
    all.clear();   // joins every connection thread
}

}   // namespace astrala::http
