// WebSocket connection (RFC 6455 sections 5.5, 7): receive loop, sends under one writer lock, close handshake,
// keep-alive. Python reference: none serves WebSockets (see cpp/docs/status/ws.md for the Python app's uses).
#include "astrala/ws/connection.hpp"

#include <atomic>
#include <mutex>
#include <utility>
#include <vector>

#include "astrala/ws/socket.hpp"

namespace astrala::ws {

namespace {

using Clock = std::chrono::steady_clock;

[[nodiscard]] std::int64_t now_ticks() noexcept { return Clock::now().time_since_epoch().count(); }

}   // namespace

struct Connection::Impl {
    Impl(ByteStream& s, Role r, Options o) : stream(&s), role(r), opt(o), decoder(r, o.limits) {}

    std::unique_ptr<ByteStream> owned;   // set when the Connection owns the stream
    ByteStream* stream;                  // non-owning view: `owned` or the caller's stream (outlives us by contract)
    Role role;
    Options opt;
    std::string subprotocol;

    // Writer state. Invariant (under write_mu): at most one close frame is written, and no frame after it.
    std::mutex write_mu;
    bool close_sent = false;
    std::atomic<std::uint16_t> sent_code{0};
    std::atomic<std::int64_t> close_sent_at{0};   // steady clock ticks; 0 = no close sent
    std::atomic<bool> finished{false};            // the stream has been closed; the connection is over
    std::atomic<bool> receiving{false};           // one thread at a time owns the receiver state below

    // Receiver state: touched only by the thread that set `receiving` (acquire/release orders the hand-over).
    Decoder decoder;
    std::vector<std::byte> buf;
    std::size_t beg = 0;
    std::size_t end = 0;
    Clock::time_point last_rx = Clock::now();
    bool ping_outstanding = false;
    Clock::time_point ping_at{};

    void shutdown() noexcept {
        finished.store(true);
        stream->close();
    }

    Status send_frame(Opcode op, std::span<const std::byte> payload) {
        std::scoped_lock lock(write_mu);
        if (finished.load() || close_sent) return fail("closed", "the connection is closing or closed");
        std::optional<MaskKey> mask;
        if (role == Role::client) mask = random_mask();
        auto frame = encode_frame(op, true, payload, mask);
        if (!frame) return std::unexpected(frame.error());
        if (op == Opcode::close) {
            close_sent = true;
            close_sent_at.store(now_ticks());
            const std::uint16_t code = payload.size() >= 2 ? static_cast<std::uint16_t>((std::to_integer<unsigned>(payload[0]) << 8) |
                                                                                        std::to_integer<unsigned>(payload[1]))
                                                           : kCloseNoStatus;
            sent_code.store(code);
        }
        if (auto w = stream->write(*frame); !w) {
            shutdown();
            return w;
        }
        return {};
    }

    // Sends a close frame with `code` unless one was sent already (errors ignored: the stream is dropped next).
    void send_close_quietly(std::uint16_t code) {
        if (auto p = close_payload(code, {}); p) (void)send_frame(Opcode::close, as_bytes(*p));
    }

