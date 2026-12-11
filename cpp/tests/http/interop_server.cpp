// Manual interop/benchmark server (not a ctest): http_interop_server <port 18100-18149> <seconds> [static-dir]
// Routes: GET /hello, GET /json, POST /echo, POST /count (streamed body), POST /upload (multipart), GET /sse,
// GET /static/{path:path} when a directory is given.
#include <chrono>
#include <cstdio>
#include <format>
#include <string>
#include <thread>

#include "astrala/http/http.hpp"

using namespace astrala;
using namespace astrala::http;

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const int port = std::stoi(argv[1]);
    if (port < 18100 || port > 18149) return 2;
    const int seconds = std::stoi(argv[2]);
    auto r = std::make_shared<Router>();
    bool ok = true;
    ok &= r->get("/hello", [](Request&) -> Result<Response> { return Response::text("hello"); }).has_value();
    ok &= r->get("/json", [](Request&) -> Result<Response> { return Response::json_text(R"({"ok":true,"n":1})"); }).has_value();
    ok &= r->post("/echo", [](Request& q) -> Result<Response> {
        auto b = q.body();
        if (!b) return std::unexpected(b.error());
        return Response::text(std::string(*b), 200, q.header("content-type").value_or("application/octet-stream"));
    }).has_value();
    ok &= r->post("/count", [](Request& q) -> Result<Response> {
        std::string buf(1 << 16, '\0');
        std::uint64_t total = 0;
        for (;;) {
            auto n = q.read_body(std::span<char>(buf));
            if (!n) return std::unexpected(n.error());
            if (*n == 0) break;
            total += *n;
        }
        return Response::text(std::to_string(total));
    }, RouteOptions{.body_limit = 4ull << 30}).has_value();
    ok &= r->post("/upload", [](Request& q) -> Result<Response> {
        auto f = read_form(q);
        if (!f) return std::unexpected(f.error());
        std::string out;
        for (const auto& [k, v] : f->fields) out += std::format("field {}={}\n", k, v);
        for (const auto& file : f->files) {
            out += std::format("file {} {} {} {}\n", file.field, file.filename, file.content_type, file.size);
        }
        return Response::text(out);
    }, RouteOptions{.body_limit = 64ull << 20}).has_value();
    ok &= r->get("/sse", [](Request&) -> Result<Response> {
        return Response::sse([](StreamWriter& w) -> Status {
            Sse s(w);
            if (auto st = s.data(R"({"type":"start","request_id":"r1"})"); !st) return st;
            for (int i = 0; i < 3; ++i) {
                if (!w.wait(std::chrono::milliseconds(50))) return {};
                if (auto st = s.comment("keep-alive"); !st) return st;
                if (auto st = s.data(std::format(R"({{"type":"text","text":"{}"}})", i)); !st) return st;
            }
            if (auto st = s.event("message_stop", R"({"type":"message_stop"})"); !st) return st;
            return s.data(R"({"type":"done"})");
        });
    }).has_value();
    if (argc > 3) {
        auto files = StaticFiles::open(argv[3]);
        if (!files) return 3;
        ok &= mount_static(*r, "/static", std::make_shared<const StaticFiles>(std::move(*files))).has_value();
    }
    if (!ok) return 4;
    ServerOptions o;
    o.port = static_cast<std::uint16_t>(port);
    o.gzip = true;
    o.on_internal_error = [](std::string_view m) { std::fputs(std::format("internal: {}\n", m).c_str(), stderr); };
    Server s(r, o);
    if (auto st = s.start(); !st) {
        std::fputs(std::format("start failed: {}\n", st.error().message).c_str(), stderr);
        return 1;
    }
    std::fputs(std::format("listening on 127.0.0.1:{}\n", s.port()).c_str(), stderr);
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    s.stop();
    return 0;
}
