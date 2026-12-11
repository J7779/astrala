// Test kit: WebSocket client wrapper over astrala::ws.
#include "kit/websocket.hpp"

#include <format>
#include <stop_token>
#include <thread>

#include "astrala/ws/connection.hpp"

namespace astrala::kit {

struct WebSocket::Impl {
    ws::Connection conn;
    bool over = false;
    std::uint16_t code = 0;
};

WebSocket::WebSocket(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WebSocket::WebSocket(WebSocket&&) noexcept = default;
WebSocket& WebSocket::operator=(WebSocket&&) noexcept = default;
WebSocket::~WebSocket() {
    if (impl_ && !impl_->over) (void)impl_->conn.close();
}

WebSocket WebSocket::connect(std::uint16_t port, std::string_view path, const std::vector<Header>& headers,
                             const std::vector<std::string>& subprotocols) {
    std::vector<ws::Header> hs;
    for (const auto& h : headers) hs.push_back({h.name, h.value});
    const std::string url = std::format("ws://127.0.0.1:{}{}", port, path);
    auto c = ws::connect_tcp("127.0.0.1", url, hs, subprotocols);
    if (!c) throw TransportError(std::format("websocket {}: {} ({})", url, c.error().message, c.error().code));
    return WebSocket(std::make_unique<Impl>(Impl{std::move(*c), false, 0}));
}

void WebSocket::send_text(std::string_view text) {
    if (auto st = impl_->conn.send_text(text); !st) throw TransportError("websocket send: " + st.error().message);
}
void WebSocket::send_json(const Json& value) { send_text(value.dump()); }
void WebSocket::send_binary(std::string_view bytes) {
    if (auto st = impl_->conn.send_binary(std::as_bytes(std::span(bytes.data(), bytes.size()))); !st)
        throw TransportError("websocket send: " + st.error().message);
}

std::optional<WsMessage> WebSocket::receive(double timeout) {
    if (impl_->over) return std::nullopt;
    std::stop_source stop;
    std::jthread timer([&stop, timeout](std::stop_token own) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout);
        while (!own.stop_requested() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!own.stop_requested()) stop.request_stop();
    });
    auto m = impl_->conn.receive(stop.get_token());
    timer.request_stop();
    timer.join();
    if (!m) {
        impl_->over = true;
        return std::nullopt;
    }
    WsMessage out;
    out.text = std::move(m->data);
    out.binary = m->kind == ws::Message::Kind::binary;
    if (m->kind == ws::Message::Kind::close) {
        out.close = true;
        out.close_code = m->close_code;
        impl_->over = true;
        impl_->code = m->close_code;
        return std::nullopt;
    }
    return out;
}

Json WebSocket::receive_json(double timeout) {
    auto m = receive(timeout);
    if (!m) throw TransportError("websocket: no message");
    return J(m->text);
}

void WebSocket::close(std::uint16_t code, std::string_view reason) {
    if (impl_->over) return;
    (void)impl_->conn.close(code, reason);
    impl_->over = true;
}

bool WebSocket::closed() const noexcept { return impl_->over; }
std::uint16_t WebSocket::close_code() const noexcept { return impl_->code; }
std::string WebSocket::subprotocol() const { return impl_->conn.subprotocol(); }

}   // namespace astrala::kit
