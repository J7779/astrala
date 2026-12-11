#include "tls_listeners.hpp"

#include <format>

#include "astrala/app/limits.hpp"

namespace astrala::server {

Result<TlsListeners> start_tls_listeners(app::Application& application, const app::Config& config, const std::string& bind_host,
                                         const std::string& shown_host, std::uint16_t port, std::shared_ptr<const tls::Identity> identity,
                                         const std::function<void(const std::string&)>& say) {
    if (auto st = application.listen_streams_only(); !st) return std::unexpected(Error{"refuse", st.error().message, 500});
    TlsListeners out;
    tls::ListenerOptions lo;
    lo.host = bind_host;
    lo.port = port;
    lo.max_connections = app::kMaxConnections;   // same cap as the HTTP server
    app::Application* app_ptr = &application;
    // Connections accepted before add_own_listener below wait in the core's outer middleware (item 35).
    auto listener = tls::Listener::start(std::move(identity), lo, [app_ptr](std::unique_ptr<ByteStream> stream, tls::Peer peer) {
        (void)app_ptr->serve_stream(std::move(stream), std::move(peer.address), peer.port, true);
    });
    if (!listener) return std::unexpected(Error{"listen", listener.error().message, 500});
    out.main = std::move(*listener);
    if (auto st = application.add_own_listener(bind_host, out.main->port()); !st) {
        out.stop();
        return std::unexpected(Error{"io", st.error().message, 500});
    }
    {
        app::ListenInfo info = application.services().listen_info();   // the core filled host and mode
        info.port = out.main->port();
        info.tls = true;
        application.services().set_listen_info(std::move(info));
    }
    const int rport = config.server.http_redirect_port;
    if (config.is_server() && rport != 0 && rport != port) {
        tls::RedirectOptions ro;
        ro.host = bind_host;
        ro.port = static_cast<std::uint16_t>(rport);
        ro.public_url = config.server.public_url;
        ro.https_port = out.main->port();
        if (auto r = tls::RedirectListener::start(ro)) {
            out.redirect = std::move(*r);
            if (auto st = application.add_own_listener(bind_host, out.redirect->port()); !st) {
                out.stop();
                return std::unexpected(Error{"io", st.error().message, 500});
            }
            say(std::format("  http://{}:{} redirects to HTTPS\n", shown_host, rport));
        } else {
            say(std::format("  Could not open the HTTP redirect port {}: {}\n", rport, r.error().message));
        }
    }
    return out;
}

}   // namespace astrala::server
