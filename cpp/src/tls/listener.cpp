// TLS listener on Network.framework; each accepted connection becomes a blocking astrala::ByteStream.
// Replaces uvicorn's ssl listener (server.py with --ssl-certfile/--ssl-keyfile; TLS settings of
// astrala/tlsredirect.py TLS12_CIPHERS; behaviour tested by tests/integration/test_tls.py).
//
// Threads and queues: one serial dispatch queue for the listener, one per connection. Network.framework calls
// handlers on those queues; they only update state under a mutex and signal condition variables. The application's
// AcceptHandler runs on one dispatcher std::jthread, never on a queue. Blocks registered on framework objects capture
// std::weak_ptr only (no reference cycle through the framework); one-shot completions capture std::shared_ptr.
#include <Network/Network.h>
#include <Security/Security.h>
#include <arpa/inet.h>
#include <netdb.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <exception>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "astrala/tls/tls.hpp"
#include "cf.hpp"
#include "identity_impl.hpp"

namespace astrala::tls {
namespace {

using detail::Dispatch;
using detail::Nw;
using Clock = std::chrono::steady_clock;

constexpr std::array<tls_ciphersuite_t, 9> kCipherSuites{
    // TLS 1.3 (all AEAD)
    tls_ciphersuite_AES_128_GCM_SHA256,
    tls_ciphersuite_AES_256_GCM_SHA384,
    tls_ciphersuite_CHACHA20_POLY1305_SHA256,
    // TLS 1.2: ECDHE with AES-GCM or ChaCha20-Poly1305 only (= "ECDHE+AESGCM:ECDHE+CHACHA20")
    tls_ciphersuite_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    tls_ciphersuite_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
    tls_ciphersuite_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
    tls_ciphersuite_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    tls_ciphersuite_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    tls_ciphersuite_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
};
constexpr const char* kAlpn = "http/1.1";
constexpr std::int64_t kTimerLeewayNs = 50'000'000;
constexpr int kErrSslClosedGraceful = -9805;
constexpr int kErrSslClosedNoNotify = -9816;

std::int64_t ns(std::chrono::milliseconds d) noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
}

// One accepted connection; shared by the listener (until the system reports it cancelled), the stream and the
// one-shot completions in flight.
struct Conn {
    Nw<nw_connection_t> c;
    Dispatch<dispatch_queue_t> q;
    Dispatch<dispatch_source_t> timer;   // handshake deadline; touched only on q (and in the destructor)
    Peer peer;

    std::mutex m;
    std::condition_variable cv;
    // Guarded by m. Invariants: in_pos <= in.size(); in is non-empty only while unread data is buffered
    // (at most kReceiveChunkBytes); at most one receive and one send are in flight.
    bool ready = false;        // handshake completed
    bool finished = false;     // the system reported the connection cancelled; nothing more will arrive
    bool closed = false;       // cancel requested (close(), timeout, listener stop)
    bool eof = false;          // the peer finished sending
    bool failed = false;       // a receive or send failed
    bool recv_pending = false;
    bool send_pending = false;
    std::vector<std::byte> in;
    std::size_t in_pos = 0;
    std::chrono::milliseconds read_timeout{0}, write_timeout{0};

    Conn() = default;
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;
    ~Conn() {
        if (timer) dispatch_source_cancel(timer.get());
    }

    // Requests cancellation (graceful: pending sends are flushed, TLS close_notify is sent). Idempotent.
    void cancel() noexcept {
        {
            std::lock_guard lock(m);
            closed = true;
        }
        cv.notify_all();
        nw_connection_cancel(c.get());
    }

