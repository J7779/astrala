// 2026-12-09 follow-ups: encoded path separators (flagged, never routed), streaming request bodies, streams-only
// servers. Live tests on 127.0.0.1 ports 18100-18149.
#include "tsock.hpp"

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "astrala/http/http.hpp"
#include "client.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::http;
using namespace testclient;

namespace {

const std::filesystem::path kData = std::filesystem::path(ASTRALA_HTTP_TEST_DATA) / "followup";

long long ms_now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool dir_empty(const std::filesystem::path& d) {
    std::error_code ec;
    return std::filesystem::is_empty(d, ec);
}

}   // namespace

TEST(normalize_path_flagged_forms) {
    auto f = [](std::string_view raw) { return normalize_path_flagged(raw); };
    auto a = f("/api/admin%2fusers");
    REQUIRE(a.has_value());
    CHECK_EQ(a->path, std::string("/api/admin%2Fusers"));
    CHECK(a->encoded_separator);
    auto b = f("/static/..%2fapi/admin/users");   // "..%2F" is not a dot segment
    REQUIRE(b.has_value());
    CHECK_EQ(b->path, std::string("/static/..%2Fapi/admin/users"));
    CHECK(b->encoded_separator);
    auto c = f("/a%5Cb/c\\d");
    REQUIRE(c.has_value());
    CHECK_EQ(c->path, std::string("/a%5Cb/c%5Cd"));
    auto d = f("/plain/a%20b");
    REQUIRE(d.has_value());
    CHECK(!d->encoded_separator);
    CHECK_EQ(d->path, std::string("/plain/a b"));
    for (std::string_view bad : {"/a%00", "/a%zz", "/%C0%AF", "/..", "/a%2f%00"}) CHECK(!f(bad).has_value());
    // controls other than NUL are kept decoded (Starlette did; security/test_auth AUTH-3), never as separators
    auto e = f("/auth/oidc/x%0Ay%1b/callback");
    REQUIRE(e.has_value());
    CHECK_EQ(e->path, std::string("/auth/oidc/x\ny\x1b/callback"));
    CHECK(!e->encoded_separator);
    CHECK(!normalize_path("/a%0a").has_value());   // the strict form still refuses them
    CHECK(!normalize_path("/a%2fb").has_value());   // the old function keeps its behaviour
}

