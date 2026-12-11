// TLS listener on OpenSSL 3 over POSIX sockets (the Linux counterpart of listener.cpp, Network.framework); each
// accepted connection becomes a blocking astrala::ByteStream. Same TLS settings, limits and stream semantics:
// TLS 1.2..1.3, the TLS 1.3 AEAD suites plus ECDHE with AES-GCM / ChaCha20-Poly1305 for TLS 1.2, no client
// certificates, ALPN "http/1.1" only, no renegotiation; a handshake that has not completed within handshake_timeout is
// cancelled; above max_connections a new connection is closed at once.
//
// Threads: one accept thread (poll on the listening socket and a wake pipe), one short-lived thread per handshake, and
// the dispatcher std::jthread that runs the AcceptHandler. Every SSL call is non-blocking and made under the
// connection's ssl mutex; waiting happens in poll() outside it, so a reader and a writer can block at the same time.
// Closing a connection shuts the socket down, which wakes every poll on it. The socket stays open (no descriptor
// reuse) until the last owner of the connection is gone. Socket I/O goes through a small BIO that sends with
// MSG_NOSIGNAL, so a peer that has gone never raises SIGPIPE.
#include "netsock.hpp"   // cpp/src/http: POSIX sockets / Winsock

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "astrala/tls/tls.hpp"
#include "identity_impl_openssl.hpp"
#include "ossl.hpp"

namespace astrala::tls {
namespace {

using detail::SslCtxPtr;
using detail::SslPtr;
using Clock = std::chrono::steady_clock;

// TLS 1.3 (all AEAD) and TLS 1.2: ECDHE with AES-GCM or ChaCha20-Poly1305 only (= "ECDHE+AESGCM:ECDHE+CHACHA20").
constexpr const char* kTls13Suites = "TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256";
constexpr const char* kTls12Ciphers =
    "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-ECDSA-CHACHA20-POLY1305:"
    "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384:ECDHE-RSA-CHACHA20-POLY1305";
constexpr std::string_view kAlpn = "http/1.1";
constexpr int kBacklog = 128;

// --------------------------------------------------------------------------------------------- socket BIO
struct SockIo {
    netsock::sock_t fd = netsock::kNoSock;
    bool eof = false;
};

int bio_write(BIO* b, const char* data, std::size_t len, std::size_t* written) {
    auto* io = static_cast<SockIo*>(BIO_get_data(b));
    BIO_clear_retry_flags(b);
    while (true) {
        const auto n = netsock::send_some(io->fd, data, len);   // MSG_NOSIGNAL on Linux
        if (n >= 0) {
            *written = static_cast<std::size_t>(n);
            return 1;
        }
        const int e = netsock::err();
        if (e == EINTR) continue;
        if (netsock::would_block(e)) BIO_set_retry_write(b);
        return 0;
    }
}

int bio_read(BIO* b, char* data, std::size_t len, std::size_t* got) {
    auto* io = static_cast<SockIo*>(BIO_get_data(b));
    BIO_clear_retry_flags(b);
    while (true) {
        const auto n = netsock::recv_some(io->fd, data, len);
        if (n > 0) {
            *got = static_cast<std::size_t>(n);
            return 1;
        }
        if (n == 0) {
            io->eof = true;
            return 0;
        }
        const int e = netsock::err();
        if (e == EINTR) continue;
        if (netsock::would_block(e)) BIO_set_retry_read(b);
        return 0;
    }
}

long bio_ctrl(BIO* b, int cmd, long /*num*/, void* /*ptr*/) {
    switch (cmd) {
    case BIO_CTRL_FLUSH: return 1;
    case BIO_CTRL_EOF: return static_cast<SockIo*>(BIO_get_data(b))->eof ? 1 : 0;
    default: return 0;
    }
}

int bio_create(BIO* b) {
    BIO_set_init(b, 1);
    return 1;
}

BIO_METHOD* sock_method() {
    static BIO_METHOD* const method = [] {
        BIO_METHOD* m = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "astrala socket");
        if (m != nullptr) {
            BIO_meth_set_write_ex(m, bio_write);
            BIO_meth_set_read_ex(m, bio_read);
            BIO_meth_set_ctrl(m, bio_ctrl);
            BIO_meth_set_create(m, bio_create);
        }
        return m;
    }();
    return method;
}

// --------------------------------------------------------------------------------------------- helpers
using netsock::set_int_opt;

enum class Wait { ready, timeout, error };

// Waits for `events` on fd until `deadline` (max() = forever). POLLHUP/POLLERR count as ready: the next SSL call
// reports what happened. `closed` (the connection was cancelled) also counts as ready. On Windows the wait is sliced
// (100 ms) and `closed` checked between slices: whether shutdown() wakes a WSAPoll in another thread is not
// something to rely on there.
Wait wait_fd(netsock::sock_t fd, short events, Clock::time_point deadline, const std::atomic<bool>* closed = nullptr) {
    while (true) {
        if (closed != nullptr && closed->load()) return Wait::ready;
        int ms = -1;
        if (deadline != Clock::time_point::max()) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0) return Wait::timeout;
            ms = static_cast<int>(std::min<long long>(left, 60'000));
        }
#if ASTRALA_WINDOWS
        if (closed != nullptr && (ms < 0 || ms > 100)) ms = 100;
#endif
        pollfd p{fd, events, 0};
        const int rc = netsock::poll(&p, 1, ms);
        if (rc > 0) return Wait::ready;
        if (rc == 0) {
            if (deadline == Clock::time_point::max()) continue;
            if (Clock::now() >= deadline) return Wait::timeout;
            continue;
        }
        if (netsock::err() == EINTR) continue;
        return Wait::error;
    }
}

bool numeric_host(const std::string& host) noexcept {
    if (!netsock::startup()) return false;
    std::array<unsigned char, 16> buf{};
    return inet_pton(AF_INET, host.c_str(), buf.data()) == 1 || inet_pton(AF_INET6, host.c_str(), buf.data()) == 1;
}

Peer peer_of(const sockaddr_storage& addr) {
    const std::size_t len = addr.ss_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
    Peer p;
    std::array<char, NI_MAXHOST> host{};
    // C API boundary: getnameinfo takes the sockaddr* of the storage accept() filled.
    if (::getnameinfo(reinterpret_cast<const sockaddr*>(&addr), static_cast<netsock::socklen_type>(len), host.data(),
                      static_cast<netsock::socklen_type>(host.size()),
                      nullptr, 0, NI_NUMERICHOST) == 0)
        p.address = std::string(host.data(), ::strnlen(host.data(), host.size()));
    if (addr.ss_family == AF_INET) p.port = ntohs(reinterpret_cast<const sockaddr_in*>(&addr)->sin_port);      // family checked
    if (addr.ss_family == AF_INET6) p.port = ntohs(reinterpret_cast<const sockaddr_in6*>(&addr)->sin6_port);   // family checked
    return p;
}

int select_alpn(SSL* /*ssl*/, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned int inlen,
                void* /*arg*/) {
    unsigned int i = 0;
    while (i < inlen) {
        const unsigned int n = in[i];
        if (i + 1 + n > inlen) break;
        if (n == kAlpn.size() && std::memcmp(in + i + 1, kAlpn.data(), n) == 0) {
            *out = in + i + 1;
            *outlen = static_cast<unsigned char>(n);
            return SSL_TLSEXT_ERR_OK;
        }
        i += 1 + n;
    }
    return SSL_TLSEXT_ERR_NOACK;
}

// One accepted connection; shared by the listener (until it is closed), the handshake thread and the stream.
struct Conn {
    SockIo io;
    SslPtr ssl;
    Peer peer;
    std::weak_ptr<Listener::Impl> owner;

