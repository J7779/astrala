// An http::Server reached through a tls::Listener (the way the application's main() wires them).
#pragma once

#include <atomic>
#include <memory>
#include <string>

#include "astrala/http/http.hpp"
#include "astrala/tls/tls.hpp"
#include "support.hpp"
#include "test.hpp"

namespace astrala::tls::testing {

inline std::shared_ptr<const Identity> identity(const char* cert, const char* key) {
    ensure_certs();
    auto id = Identity::from_files(scratch() / cert, scratch() / key);
    if (!id) std::fputs(id.error().message.c_str(), stderr);
    REQUIRE(id.has_value());
    return *id;
}

struct Counters {
    std::atomic<int> sse_started{0};
    std::atomic<int> sse_finished{0};
};

inline std::shared_ptr<http::Router> routes(const std::shared_ptr<Counters>& counters) {
    auto r = std::make_shared<http::Router>();
    (void)r->get("/healthz", [](http::Request&) -> Result<http::Response> { return http::Response::text("ok"); });
    (void)r->get("/big", [](http::Request&) -> Result<http::Response> {
        std::string body(1024 * 1024, 'x');
        for (std::size_t i = 0; i < body.size(); i += 4096) body[i] = static_cast<char>('a' + (i / 4096) % 26);
        return http::Response::text(std::move(body));
    });
    (void)r->post("/size", [](http::Request& q) -> Result<http::Response> {
        auto b = q.body();
        if (!b) return std::unexpected(b.error());
        std::uint64_t sum = 0;
        for (std::size_t i = 0; i < b->size(); ++i)
            if (static_cast<unsigned char>((*b)[i]) == i % 251) ++sum;
        return http::Response::text(std::format("{} {} {}", b->size(), sum, q.is_tls() ? "tls" : "plain"));
    });
    (void)r->get("/sse", [counters](http::Request&) -> Result<http::Response> {
        return http::Response::sse([counters](http::StreamWriter& w) -> Status {
            counters->sse_started.fetch_add(1);
            http::Sse s(w);
            Status st;
            for (int i = 0; i < 100000 && st; ++i) {
                st = s.data(std::format("{{\"n\":{}}}", i));
                if (st && !w.wait(std::chrono::milliseconds(5))) break;
            }
            counters->sse_finished.fetch_add(1);
            return {};
        });
    });
    return r;
}

// Server (plain listener on `http_port`, never used by the tests) + TLS listener on `tls_port`.
struct TlsHttp {
    std::shared_ptr<Counters> counters = std::make_shared<Counters>();
    std::unique_ptr<http::Server> server;
    std::unique_ptr<Listener> listener;

    TlsHttp(std::shared_ptr<const Identity> id, std::uint16_t tls_port, std::uint16_t http_port, ListenerOptions lo = {}) {
        http::ServerOptions so;
        so.host = "127.0.0.1";
        so.port = http_port;
        so.shutdown_grace = std::chrono::milliseconds(500);
        server = std::make_unique<http::Server>(routes(counters), so);
        REQUIRE(server->start().has_value());
        lo.host = "127.0.0.1";
        lo.port = tls_port;
        http::Server* srv = server.get();
        auto l = Listener::start(std::move(id), lo, [srv](std::unique_ptr<ByteStream> s, Peer peer) {
            (void)srv->serve_stream(std::move(s), peer.address, peer.port, "main", true);
        });
        if (!l) std::fputs(l.error().message.c_str(), stderr);
        REQUIRE(l.has_value());
        listener = std::move(*l);
    }
    ~TlsHttp() {
        if (listener) listener->stop();
        if (server) server->stop();
    }
    TlsHttp(const TlsHttp&) = delete;
    TlsHttp& operator=(const TlsHttp&) = delete;
};

inline RunResult client(std::vector<std::string> args, std::chrono::milliseconds timeout = std::chrono::seconds(60)) {
    std::vector<std::string> argv{client_program()};
    argv.insert(argv.end(), args.begin(), args.end());
    return run(argv, timeout);
}

inline bool contains(std::string_view h, std::string_view n) { return h.find(n) != std::string_view::npos; }

// The curl checks need /usr/bin/curl (always there on macOS). Elsewhere a missing curl skips them with a note.
inline bool have_curl(const char* test) {
#if ASTRALA_MACOS
    (void)test;
    return true;
#else
    if (std::filesystem::exists("/usr/bin/curl")) return true;
    std::fputs(std::format("SKIPPED the curl checks of {}: /usr/bin/curl is not installed\n", test).c_str(), stderr);
    return false;
#endif
}

}   // namespace astrala::tls::testing
