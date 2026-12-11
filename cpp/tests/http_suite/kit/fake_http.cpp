// Test kit: base of the fake HTTP servers (one catch-all middleware on an astrala::http server).
#include "kit/fake_http.hpp"

#include <format>
#include <stdexcept>

#include "kit/lifecycle.hpp"

namespace astrala::kit {

namespace {
constexpr std::uint64_t kFakeBodyLimit = 256u * 1024u * 1024u;   // uploads the fakes accept
}

FakeHttpServer::FakeHttpServer(std::string name, FakeHandler handler, std::uint16_t port) {
    auto router = std::make_shared<http::Router>();
    router->set_default_body_limit(kFakeBodyLimit);
    router->use([h = std::move(handler)](http::Request& q, const http::Next&) -> Result<http::Response> { return h(q); });
    http::ServerOptions o;
    o.host = "127.0.0.1";
    o.port = port;
    o.shutdown_grace = std::chrono::milliseconds(500);
    server_ = std::make_unique<http::Server>(router, std::move(o));
    if (auto st = server_->start(); !st)
        throw std::runtime_error(std::format("fake {} cannot listen on port {}: {}", name, port, st.error().message));
    port_ = server_->port();
    live_id_ = lifecycle_register(std::format("fake {} on port {}", name, port_));
}

FakeHttpServer::~FakeHttpServer() { shutdown(); }

void FakeHttpServer::shutdown() {
    if (!server_) return;
    server_->stop(std::chrono::milliseconds(500));
    server_.reset();
    lifecycle_unregister(live_id_);
}

http::Response json_reply(const Json& body, int status) { return http::Response::json_text(python_json_dumps(body), status); }

http::Response raw_reply(std::string body, std::string_view content_type, int status) {
    return http::Response::text(std::move(body), status, content_type);
}

std::string body_of(http::Request& q) {
    q.set_body_limit(kFakeBodyLimit);
    auto b = q.body();
    return b ? std::string(*b) : std::string();
}

std::string path_of(const http::Request& q) {
    const std::string_view raw = q.raw_target();
    return std::string(raw.substr(0, raw.find('?')));
}

namespace {
std::string py_repr_str(const std::string& s) {
    const bool single = s.find('\'') != std::string::npos && s.find('"') == std::string::npos;
    const char quote = single ? '"' : '\'';
    std::string out(1, quote);
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == quote) out += std::string("\\") + quote;
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    out.push_back(quote);
    return out;
}
std::string py_repr(const Json& v) {
    switch (v.kind()) {
        case Json::Kind::null: return "None";
        case Json::Kind::boolean: return v.bool_or(false) ? "True" : "False";
        case Json::Kind::integer: return std::to_string(v.int_or(0));
        case Json::Kind::real: return python_float_repr(v.double_or(0), false);
        case Json::Kind::string: return py_repr_str(v.str());
        case Json::Kind::array: {
            std::string out = "[";
            for (std::size_t i = 0; i < v.items().size(); ++i) out += (i ? ", " : "") + py_repr(v.items()[i]);
            return out + "]";
        }
        case Json::Kind::object: {
            std::string out = "{";
            bool first = true;
            for (const auto& [k, x] : v.members()) {
                out += (first ? "" : ", ") + py_repr_str(k) + ": " + py_repr(x);
                first = false;
            }
            return out + "}";
        }
    }
    return {};
}
}   // namespace

std::string py_str(const Json& value) { return value.is_string() ? value.str() : py_repr(value); }

std::string py_prefix(std::string_view s, std::size_t n) {
    std::size_t count = 0, i = 0;
    for (; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0u) != 0x80u) {
            if (count == n) break;
            ++count;
        }
    }
    return std::string(s.substr(0, i));
}

std::size_t py_len(std::string_view s) {
    std::size_t n = 0;
    for (char c : s)
        if ((static_cast<unsigned char>(c) & 0xC0u) != 0x80u) ++n;
    return n;
}

}   // namespace astrala::kit