    // On q only.
    void stop_timer() noexcept {
        if (timer) {
            dispatch_source_cancel(timer.get());
            timer.reset();
        }
    }
};

Peer peer_of(nw_connection_t c) {
    Peer p;
    Nw<nw_endpoint_t> ep(nw_connection_copy_endpoint(c));
    if (!ep || nw_endpoint_get_type(ep.get()) != nw_endpoint_type_address) return p;
    const sockaddr* sa = nw_endpoint_get_address(ep.get());
    if (sa == nullptr) return p;
    std::array<char, NI_MAXHOST> host{};
    if (getnameinfo(sa, sa->sa_len, host.data(), static_cast<socklen_t>(host.size()), nullptr, 0, NI_NUMERICHOST) == 0)
        p.address = std::string(host.data(), std::char_traits<char>::length(host.data()));
    p.port = nw_endpoint_get_port(ep.get());
    return p;
}

// The blocking ByteStream over one ready connection.
class TlsStream final : public ByteStream {
public:
    explicit TlsStream(std::shared_ptr<Conn> conn) noexcept : k_(std::move(conn)) {}
    ~TlsStream() override { close(); }

    Result<std::size_t> read(std::span<std::byte> into) override {
        if (into.empty()) return std::size_t{0};
        std::unique_lock lock(k_->m);
        const auto deadline = k_->read_timeout.count() > 0 ? Clock::now() + k_->read_timeout : Clock::time_point::max();
        while (true) {
            if (k_->in_pos < k_->in.size()) {
                const std::size_t n = std::min(into.size(), k_->in.size() - k_->in_pos);
                std::copy_n(k_->in.begin() + static_cast<std::ptrdiff_t>(k_->in_pos), n, into.begin());
                k_->in_pos += n;
                if (k_->in_pos == k_->in.size()) {
                    k_->in.clear();
                    k_->in_pos = 0;
                }
                return n;
            }
            if (k_->eof) return std::size_t{0};
            if (k_->closed || k_->failed || k_->finished) return fail("io", "TLS connection closed.");
            if (!k_->recv_pending) {
                k_->recv_pending = true;
                lock.unlock();
                issue_receive();
                lock.lock();
                continue;
            }
            if (deadline == Clock::time_point::max()) {
                k_->cv.wait(lock);
            } else if (k_->cv.wait_until(lock, deadline) == std::cv_status::timeout) {
                if (k_->in_pos < k_->in.size() || k_->eof) continue;
                return fail("timeout", "TLS read timed out.");
            }
        }
    }

    Status write(std::span<const std::byte> data) override {
        while (!data.empty()) {
            const auto piece = data.first(std::min(data.size(), kSendChunkBytes));
            std::unique_lock lock(k_->m);
            if (k_->closed || k_->failed || k_->finished) return fail("io", "TLS connection closed.");
            const auto deadline = k_->write_timeout.count() > 0 ? Clock::now() + k_->write_timeout : Clock::time_point::max();
            k_->send_pending = true;
            lock.unlock();
            dispatch_data_t dd = dispatch_data_create(piece.data(), piece.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);   // copies
            Dispatch<dispatch_data_t> owner(dd);
            std::shared_ptr<Conn> k = k_;
            nw_connection_send(k_->c.get(), dd, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, false, ^(nw_error_t error) {
                {
                    std::lock_guard g(k->m);
                    k->send_pending = false;
                    if (error != nullptr) k->failed = true;
                }
                k->cv.notify_all();
            });
            owner.reset();
            lock.lock();
            while (k_->send_pending && !k_->closed && !k_->finished) {
                if (deadline == Clock::time_point::max()) {
                    k_->cv.wait(lock);
                } else if (k_->cv.wait_until(lock, deadline) == std::cv_status::timeout && k_->send_pending) {
                    lock.unlock();
                    k_->cancel();   // a half-sent record cannot be resumed
                    return fail("timeout", "TLS write timed out.");
                }
            }
            if (k_->send_pending || k_->failed) return fail("io", "TLS connection closed.");
            data = data.subspan(piece.size());
        }
        return {};
    }

    void close() noexcept override { k_->cancel(); }