TEST(pentest_paths_never_reach_handlers_when_flagged) {
    std::filesystem::remove_all(kData / "static");
    std::filesystem::create_directories(kData / "static" / "api" / "admin");
    std::ofstream(kData / "static" / "api" / "admin" / "users") << "FILE";   // no extension: never served anyway
    std::ofstream(kData / "static" / "users.txt") << "FILE";
    auto r = std::make_shared<Router>();
    std::mutex mu;
    std::vector<std::string> hits;   // handler invocations
    auto record = [&](std::string what) {
        std::lock_guard g(mu);
        hits.push_back(std::move(what));
    };
    REQUIRE(r->get("/api/admin/users", [&](Request& q) -> Result<Response> { record("admin " + std::string(q.path())); return Response::text("ADMIN"); }).has_value());
    REQUIRE(r->get("/api/pub/{rest:path}", [&](Request& q) -> Result<Response> { record("pub " + std::string(q.path())); return Response::text("PUB"); }).has_value());
    REQUIRE(r->get("/{all:path}", [&](Request& q) -> Result<Response> { record("catchall " + std::string(q.path())); return Response::text("ANY"); }).has_value());
    auto files = StaticFiles::open(kData / "static");
    REQUIRE(files.has_value());
    auto shared = std::make_shared<const StaticFiles>(std::move(*files));
    REQUIRE(mount_static(*r, "/static", shared).has_value());
    std::atomic<int> flagged_seen{0};
    r->use([&](Request& q, const Next& next) -> Result<Response> {   // the guard still runs for flagged requests
        if (q.path_has_encoded_separator()) ++flagged_seen;
        auto resp = next(q);
        if (resp && q.path_has_encoded_separator() && q.route() != nullptr) record("FLAGGED REQUEST ROUTED");
        return resp;
    });
    Live s(r);
    const std::vector<std::string> paths = {
        "/api/admin/users", "//api/admin/users", "/api/admin/users/", "/api//admin/users", "/api/admin/./users",
        "/static/../api/admin/users", "/a/../api/admin/users", "/a/x/../../api/admin/users", "/healthz/../api/admin/users",
        "/api/pub/../admin/users", "/API/ADMIN/USERS", "/api/admin/users%2f", "/api/admin%2fusers", "/%61pi/admin/users",
        "/api/admin/users;x=1", "/api/admin/users?x=/api/pub/", "/api/admin/users#/a/x", "/static/..%2fapi/admin/users",
        "/static/%2e%2e/api/admin/users", "/api/pub/..%2fadmin/users", "/v1/../api/admin/users",
        "/auth/login/../../api/admin/users", "\\api\\admin\\users", "/api/admin/users\t", "/api/admin/users%00",
        "/api/admin/users%0a", "http://127.0.0.1/api/admin/users", "/.//api/admin/users",
        // more of the same family
        "/static/users.txt%2f", "/static/x%5c..%5cusers.txt", "/static/..%5cusers.txt", "/api/pub/a%2F..%2F..%2Fadmin",
        "/api/admin\\users", "/static%2fusers.txt", "/api/dataops/backups/..%2Fconfig.json",
    };
    std::string table;
    for (const auto& p : paths) {
        std::size_t before = 0;
        {
            std::lock_guard g(mu);
            before = hits.size();
        }
        const int flagged_before = flagged_seen.load();
        const auto out = raw(s.port, std::format("GET {} HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n", p));
        const int status = status_of(out);
        std::string handler = "-";
        {
            std::lock_guard g(mu);
            if (hits.size() > before) handler = hits.back();
        }
        const bool flagged = flagged_seen.load() > flagged_before;
        table += std::format("| `{}` | {} | {} | {} |\n", p, status, flagged ? "yes" : "no", handler);
        if (flagged) {
            CHECK_EQ(handler, std::string("-"));   // no route handler, no file
            CHECK_EQ(status, 404);
            CHECK(out.find("FILE") == std::string::npos);
        }
        CHECK(out.find("ADMIN") == std::string::npos || p == "/api/admin/users" || handler.starts_with("admin "));
    }
    {
        std::lock_guard g(mu);
        for (const auto& h : hits) CHECK(h != "FLAGGED REQUEST ROUTED");
    }
    std::fputs(("    path | status | flagged | handler\n" + table).c_str(), stderr);
    // the static handler refuses a flagged request even when called directly
    auto q = Request::synthetic("GET", "/static/a%2fusers.txt");
    REQUIRE(q.has_value());
    CHECK(q->path_has_encoded_separator());
    auto direct = shared->serve(*q, "users.txt");
    REQUIRE(!direct.has_value());
    CHECK_EQ(direct.error().status, 404);
    auto q2 = Request::synthetic("GET", "/static/x");
    CHECK(!shared->serve(*q2, "a%2Fusers.txt").has_value());
}

// ---------------------------------------------------------------- streaming request bodies