    std::mutex ssl_m;   // every SSL_* call on `ssl` is made under it (non-blocking calls only)
    // Guarded by ssl_m.
    bool fatal = false;   // a fatal TLS error happened: no close_notify may be sent
    bool eof = false;     // the peer finished sending
    std::atomic<bool> closed{false};
    std::atomic<std::int64_t> read_timeout_ms{0}, write_timeout_ms{0};
    std::once_flag cancel_once;

    Conn() = default;
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;
    ~Conn() {
        ssl.reset();
        if (io.fd != netsock::kNoSock) (void)netsock::close_socket(io.fd);
    }

    // Graceful close (close_notify when the handshake completed and no fatal error happened), then the socket is shut
    // down in both directions, which wakes every poll on it. Removes the connection from its listener. Idempotent.
    void cancel() noexcept;
};

Clock::time_point deadline_after(std::int64_t ms) noexcept {
    return ms > 0 ? Clock::now() + std::chrono::milliseconds(ms) : Clock::time_point::max();
}

// The blocking ByteStream over one connection whose handshake completed.
class TlsStream final : public ByteStream {
public:
    explicit TlsStream(std::shared_ptr<Conn> conn) noexcept : k_(std::move(conn)) {}
    ~TlsStream() override { close(); }

    Result<std::size_t> read(std::span<std::byte> into) override {
        if (into.empty()) return std::size_t{0};
        const auto deadline = deadline_after(k_->read_timeout_ms.load());
        while (true) {
            short want = POLLIN;
            {
                std::lock_guard lock(k_->ssl_m);
                if (k_->closed.load()) return fail("io", "TLS connection closed.");
                if (k_->eof) return std::size_t{0};
                std::size_t n = 0;
                const int r = SSL_read_ex(k_->ssl.get(), into.data(), into.size(), &n);
                if (r == 1) return n;
                const int e = SSL_get_error(k_->ssl.get(), r);
                if (e == SSL_ERROR_ZERO_RETURN) {
                    k_->eof = true;
                    return std::size_t{0};
                }
                if (e == SSL_ERROR_WANT_WRITE) {
                    want = POLLOUT;
                } else if (e != SSL_ERROR_WANT_READ) {
                    k_->fatal = true;
                    ERR_clear_error();
                    return fail("io", "TLS connection closed.");
                }
            }
            if (wait_fd(k_->io.fd, want, deadline, &k_->closed) == Wait::timeout) return fail("timeout", "TLS read timed out.");
        }
    }