    void set_timeouts(std::chrono::milliseconds read, std::chrono::milliseconds write) noexcept override {
        std::lock_guard lock(k_->m);
        k_->read_timeout = read;
        k_->write_timeout = write;
    }

private:
    void issue_receive() {
        std::shared_ptr<Conn> k = k_;
        nw_connection_receive(k_->c.get(), 1, static_cast<std::uint32_t>(kReceiveChunkBytes),
                              ^(dispatch_data_t content, nw_content_context_t context, bool is_complete, nw_error_t error) {
            {
                std::lock_guard g(k->m);
                k->recv_pending = false;
                if (content != nullptr) {
                    dispatch_data_apply(content, ^bool(dispatch_data_t, size_t, const void* buffer, size_t size) {
                        const auto* p = static_cast<const std::byte*>(buffer);
                        k->in.insert(k->in.end(), p, p + size);
                        return true;
                    });
                }
                if (error != nullptr) {
                    const int code = nw_error_get_error_code(error);
                    const bool clean_tls_end = nw_error_get_error_domain(error) == nw_error_domain_tls &&
                                               (code == kErrSslClosedNoNotify || code == kErrSslClosedGraceful);
                    if (clean_tls_end) k->eof = true;
                    else k->failed = true;
                } else if (is_complete && (context == nullptr || nw_content_context_get_is_final(context))) {
                    k->eof = true;
                }
            }
            k->cv.notify_all();
        });
    }

    std::shared_ptr<Conn> k_;
};

bool numeric_host(const std::string& host) noexcept {
    std::array<unsigned char, 16> buf{};
    return inet_pton(AF_INET, host.c_str(), buf.data()) == 1 || inet_pton(AF_INET6, host.c_str(), buf.data()) == 1;
}

}   // namespace

struct Listener::Impl : std::enable_shared_from_this<Listener::Impl> {
    std::shared_ptr<const Identity> identity;
    ListenerOptions options;
    AcceptHandler on_accept;
    Nw<nw_listener_t> listener;
    Dispatch<dispatch_queue_t> q;

    mutable std::mutex m;
    std::condition_variable_any cv;
    // Guarded by m. Invariant: every connection the system has handed us and not yet reported cancelled is in
    // `conns`; `ready` holds connections whose handshake completed and which were not yet given to on_accept.
    nw_listener_state_t state = nw_listener_state_invalid;
    int error_code = 0;
    std::uint16_t port = 0;
    bool stopping = false;
    std::unordered_set<std::shared_ptr<Conn>> conns;
    std::deque<std::shared_ptr<Conn>> ready;

    std::jthread dispatcher;
    std::once_flag stop_once;

    void on_listener_state(nw_listener_state_t s, nw_error_t error) {
        {
            std::lock_guard lock(m);
            state = s;
            if (error != nullptr) error_code = nw_error_get_error_code(error);
        }
        cv.notify_all();
        if (s == nw_listener_state_failed || s == nw_listener_state_waiting) nw_listener_cancel(listener.get());
    }