namespace {

struct UploadState {
    std::mutex mu;
    std::vector<std::string> results;   // "ok <size>" or "err <status> <message>"
    void add(std::string s) {
        std::lock_guard g(mu);
        results.push_back(std::move(s));
    }
    std::string last() {
        std::lock_guard g(mu);
        return results.empty() ? std::string() : results.back();
    }
    std::size_t count() {
        std::lock_guard g(mu);
        return results.size();
    }
};

std::shared_ptr<Router> upload_router(UploadState& st, const std::filesystem::path& dir) {
    auto r = std::make_shared<Router>();
    auto save = [&st, dir](Request& q) -> Result<Response> {
        auto saved = save_body_to_temp(q, dir);
        if (!saved) {
            st.add(std::format("err {} {}", saved.error().status, saved.error().message));
            return std::unexpected(saved.error());
        }
        const auto on_disk = std::filesystem::file_size(saved->file.path());
        st.add(std::format("ok {}", saved->size));
        return Response::text(std::format("{} {}", saved->size, on_disk));
    };
    REQUIRE(r->post("/restore", save, RouteOptions{.tag = "admin", .body_limit = 64ull << 20, .streaming_body = true}).has_value());
    REQUIRE(r->post("/restore-slowguard", save,
                    RouteOptions{.body_limit = 64ull << 20, .streaming_body = true, .min_body_bytes_per_second = 1000}).has_value());
    REQUIRE(r->post("/buffered-on-stream", [](Request& q) -> Result<Response> {
        auto b = q.body();
        if (!b) return std::unexpected(b.error());
        return Response::text("buffered");
    }, RouteOptions{.streaming_body = true}).has_value());
    REQUIRE(r->post("/buffered", [](Request& q) -> Result<Response> {
        auto b = q.body();
        if (!b) return std::unexpected(b.error());
        return Response::text(std::to_string(b->size()));
    }).has_value());
    return r;
}

void wait_for_results(UploadState& st, std::size_t n) {
    for (int i = 0; i < 250 && st.count() < n; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

}   // namespace

TEST(streaming_request_bodies) {
    const auto dir = kData / "uploads";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    UploadState st;
    ServerOptions o;
    o.timeouts.read = std::chrono::milliseconds(400);
    Live s(upload_router(st, dir), o);

    // a large body goes to disk (48 MiB, Content-Length)
    {
        Fd fd = connect_to(s.port);
        constexpr std::size_t total = 48u << 20;
        send_all(fd, std::format("POST /restore HTTP/1.1\r\nHost: x\r\nContent-Length: {}\r\n\r\n", total));
        const std::string block(1 << 20, 'R');
        for (std::size_t n = 0; n < total; n += block.size()) REQUIRE(send_all(fd, block));
        std::string buf;
        auto r = read_response(fd, buf, false, std::chrono::seconds(30));
        REQUIRE(r.has_value());
        CHECK_EQ(r->body, std::format("{} {}", total, total));
        CHECK(dir_empty(dir));   // the handler's temp file is gone with the request
    }
    // chunked, uneven chunks
    {
        Fd fd = connect_to(s.port);
        send_all(fd, "POST /restore HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
        std::size_t n = 0;
        for (std::size_t sz = 7; n < (3u << 20); sz = sz * 5 % 70001 + 1) {
            send_all(fd, std::format("{:x}\r\n{}\r\n", sz, std::string(sz, 'c')));
            n += sz;
        }
        send_all(fd, "0\r\n\r\n");
        std::string buf;
        auto r = read_response(fd, buf, false, std::chrono::seconds(10));
        REQUIRE(r.has_value());
        CHECK_EQ(r->body, std::format("{} {}", n, n));
    }
    // a streaming route refuses body(); buffered routes are unchanged
    auto refused = request(s.port, "POST /buffered-on-stream HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\nabc");
    REQUIRE(refused.has_value());
    CHECK_EQ(refused->status, 500);
    auto buffered = request(s.port, "POST /buffered HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\nabc");
    REQUIRE(buffered.has_value());
    CHECK_EQ(buffered->body, std::string("3"));

    // over the cap: Content-Length (refused before reading), chunked (at the cap), a huge chunk size
    CHECK_EQ(status_of(raw(s.port, "POST /restore HTTP/1.1\r\nHost: x\r\nContent-Length: 999999999999\r\n\r\nxx")), 413);
    {
        Fd fd = connect_to(s.port);
        send_all(fd, "POST /restore HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");
        const std::string chunk = std::format("{:x}\r\n{}\r\n", 1u << 20, std::string(1u << 20, 'h'));
        std::string out;
        for (int i = 0; i < 70; ++i) {
            if (!send_all(fd, chunk)) break;
            out += read_some(fd, std::chrono::milliseconds(1));
            if (!out.empty()) break;
        }
        out += read_to_close(fd, std::chrono::seconds(3));
        CHECK_EQ(status_of(out), 413);
    }
    for (std::string_view huge : {"FFFFFFFFFFFFFFFF", "7FFFFFFFFFFFFFFF", "4000001"}) {
        CHECK_EQ(status_of(raw(s.port, std::format("POST /restore HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n{}\r\nabc", huge))), 413);
    }
    wait_for_results(st, 6);
    CHECK(dir_empty(dir));

    // body shorter than Content-Length (the client half-closes)
    {
        const auto n0 = st.count();
        Fd fd = connect_to(s.port);
        send_all(fd, "POST /restore HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n" + std::string(10, 's'));
        tsock::shutdown(fd.get(), tsock::shut_wr);
        const auto out = read_to_close(fd, std::chrono::seconds(3));
        CHECK_EQ(status_of(out), 400);
        wait_for_results(st, n0 + 1);
        CHECK(st.last().starts_with("err 400"));
        CHECK(dir_empty(dir));
    }
    // the client leaves mid-body
    {
        const auto n0 = st.count();
        {
            Fd fd = connect_to(s.port);
            send_all(fd, "POST /restore HTTP/1.1\r\nHost: x\r\nContent-Length: 10000000\r\n\r\n" + std::string(300000, 'l'));
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }   // closed
        wait_for_results(st, n0 + 1);
        CHECK(st.last().starts_with("err 400"));
        CHECK(dir_empty(dir));
    }
    // slow drip slower than the read timeout: 408
    {
        const auto n0 = st.count();
        Fd fd = connect_to(s.port);
        send_all(fd, "POST /restore HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\nab");
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        send_all(fd, "c");
        const auto out = read_to_close(fd, std::chrono::seconds(3));
        CHECK_EQ(status_of(out), 408);
        wait_for_results(st, n0 + 1);
        CHECK(st.last().starts_with("err 408"));
        CHECK(dir_empty(dir));
    }
}

TEST(streaming_body_minimum_rate) {
    const auto dir = kData / "uploads-rate";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    UploadState st;
    ServerOptions o;
    o.timeouts.read = std::chrono::milliseconds(1000);
    Live s(upload_router(st, dir), o);
    // a drip within the read timeout (a byte every 250 ms) but far below 1000 B/s: 408 after the 10 s grace
    Fd fd = connect_to(s.port);
    send_all(fd, "POST /restore-slowguard HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n");
    const auto t0 = ms_now();
    std::string out;
    for (int i = 0; i < 80 && out.empty(); ++i) {
        if (!send_all(fd, "d")) break;
        out = read_some(fd, std::chrono::milliseconds(250));
    }
    out += read_to_close(fd, std::chrono::seconds(2));
    const auto took = ms_now() - t0;
    CHECK_EQ(status_of(out), 408);
    CHECK(took >= 9500);
    CHECK(took < 13000);
    wait_for_results(st, 1);
    CHECK(st.last().starts_with("err 408"));
    CHECK(dir_empty(dir));
}

// ---------------------------------------------------------------- streams-only server

namespace {
int listening_sockets() {
    int n = 0;
#if ASTRALA_WINDOWS
    for (int fd = 4; fd < 65536; fd += 4) {   // socket handles are multiples of 4
#else
    for (int fd = 0; fd < 4096; ++fd) {
#endif
        int v = 0;
        tsock::socklen_type len = sizeof v;
        if (tsock::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &v, &len) == 0 && v != 0) ++n;
    }
    return n;
}
}   // namespace

TEST(streams_only_server_binds_nothing) {
    auto r = std::make_shared<Router>();
    REQUIRE(r->get("/who", [](Request& q) -> Result<Response> {
        return Response::text(std::format("{} {}", q.listener_tag(), q.remote_address()));
    }).has_value());
    const int before = listening_sockets();
    ServerOptions o;
    o.streams_only = true;
    o.host = "not-an-address";   // ignored: nothing is bound
    Server s(r, o);
    REQUIRE(s.start().has_value());
    CHECK_EQ(listening_sockets(), before);
    CHECK_EQ(s.port(), 0);
    for (int i = 0; i < 3; ++i) {
        std::array<int, 2> sv{};
        REQUIRE(tsock::socketpair(AF_UNIX, SOCK_STREAM, 0, sv.data()) == 0);
        Fd client(sv[1]);
        struct Plain final : ByteStream {
            Fd fd;
            explicit Plain(int f) : fd(f) {}
            Result<std::size_t> read(std::span<std::byte> into) override {
                const auto n = tsock::recv(fd.get(), into.data(), into.size(), 0);
                if (n < 0) return fail("io", "read");
                return static_cast<std::size_t>(n);
            }
            Status write(std::span<const std::byte> d) override {
                return tsock::send(fd.get(), d.data(), d.size(), testclient::kSendFlags) == static_cast<tsock::ssize_type>(d.size()) ? Status{} : fail("io", "write");
            }
            void close() noexcept override { tsock::shutdown(fd.get(), tsock::shut_rdwr); }
            void set_timeouts(std::chrono::milliseconds, std::chrono::milliseconds) noexcept override {}
        };
        REQUIRE(s.serve_stream(std::make_unique<Plain>(sv[0]), "198.51.100.1", 1, "internal", false).has_value());
        send_all(client, get("/who", "Connection: close\r\n"));
        const auto out = read_to_close(client, std::chrono::seconds(3));
        CHECK(out.ends_with("internal 198.51.100.1"));
    }
    s.stop(std::chrono::seconds(1));
    CHECK_EQ(listening_sockets(), before);
}