    Status write(std::span<const std::byte> data) override {
        while (!data.empty()) {
            auto piece = data.first(std::min(data.size(), kSendChunkBytes));
            const auto deadline = deadline_after(k_->write_timeout_ms.load());
            while (!piece.empty()) {
                short want = POLLOUT;
                {
                    std::lock_guard lock(k_->ssl_m);
                    if (k_->closed.load() || k_->fatal) return fail("io", "TLS connection closed.");
                    std::size_t n = 0;
                    const int r = SSL_write_ex(k_->ssl.get(), piece.data(), piece.size(), &n);
                    if (r == 1) {
                        piece = piece.subspan(n);
                        data = data.subspan(n);
                        continue;
                    }
                    const int e = SSL_get_error(k_->ssl.get(), r);
                    if (e == SSL_ERROR_WANT_READ) {
                        want = POLLIN;
                    } else if (e != SSL_ERROR_WANT_WRITE) {
                        k_->fatal = true;
                        ERR_clear_error();
                        return fail("io", "TLS connection closed.");
                    }
                }
                if (wait_fd(k_->io.fd, want, deadline, &k_->closed) == Wait::timeout) {
                    k_->cancel();   // a half-sent record cannot be resumed
                    return fail("timeout", "TLS write timed out.");
                }
            }
        }
        return {};
    }

    void close() noexcept override { k_->cancel(); }

    void set_timeouts(std::chrono::milliseconds read, std::chrono::milliseconds write) noexcept override {
        k_->read_timeout_ms = read.count();
        k_->write_timeout_ms = write.count();
    }

private:
    std::shared_ptr<Conn> k_;
};

}   // namespace

struct Listener::Impl : std::enable_shared_from_this<Listener::Impl> {
    std::shared_ptr<const Identity> identity;
    ListenerOptions options;
    AcceptHandler on_accept;
    SslCtxPtr ctx;
    netsock::Sock listen_sock;
    netsock::WakePair wake;   // accept thread wake pipe

    mutable std::mutex m;
    std::condition_variable_any cv;
    // Guarded by m. Invariant: every accepted connection not yet closed is in `conns`; `ready` holds connections
    // whose handshake completed and which were not yet given to on_accept.
    std::uint16_t port = 0;
    bool stopping = false;
    std::size_t handshakers = 0;   // handshake threads still running
    std::unordered_set<std::shared_ptr<Conn>> conns;
    std::deque<std::shared_ptr<Conn>> ready;

    std::jthread acceptor;
    std::jthread dispatcher;
    std::once_flag stop_once;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    ~Impl() = default;

    void forget(const Conn* k) {
        {
            std::lock_guard lock(m);
            std::erase_if(conns, [k](const std::shared_ptr<Conn>& c) { return c.get() == k; });
        }
        cv.notify_all();
    }

    void accept_loop(const std::stop_token& st) {
        while (!st.stop_requested()) {
            std::array<pollfd, 2> p{pollfd{listen_sock.get(), POLLIN, 0}, pollfd{wake.r.get(), POLLIN, 0}};
            const int rc = netsock::poll(p.data(), p.size(), -1);
            if (rc < 0 && netsock::err() != EINTR) return;
            if (p[1].revents != 0) return;
            if (rc <= 0 || p[0].revents == 0) continue;
            sockaddr_storage addr{};
            netsock::Sock fd = netsock::accept_socket(listen_sock.get(), addr);   // not inherited, non-blocking
            if (!fd.valid()) {
                const int e = netsock::err();
                if (e == EMFILE || e == ENFILE || e == ENOBUFS || e == ENOMEM) {
                    pollfd w{wake.r.get(), POLLIN, 0};
                    (void)netsock::poll(&w, 1, 100);
                }
                continue;
            }
            on_new_connection(std::move(fd), addr);
        }
    }

