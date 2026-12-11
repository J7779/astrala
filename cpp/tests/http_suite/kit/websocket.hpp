// Test kit (NP-08): a WebSocket client for tests (on astrala::ws, RFC 6455).
//
//   auto ws = WebSocket::connect(srv.port(), "/api/terminal/ws", {{"Origin", srv.base()}, {"Cookie", "..."}});
//   ws.send_json(obj({{"type", "input"}}));
//   auto m = ws.receive(5.0);          // nullopt on timeout / close; m->text
//   ws.close();
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kit/http.hpp"
#include "kit/json.hpp"

namespace astrala::kit {

struct WsMessage {
    bool binary = false, close = false;
    std::string text;               // payload, or the close reason
    std::uint16_t close_code = 0;
};

class WebSocket {
public:
    // Connects to ws://127.0.0.1:<port><path> with extra request headers; throws TransportError when the
    // handshake fails (the error text includes the server's status when it answered).
    static WebSocket connect(std::uint16_t port, std::string_view path, const std::vector<Header>& headers = {},
                             const std::vector<std::string>& subprotocols = {});
    WebSocket(WebSocket&&) noexcept;
    WebSocket& operator=(WebSocket&&) noexcept;
    ~WebSocket();

    void send_text(std::string_view text);
    void send_json(const Json& value);
    void send_binary(std::string_view bytes);
    // The next message within `timeout` seconds; nullopt on timeout (the connection is then closed) or when the
    // connection is over (closed() becomes true; close_code() tells the peer's code).
    std::optional<WsMessage> receive(double timeout = 10.0);
    // receive() parsed as JSON; throws if none arrives or it is not JSON.
    Json receive_json(double timeout = 10.0);
    void close(std::uint16_t code = 1000, std::string_view reason = {});
    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] std::uint16_t close_code() const noexcept;
    [[nodiscard]] std::string subprotocol() const;

private:
    struct Impl;
    explicit WebSocket(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}   // namespace astrala::kit