    void on_new_connection(nw_connection_t c) {
        auto conn = std::make_shared<Conn>();
        {
            std::lock_guard lock(m);
            if (stopping || conns.size() >= options.max_connections) {
                nw_connection_set_queue(c, q.get());
                nw_connection_cancel(c);
                return;
            }
            conns.insert(conn);
        }
        conn->c = Nw<nw_connection_t>(static_cast<nw_connection_t>(nw_retain(c)));
        conn->q = Dispatch<dispatch_queue_t>(dispatch_queue_create("astrala.tls.connection", DISPATCH_QUEUE_SERIAL));
        conn->peer = peer_of(c);
        std::weak_ptr<Conn> wc = conn;
        std::weak_ptr<Impl> wl = weak_from_this();
        nw_connection_set_queue(c, conn->q.get());
        nw_connection_set_state_changed_handler(c, ^(nw_connection_state_t s, nw_error_t) {
            if (auto k = wc.lock()) {
                if (auto l = wl.lock()) l->on_connection_state(k, s);
                else if (s != nw_connection_state_cancelled) k->cancel();
            }
        });
        conn->timer = Dispatch<dispatch_source_t>(dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, conn->q.get()));
        dispatch_source_set_timer(conn->timer.get(), dispatch_time(DISPATCH_TIME_NOW, ns(options.handshake_timeout)),
                                  DISPATCH_TIME_FOREVER, static_cast<std::uint64_t>(kTimerLeewayNs));
        dispatch_source_set_event_handler(conn->timer.get(), ^{
            if (auto k = wc.lock()) {
                bool handshaking = false;
                {
                    std::lock_guard g(k->m);
                    handshaking = !k->ready;
                }
                if (handshaking) k->cancel();
                k->stop_timer();
            }
        });
        dispatch_resume(conn->timer.get());
        nw_connection_start(c);
    }

    // On the connection's queue.
    void on_connection_state(const std::shared_ptr<Conn>& k, nw_connection_state_t s) {
        switch (s) {
        case nw_connection_state_ready: {
            k->stop_timer();
            {
                std::lock_guard g(k->m);
                if (k->closed) return;
                k->ready = true;
            }
            bool refuse = false;
            {
                std::lock_guard lock(m);
                if (stopping) refuse = true;
                else ready.push_back(k);
            }
            if (refuse) k->cancel();
            else cv.notify_all();
            return;
        }
        case nw_connection_state_waiting:
        case nw_connection_state_failed:
            k->cancel();
            return;
        case nw_connection_state_cancelled: {
            k->stop_timer();
            {
                std::lock_guard g(k->m);
                k->finished = true;
                k->closed = true;
            }
            k->cv.notify_all();
            {
                std::lock_guard lock(m);
                conns.erase(k);
            }
            cv.notify_all();
            return;
        }
        default:
            return;
        }
    }

    void dispatch_loop(const std::stop_token& st) {
        while (true) {
            std::shared_ptr<Conn> k;
            {
                std::unique_lock lock(m);
                if (!cv.wait(lock, st, [&] { return !ready.empty(); })) return;
                k = std::move(ready.front());
                ready.pop_front();
            }
            const Peer peer = k->peer;
            auto stream = std::make_unique<TlsStream>(k);
            try {
                on_accept(std::move(stream), peer);
            } catch (...) {
                k->cancel();
            }
        }
    }

    void stop() noexcept {
        std::call_once(stop_once, [this] {
            {
                std::lock_guard lock(m);
                stopping = true;
            }
            if (listener) {
                nw_listener_cancel(listener.get());
                std::unique_lock lock(m);
                cv.wait_for(lock, kStopTimeout, [&] { return state == nw_listener_state_cancelled; });
            }
            std::vector<std::shared_ptr<Conn>> live;
            {
                std::lock_guard lock(m);
                live.assign(conns.begin(), conns.end());
            }
            for (const auto& k : live) k->cancel();
            live.clear();
            {
                std::unique_lock lock(m);
                cv.wait_for(lock, kStopTimeout, [&] { return conns.empty(); });
            }
            if (dispatcher.joinable()) {
                dispatcher.request_stop();
                dispatcher.join();
            }
            {
                std::lock_guard lock(m);
                ready.clear();
            }
            if (q) dispatch_sync(q.get(), ^{});   // the listener queue has run every handler it had
        });
    }
};