    void on_new_connection(netsock::Sock fd, const sockaddr_storage& addr) {
        set_int_opt(fd.get(), IPPROTO_TCP, TCP_NODELAY, 1);
        auto conn = std::make_shared<Conn>();
        conn->io.fd = fd.release();
        {
            std::lock_guard lock(m);
            if (stopping || conns.size() >= options.max_connections) {
                return;   // the Conn closes the socket at once
            }
            conns.insert(conn);
        }
        conn->owner = weak_from_this();
        conn->peer = peer_of(addr);
        conn->ssl = SslPtr(SSL_new(ctx.get()));
        BIO* bio = conn->ssl ? BIO_new(sock_method()) : nullptr;
        if (bio == nullptr) {
            ERR_clear_error();
            conn->cancel();
            return;
        }
        BIO_set_data(bio, &conn->io);
        SSL_set_bio(conn->ssl.get(), bio, bio);
        SSL_set_accept_state(conn->ssl.get());
        {
            std::lock_guard lock(m);
            ++handshakers;
        }
        try {
            std::thread([self = shared_from_this(), conn] { self->handshake(conn); }).detach();
        } catch (...) {
            {
                std::lock_guard lock(m);
                --handshakers;
            }
            conn->cancel();
        }
    }

    // On the connection's own thread.
    void handshake(const std::shared_ptr<Conn>& k) {
        const auto deadline = Clock::now() + options.handshake_timeout;
        bool ok = false;
        while (true) {
            short want = POLLIN;
            {
                std::lock_guard g(k->ssl_m);
                if (k->closed.load()) break;
                const int r = SSL_accept(k->ssl.get());
                if (r == 1) {
                    ok = true;
                    break;
                }
                const int e = SSL_get_error(k->ssl.get(), r);
                if (e == SSL_ERROR_WANT_WRITE) {
                    want = POLLOUT;
                } else if (e != SSL_ERROR_WANT_READ) {
                    k->fatal = true;
                    ERR_clear_error();
                    break;
                }
            }
            if (wait_fd(k->io.fd, want, deadline, &k->closed) != Wait::ready) break;   // handshake timeout
        }
        bool refuse = !ok;
        if (ok) {
            std::lock_guard lock(m);
            if (stopping || k->closed.load()) refuse = true;
            else ready.push_back(k);
        }
        if (refuse) k->cancel();
        {
            std::lock_guard lock(m);
            --handshakers;
        }
        cv.notify_all();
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
            if (wake.w.valid()) wake.signal();
            if (acceptor.joinable()) {
                acceptor.request_stop();
                acceptor.join();
            }
            listen_sock.reset();
            std::vector<std::shared_ptr<Conn>> live;
            {
                std::lock_guard lock(m);
                live.assign(conns.begin(), conns.end());
            }
            for (const auto& k : live) k->cancel();
            live.clear();
            {
                std::unique_lock lock(m);
                cv.wait_for(lock, kStopTimeout, [&] { return conns.empty() && handshakers == 0; });
            }
            if (dispatcher.joinable()) {
                dispatcher.request_stop();
                dispatcher.join();
            }
            std::deque<std::shared_ptr<Conn>> left;
            {
                std::lock_guard lock(m);
                left.swap(ready);
            }
            for (const auto& k : left) k->cancel();
        });
    }
};

namespace {

void Conn::cancel() noexcept {
    std::call_once(cancel_once, [this] {
        {
            std::lock_guard g(ssl_m);
            closed = true;
            if (ssl && !fatal && SSL_is_init_finished(ssl.get()) == 1) {
                (void)SSL_shutdown(ssl.get());   // close_notify, best effort (non-blocking)
                ERR_clear_error();
            }
        }
        if (io.fd != netsock::kNoSock) (void)netsock::shutdown(io.fd, netsock::shut_rdwr);
        if (auto l = owner.lock()) l->forget(this);
    });
}

}   // namespace