    Result<Message> loop(std::stop_token stop, bool draining) {
        while (true) {
            while (beg < end) {
                auto step = decoder.advance(std::span<const std::byte>(buf).subspan(beg, end - beg));
                if (!step) {
                    send_close_quietly(close_code_for(step.error()));
                    shutdown();
                    return std::unexpected(step.error());
                }
                beg += step->consumed;
                if (!step->event) continue;
                Event& ev = *step->event;
                switch (ev.kind) {
                    case Event::Kind::ping:
                        if (close_sent_at.load() == 0) {
                            if (auto s = send_frame(Opcode::pong, as_bytes(ev.data)); !s && s.error().code != "closed")
                                return std::unexpected(s.error());
                        }
                        break;
                    case Event::Kind::pong:
                        break;   // liveness was recorded when the bytes arrived
                    case Event::Kind::text:
                    case Event::Kind::binary:
                        if (!draining && close_sent_at.load() == 0) {
                            Message m;
                            m.kind = ev.kind == Event::Kind::text ? Message::Kind::text : Message::Kind::binary;
                            m.data = std::move(ev.data);
                            return m;
                        }
                        break;   // data after our close frame is discarded (RFC 6455 1.4)
                    case Event::Kind::close: {
                        if (ev.close_code == kCloseNoStatus) {
                            std::scoped_lock lock(write_mu);
                            if (!close_sent && !finished.load()) {
                                // echo an empty close frame
                                close_sent = true;
                                close_sent_at.store(now_ticks());
                                sent_code.store(kCloseNoStatus);
                                std::optional<MaskKey> mask;
                                if (role == Role::client) mask = random_mask();
                                if (auto f = encode_frame(Opcode::close, true, {}, mask); f) (void)stream->write(*f);
                            }
                        } else {
                            send_close_quietly(ev.close_code);
                        }
                        shutdown();
                        Message m;
                        m.kind = Message::Kind::close;
                        m.close_code = ev.close_code;
                        m.data = std::move(ev.data);
                        return m;
                    }
                }
            }
            beg = end = 0;
            if (stop.stop_requested()) {
                send_close_quietly(kCloseGoingAway);
                shutdown();
                return fail("cancelled", "stop requested");
            }
            const auto now = Clock::now();
            const auto sent_at = close_sent_at.load();
            if (sent_at != 0 && now - Clock::time_point(Clock::duration(sent_at)) >= opt.close_timeout) {
                shutdown();
                return Message{Message::Kind::close, {}, kCloseAbnormal};
            }
            if (opt.idle_timeout.count() > 0 && sent_at == 0) {
                if (!ping_outstanding && now - last_rx >= opt.idle_timeout) {
                    if (auto s = send_frame(Opcode::ping, {}); !s && s.error().code != "closed") return std::unexpected(s.error());
                    ping_outstanding = true;
                    ping_at = now;
                } else if (ping_outstanding && now - ping_at >= opt.idle_timeout) {
                    shutdown();
                    return fail("timeout", "the peer did not answer the keep-alive ping");
                }
            }
            auto n = stream->read(std::span<std::byte>(buf));
            if (!n) {
                if (n.error().code == "timeout" && !finished.load()) continue;
                shutdown();
                if (close_sent_at.load() != 0) return Message{Message::Kind::close, {}, kCloseAbnormal};
                return std::unexpected(n.error());
            }
            if (*n == 0) {
                shutdown();
                return Message{Message::Kind::close, {}, kCloseAbnormal};
            }
            end = *n;
            last_rx = Clock::now();
            ping_outstanding = false;
        }
    }
};

namespace {

// Holds Impl::receiving for one receive()/close() drain.
class ReceiverGuard {
public:
    explicit ReceiverGuard(std::atomic<bool>& flag) noexcept : flag_(flag), owned_(!flag.exchange(true, std::memory_order_acq_rel)) {}
    ~ReceiverGuard() {
        if (owned_) flag_.store(false, std::memory_order_release);
    }
    ReceiverGuard(const ReceiverGuard&) = delete;
    ReceiverGuard& operator=(const ReceiverGuard&) = delete;
    [[nodiscard]] bool owned() const noexcept { return owned_; }

private:
    std::atomic<bool>& flag_;
    bool owned_;
};

}   // namespace

Connection::Connection(ByteStream& stream, Role role, Options options, std::string_view initial)
    : impl_(std::make_unique<Impl>(stream, role, options)) {
    impl_->buf.resize(initial.size() > kReadChunk ? initial.size() : kReadChunk);
    const auto in = as_bytes(initial);
    std::ranges::copy(in, impl_->buf.begin());
    impl_->end = in.size();
    stream.set_timeouts(options.poll_interval, options.write_timeout);
}

Connection::Connection(std::unique_ptr<ByteStream> stream, Role role, Options options, std::string_view initial)
    : Connection(*stream, role, options, initial) {
    impl_->owned = std::move(stream);
}

Connection::Connection(Connection&&) noexcept = default;
Connection& Connection::operator=(Connection&& other) noexcept {
    if (this != &other) {
        if (impl_) impl_->shutdown();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

Connection::~Connection() {
    if (impl_) impl_->shutdown();
}

Result<Message> Connection::receive(std::stop_token stop) {
    if (!impl_ || impl_->finished.load()) return fail("closed", "the connection is closed");
    ReceiverGuard guard(impl_->receiving);
    if (!guard.owned()) return fail("busy", "another thread is receiving");
    return impl_->loop(std::move(stop), false);
}

Status Connection::send_text(std::string_view text) {
    if (!valid_utf8(text)) return fail("invalid", "text message is not UTF-8");
    return impl_->send_frame(Opcode::text, as_bytes(text));
}

Status Connection::send_binary(std::span<const std::byte> data) { return impl_->send_frame(Opcode::binary, data); }

Status Connection::ping(std::string_view payload) {
    if (payload.size() > kMaxControlPayload) return fail("invalid", "ping payload longer than 125 bytes");
    return impl_->send_frame(Opcode::ping, as_bytes(payload));
}

Status Connection::close(std::uint16_t code, std::string_view reason) {
    auto payload = close_payload(code, reason);
    if (!payload) return std::unexpected(payload.error());
    if (auto s = impl_->send_frame(Opcode::close, as_bytes(*payload)); !s) {
        if (s.error().code == "closed") return {};
        return s;
    }
    ReceiverGuard guard(impl_->receiving);
    if (guard.owned()) {
        (void)impl_->loop(std::stop_token(), true);
        impl_->shutdown();
    }
    return {};
}

const std::string& Connection::subprotocol() const noexcept { return impl_->subprotocol; }
void Connection::set_subprotocol(std::string protocol) { impl_->subprotocol = std::move(protocol); }
std::uint16_t Connection::sent_close_code() const noexcept { return impl_->sent_code.load(); }

// ---------------------------------------------------------------- client connect

namespace {

struct HeadRead {
    std::string head;
    std::string rest;
};

[[nodiscard]] Result<HeadRead> read_head(ByteStream& stream) {
    std::string data;
    std::array<std::byte, 1024> chunk{};
    while (true) {
        auto n = stream.read(chunk);
        if (!n) return std::unexpected(n.error());
        if (*n == 0) return fail("io", "connection closed during the handshake");
        const std::size_t before = data.size();
        for (std::size_t i = 0; i < *n; ++i) data.push_back(static_cast<char>(chunk[i]));
        const std::size_t from = before >= 3 ? before - 3 : 0;
        const auto at = data.find("\r\n\r\n", from);
        if (at != std::string::npos) {
            if (at + 4 > kMaxResponseHead) return fail("limit", "handshake response too large");
            return HeadRead{data.substr(0, at + 4), data.substr(at + 4)};
        }
        if (data.size() > kMaxResponseHead) return fail("limit", "handshake response too large");
    }
}

[[nodiscard]] Result<std::pair<HeadRead, std::string>> client_handshake(ByteStream& stream, std::string_view url_text,
                                                                         std::span<const Header> headers,
                                                                         std::span<const std::string> subprotocols,
                                                                         const Options& options) {
    auto url = parse_url(url_text);
    if (!url) return std::unexpected(url.error());
    auto hs = build_client_request(*url, headers, subprotocols);
    if (!hs) return std::unexpected(hs.error());
    stream.set_timeouts(options.write_timeout, options.write_timeout);
    if (auto w = stream.write(as_bytes(hs->request)); !w) return std::unexpected(w.error());
    auto head = read_head(stream);
    if (!head) return std::unexpected(head.error());
    auto response = parse_response_head(head->head);
    if (!response) return std::unexpected(response.error());
    auto proto = verify_response(*response, *hs);
    if (!proto) return std::unexpected(proto.error());
    return std::pair{std::move(*head), std::move(*proto)};
}

}   // namespace

Result<Connection> connect(ByteStream& stream, std::string_view url, std::span<const Header> headers,
                           std::span<const std::string> subprotocols, Options options) {
    auto r = client_handshake(stream, url, headers, subprotocols, options);
    if (!r) {
        stream.close();
        return std::unexpected(r.error());
    }
    Connection c(stream, Role::client, options, r->first.rest);
    c.set_subprotocol(std::move(r->second));
    return c;
}

Result<Connection> connect(std::unique_ptr<ByteStream> stream, std::string_view url, std::span<const Header> headers,
                           std::span<const std::string> subprotocols, Options options) {
    if (!stream) return fail("invalid", "no stream");
    auto r = client_handshake(*stream, url, headers, subprotocols, options);
    if (!r) {
        stream->close();
        return std::unexpected(r.error());
    }
    Connection c(std::move(stream), Role::client, options, r->first.rest);
    c.set_subprotocol(std::move(r->second));
    return c;
}

Result<Connection> connect_tcp(std::string_view ip_literal, std::string_view url, std::span<const Header> headers,
                               std::span<const std::string> subprotocols, Options options) {
    auto parsed = parse_url(url);
    if (!parsed) return std::unexpected(parsed.error());
    if (parsed->secure) return fail("invalid", "wss:// needs a TLS stream: use connect() with one");
    auto sock = connect_tcp(ip_literal, parsed->port, options.write_timeout);
    if (!sock) return std::unexpected(sock.error());
    return connect(std::unique_ptr<ByteStream>(std::move(*sock)), url, headers, subprotocols, options);
}

}   // namespace astrala::ws