Listener::Listener(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Listener::~Listener() { stop(); }
void Listener::stop() noexcept { impl_->stop(); }
std::uint16_t Listener::port() const noexcept { return impl_->port; }
std::size_t Listener::open_connections() const {
    std::lock_guard lock(impl_->m);
    return impl_->conns.size();
}

Result<std::unique_ptr<Listener>> Listener::start(std::shared_ptr<const Identity> identity, ListenerOptions options,
                                                  AcceptHandler on_accept) {
    if (!identity) return fail("invalid", "No TLS identity.");
    if (!on_accept) return fail("invalid", "No connection handler.");
    if (!numeric_host(options.host)) return fail("invalid", std::format("The TLS listener host must be a numeric address: {}", options.host));
    if (options.max_connections == 0) return fail("invalid", "max_connections must be at least 1.");

    auto impl = std::make_shared<Impl>();
    impl->identity = std::move(identity);
    impl->options = std::move(options);
    impl->on_accept = std::move(on_accept);
    impl->q = Dispatch<dispatch_queue_t>(dispatch_queue_create("astrala.tls.listener", DISPATCH_QUEUE_SERIAL));

    std::shared_ptr<const Identity> id = impl->identity;
    Nw<nw_parameters_t> params(nw_parameters_create_secure_tcp(
        ^(nw_protocol_options_t tls_options) {
            sec_protocol_options_t so = nw_tls_copy_sec_protocol_options(tls_options);
            sec_protocol_options_set_local_identity(so, id->impl().identity.get());
            sec_protocol_options_set_min_tls_protocol_version(so, tls_protocol_version_TLSv12);
            sec_protocol_options_set_max_tls_protocol_version(so, tls_protocol_version_TLSv13);
            for (const auto suite : kCipherSuites) sec_protocol_options_append_tls_ciphersuite(so, suite);
            sec_protocol_options_set_peer_authentication_required(so, false);
            sec_protocol_options_add_tls_application_protocol(so, kAlpn);
            sec_release(so);
        },
        NW_PARAMETERS_DEFAULT_CONFIGURATION));
    if (!params) return fail("io", "Cannot create TLS parameters.");
    nw_parameters_set_reuse_local_address(params.get(), true);
    const std::string port_text = std::to_string(impl->options.port);
    Nw<nw_endpoint_t> ep(nw_endpoint_create_host(impl->options.host.c_str(), port_text.c_str()));
    if (!ep) return fail("invalid", "Invalid listen address.");
    nw_parameters_set_local_endpoint(params.get(), ep.get());
    impl->listener = Nw<nw_listener_t>(nw_listener_create(params.get()));
    if (!impl->listener) return fail("io", std::format("Cannot listen on {} port {}.", impl->options.host, impl->options.port));

    std::weak_ptr<Impl> wl = impl;
    dispatch_queue_t q = impl->q.get();
    nw_listener_set_queue(impl->listener.get(), q);
    nw_listener_set_state_changed_handler(impl->listener.get(), ^(nw_listener_state_t s, nw_error_t error) {
        if (auto l = wl.lock()) l->on_listener_state(s, error);
    });
    nw_listener_set_new_connection_handler(impl->listener.get(), ^(nw_connection_t c) {
        if (auto l = wl.lock()) {
            l->on_new_connection(c);
        } else {
            nw_connection_set_queue(c, q);
            nw_connection_cancel(c);
        }
    });
    nw_listener_start(impl->listener.get());
    {
        std::unique_lock lock(impl->m);
        const bool settled = impl->cv.wait_for(lock, kStartTimeout, [&] {
            return impl->state == nw_listener_state_ready || impl->state == nw_listener_state_failed ||
                   impl->state == nw_listener_state_waiting || impl->state == nw_listener_state_cancelled;
        });
        if (!settled || impl->state != nw_listener_state_ready) {
            const int code = impl->error_code;
            lock.unlock();
            impl->stop();
            return fail("io", std::format("Cannot listen on {} port {}: {}", impl->options.host, impl->options.port,
                                          code != 0 ? std::string(std::strerror(code)) : std::string("not ready")));
        }
    }
    impl->port = nw_listener_get_port(impl->listener.get());
    Impl* raw = impl.get();
    impl->dispatcher = std::jthread([raw](std::stop_token st) { raw->dispatch_loop(st); });
    return std::make_unique<Listener>(std::move(impl));
}

}   // namespace astrala::tls