Listener::Listener(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Listener::~Listener() { stop(); }
void Listener::stop() noexcept { impl_->stop(); }
std::uint16_t Listener::port() const noexcept { return impl_->port; }
std::size_t Listener::open_connections() const {
    std::lock_guard lock(impl_->m);
    return impl_->conns.size();
}

namespace {

Result<SslCtxPtr> make_context(const Identity& id) {
    SslCtxPtr ctx(SSL_CTX_new(TLS_server_method()));
    if (!ctx) return fail("io", std::format("Cannot create the TLS context ({}).", detail::ossl_error_text()));
    SSL_CTX* c = ctx.get();
    const auto& impl = id.impl();
    bool ok = SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION) == 1 && SSL_CTX_set_max_proto_version(c, TLS1_3_VERSION) == 1 &&
              SSL_CTX_set_ciphersuites(c, kTls13Suites) == 1 && SSL_CTX_set_cipher_list(c, kTls12Ciphers) == 1;
    SSL_CTX_set_options(c, SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION | SSL_OP_IGNORE_UNEXPECTED_EOF |
                               SSL_OP_CIPHER_SERVER_PREFERENCE);
    SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_RELEASE_BUFFERS);
    SSL_CTX_set_verify(c, SSL_VERIFY_NONE, nullptr);
    SSL_CTX_set_alpn_select_cb(c, select_alpn, nullptr);
    ok = ok && SSL_CTX_use_certificate(c, impl.leaf.get()) == 1 && SSL_CTX_use_PrivateKey(c, impl.key.get()) == 1;
    for (const auto& x : impl.chain) ok = ok && SSL_CTX_add1_chain_cert(c, x.get()) == 1;
    ok = ok && SSL_CTX_check_private_key(c) == 1;
    if (!ok) return fail("io", std::format("Cannot configure TLS ({}).", detail::ossl_error_text()));
    return ctx;
}

}   // namespace

Result<std::unique_ptr<Listener>> Listener::start(std::shared_ptr<const Identity> identity, ListenerOptions options,
                                                  AcceptHandler on_accept) {
    if (!identity) return fail("invalid", "No TLS identity.");
    if (!on_accept) return fail("invalid", "No connection handler.");
    if (!numeric_host(options.host)) return fail("invalid", std::format("The TLS listener host must be a numeric address: {}", options.host));
    if (options.max_connections == 0) return fail("invalid", "max_connections must be at least 1.");
    if (sock_method() == nullptr) return fail("io", "Cannot create the TLS socket layer.");

    auto impl = std::make_shared<Impl>();
    impl->identity = std::move(identity);
    impl->options = std::move(options);
    impl->on_accept = std::move(on_accept);
    auto ctx = make_context(*impl->identity);
    if (!ctx) return std::unexpected(ctx.error());
    impl->ctx = std::move(*ctx);

    const auto& host = impl->options.host;
    const auto port_number = impl->options.port;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV | AI_PASSIVE;
    addrinfo* res = nullptr;
    const std::string port_text = std::to_string(port_number);
    if (::getaddrinfo(host.c_str(), port_text.c_str(), &hints, &res) != 0 || res == nullptr)
        return fail("invalid", "Invalid listen address.");
    struct Free {
        void operator()(addrinfo* a) const noexcept { ::freeaddrinfo(a); }
    };
    const std::unique_ptr<addrinfo, Free> guard(res);
    impl->listen_sock = netsock::open_socket(res->ai_family, res->ai_socktype, res->ai_protocol);   // not inherited, non-blocking
    if (!impl->listen_sock.valid()) return fail("io", std::format("Cannot listen on {} port {}.", host, port_number));
    const netsock::sock_t lfd = impl->listen_sock.get();
    netsock::exclusive_bind(lfd);   // POSIX SO_REUSEADDR; Windows SO_EXCLUSIVEADDRUSE (a busy port stays refused)
    if (res->ai_family == AF_INET6) set_int_opt(lfd, IPPROTO_IPV6, IPV6_V6ONLY, 1);
    if (netsock::bind_to(lfd, res->ai_addr, res->ai_addrlen) != 0 || ::listen(lfd, kBacklog) != 0) {
        const int code = netsock::err();
        return fail("io", std::format("Cannot listen on {} port {}: {}", host, port_number, netsock::error_text(code)));
    }
    sockaddr_storage bound{};
    if (netsock::local_address(lfd, bound)) impl->port = netsock::port_of(bound);
    if (!netsock::make_wake_pair(impl->wake)) return fail("io", "Cannot create the listener's wake pipe.");

    Impl* raw = impl.get();
    try {
        impl->dispatcher = std::jthread([raw](std::stop_token st) { raw->dispatch_loop(st); });
        impl->acceptor = std::jthread([raw](std::stop_token st) { raw->accept_loop(st); });
    } catch (...) {
        impl->stop();
        return fail("io", "Cannot start the TLS listener threads.");
    }
    return std::make_unique<Listener>(std::move(impl));
}

}   // namespace astrala::tls
