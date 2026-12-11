// Item 35 (2026-12-09): the built-in TLS listener and the HTTP-to-HTTPS redirect port, as main() starts them, in one
// place that test_server can run too. Each socket is declared to the guarded clients' registry
// (Application::add_own_listener) before it serves anything; if that cannot be done the server does not start.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "astrala/app/config.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/base/result.hpp"
#include "astrala/tls/redirect.hpp"
#include "astrala/tls/tls.hpp"

namespace astrala::server {

struct TlsListeners {
    std::unique_ptr<tls::Listener> main;
    std::unique_ptr<tls::RedirectListener> redirect;
    // Closes both sockets (the Application removes their registrations in shutdown()).
    void stop() noexcept {
        if (redirect) redirect->stop();
        if (main) main->stop();
    }
};

// listen_streams_only, the TLS listener on bind_host:port (0 = any), the redirect port when
// config.server.http_redirect_port is set (server mode, not the HTTPS port). `say` gets the console lines.
// Errors: code "refuse" (print "Refusing to start: <message>"), "listen" (print "Could not listen on ...: <message>"),
// "io" (a socket could not be declared to the registry: the server must not serve).
[[nodiscard]] Result<TlsListeners> start_tls_listeners(app::Application& application, const app::Config& config,
                                                       const std::string& bind_host, const std::string& shown_host,
                                                       std::uint16_t port,
                                                       std::shared_ptr<const tls::Identity> identity,
                                                       const std::function<void(const std::string&)>& say);

}   // namespace astrala::server
