// Built-in HTTPS: a server identity built from PEM files in memory only, and a TLS listener (Network.framework on
// macOS, OpenSSL 3 over POSIX sockets elsewhere) whose accepted connections are blocking astrala::ByteStream objects
// (hand them to http::Server::serve_stream). The keychain rule below is about the macOS build; the OpenSSL build keeps
// the identity in OpenSSL objects in memory only and writes nothing anywhere.
//
// Keychain rule (owner): nothing in any keychain is created, modified or read. The identity is made with
// SecCertificateCreateWithData + SecKeyCreateWithData + SecIdentityCreate (all in-memory objects) and wrapped with
// sec_identity_create_with_certificates; no SecKeychain*/SecItem*/SecIdentityCreateWithCertificate call exists in
// this library (a test checks the binary's undefined symbols).
//
// TLS settings: TLS 1.2 minimum, TLS 1.3 maximum; cipher suites exactly the TLS 1.3 AEAD suites plus, for TLS 1.2,
// ECDHE-ECDSA/RSA with AES-128/256-GCM and ChaCha20-Poly1305; no client certificates; ALPN "http/1.1" only.
// This file is pure C++ (Network.framework stays in listener.cpp).
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/base/stream.hpp"
#include "astrala/tls/pem.hpp"

namespace astrala::tls {

inline constexpr std::chrono::milliseconds kDefaultHandshakeTimeout{10'000};   // a stalled handshake is cancelled
inline constexpr std::size_t kDefaultMaxConnections = 1024;    // handshaking + handed-out connections
inline constexpr std::size_t kReceiveChunkBytes = 64 * 1024;   // per stream: at most this much inbound data buffered
inline constexpr std::size_t kSendChunkBytes = 256 * 1024;     // per stream: at most this much outbound data in flight
inline constexpr std::chrono::milliseconds kStartTimeout{5'000};    // Listener::start waits this long for the bind
inline constexpr std::chrono::milliseconds kStopTimeout{10'000};    // Listener::stop waits this long for cancellations

// True: built-in TLS works in this build (the in-memory identity route exists on this OS). `why` (optional) gets
// the reason when false.
[[nodiscard]] bool available(std::string* why = nullptr);

// A server certificate chain and its private key, in memory. Immutable; shared by listeners.
class Identity {
public:
    // Builds an identity from PEM text (see pem.hpp for the accepted forms). Checks: the leaf (first certificate)
    // matches the key (public key comparison and a signature round trip), each certificate is issued by the next one
    // (leaf first; a wrong order is refused), every certificate parses. Key bytes are wiped after import.
    // Errors ("invalid") carry a reason safe to print at start-up.
    [[nodiscard]] static Result<std::shared_ptr<const Identity>> from_pem(std::string_view cert_pem,
                                                                          std::string_view key_pem);
    // Reads both files (at most pem::kMaxPemFileBytes each; file modes are the caller's business) and calls from_pem.
    // The read key text is wiped. Error messages name the file that failed.
    [[nodiscard]] static Result<std::shared_ptr<const Identity>> from_files(const std::filesystem::path& cert_file,
                                                                            const std::filesystem::path& key_file);

    Identity(const Identity&) = delete;
    Identity& operator=(const Identity&) = delete;
    ~Identity();

    [[nodiscard]] pem::KeyType key_type() const noexcept;
    [[nodiscard]] std::size_t key_bits() const noexcept;
    [[nodiscard]] std::size_t chain_length() const noexcept;   // leaf + intermediates

    struct Impl;
    explicit Identity(std::unique_ptr<Impl> impl) noexcept;
    [[nodiscard]] const Impl& impl() const noexcept { return *impl_; }

private:
    std::unique_ptr<Impl> impl_;
};

struct ListenerOptions {
    std::string host = "127.0.0.1";   // numeric IPv4 or IPv6 address ("0.0.0.0", "::"); names are refused
    std::uint16_t port = 0;           // 0 = let the system pick (see Listener::port)
    std::size_t max_connections = kDefaultMaxConnections;   // above it a new connection is cancelled at once
    std::chrono::milliseconds handshake_timeout = kDefaultHandshakeTimeout;
};

struct Peer {
    std::string address;   // numeric, no brackets
    std::uint16_t port = 0;
};

// Called on the listener's own dispatcher thread (never on a dispatch queue) once per completed handshake. It should
// return quickly (http::Server::serve_stream does); a slow handler delays later connections, not handshakes.
using AcceptHandler = std::function<void(std::unique_ptr<ByteStream>, Peer)>;

class Listener {
public:
    // Binds and starts listening (waits up to kStartTimeout for the system to report ready). Errors: "invalid"
    // (host not numeric, no handler), "io" (address in use or not available).
    [[nodiscard]] static Result<std::unique_ptr<Listener>> start(std::shared_ptr<const Identity> identity,
                                                                 ListenerOptions options, AcceptHandler on_accept);
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;
    // stop().
    ~Listener();

    // The bound port.
    [[nodiscard]] std::uint16_t port() const noexcept;
    // Connections the listener tracks: handshaking ones plus handed-out streams whose connection is not yet closed.
    [[nodiscard]] std::size_t open_connections() const;
    // Stops accepting, cancels every handshaking connection and closes every handed-out stream (their blocked reads
    // and writes return "io"), waits for all of them to be finished by the system and joins the dispatcher thread.
    // Idempotent; safe to call from any thread except the AcceptHandler.
    void stop() noexcept;

    struct Impl;
    explicit Listener(std::shared_ptr<Impl> impl) noexcept;   // internal: use start()

private:
    std::shared_ptr<Impl> impl_;
};

}   // namespace astrala::tls
