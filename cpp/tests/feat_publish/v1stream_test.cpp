// /v1/chat/completions with a web key and "stream": true (raw SSE): frames, [DONE], the same limits and counters as
// the non-streaming path, and a run that stops when the client goes away. Also the sign() lifetime cap and lanserve's
// listen_info (a forged Host header changes nothing).
#if !ASTRALA_WINDOWS
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <regex>
#include <thread>

#include "astrala/feat_publish/lanserve.hpp"
#include "fakes.hpp"
#include "test.hpp"
#if ASTRALA_WINDOWS   // after the app headers (<windows.h> macros)
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

using namespace astrala;
using namespace pubtest;

namespace {

std::string bearer(std::string_view t) { return std::format("Authorization: Bearer {}\r\n", t); }

std::pair<std::string, std::string> publish_key(World& w, std::string_view body = "{}") {
    (void)w.app->post("/api/publish/ag_a/publish", "{}");
    auto k = w.app->post("/api/publish/ag_a/keys", body);
    return {k.json()["secret"].str(), k.json()["key"]["id"].str()};
}

testing::HttpReply v1(World& w, std::string_view secret, std::string_view body, std::string_view head = "") {
    return w.app->post("/v1/chat/completions", body, bearer(secret) + std::string(head));
}

constexpr std::string_view kStreamBody = R"({"model":"shop-helper","stream":true,"messages":[{"role":"user","content":"hi"}]})";

}   // namespace

TEST(v1_stream_frames_end_with_done) {
    World w("v1-stream");
    REQUIRE(w.app->ok());
    auto [secret, kid] = publish_key(w);
    auto r = v1(w, secret, kStreamBody);
    REQUIRE(r.status == 200);
    CHECK(r.header("content-type").starts_with("text/event-stream"));
    CHECK(!r.header("x-conversation-id").empty());
    // normalise the id and the time, then compare the whole byte stream
    std::string body = std::regex_replace(r.body, std::regex("chatcmpl-[0-9a-f]{24}"), "ID");
    body = std::regex_replace(body, std::regex(R"("created": [0-9]+)"), R"("created": T)");
    const std::string head = R"(data: {"id": "ID", "object": "chat.completion.chunk", "created": T, "model": "shop-helper", "choices": [{"index": 0, )";
    const std::string want = head + R"("delta": {"role": "assistant", "content": ""}, "finish_reason": null}]})" "\n\n" +
                             head + R"("delta": {"content": "Hello there"}, "finish_reason": null}]})" "\n\n" +
                             R"(data: {"error": {"message": "The agent could not complete this reply. Please try again.", "type": "server_error", "code": "agent_error"}})" "\n\n" +
                             head + R"("delta": {}, "finish_reason": "stop"}], "usage": {"prompt_tokens": 3, "completion_tokens": 2, "total_tokens": 5}})" "\n\n" +
                             "data: [DONE]\n\n";
    CHECK_EQ(body, want);
    CHECK(r.body.find("/Users/x") == std::string::npos);   // the run's error detail stays private
}

TEST(v1_stream_has_the_same_limits_and_counters) {
    World w("v1-limits");
    REQUIRE(w.app->ok());
    auto [secret, kid] = publish_key(w, R"({"name":"q","quota_per_day":2,"allowed_origins":["https://shop.example"]})");
    CHECK_EQ(v1(w, secret, kStreamBody).status, 200);
    CHECK_EQ(w.store().requests_today(kid), 1);                                                   // counted like a JSON reply
    CHECK_EQ(v1(w, secret, kStreamBody, "Origin: https://evil.example\r\n").status, 403);          // origin list
    CHECK_EQ(v1(w, secret, R"({"model":"other","stream":true,"messages":[{"role":"user","content":"x"}]})").status, 404);
    std::string many = R"({"stream":true,"messages":[)";
    for (int i = 0; i < 401; ++i) many += std::string(i ? "," : "") + R"({"role":"user","content":"x"})";
    CHECK_EQ(v1(w, secret, many + "]}").status, 413);                                            // message cap
    CHECK_EQ(v1(w, secret, R"({"stream":true,"messages":[{"role":"assistant","content":"x"}]})").status, 400);
    // end-user binding with server-side state
    auto first = v1(w, secret, R"({"stream":true,"user":"alice","messages":[{"role":"user","content":"x"}]})");
    const std::string cid = first.header("x-conversation-id");
    REQUIRE(!cid.empty());
    CHECK_EQ(v1(w, secret, R"({"stream":true,"user":"bob","messages":[{"role":"user","content":"x"}]})",
                std::format("X-Conversation-Id: {}\r\n", cid)).status, 404);
    auto over = v1(w, secret, kStreamBody);   // daily quota (2) used up by the two streams above
    CHECK_EQ(over.status, 429);
    CHECK(over.body.find("quota_exceeded") != std::string::npos);
    CHECK(over.body.find("invalid_request_error") != std::string::npos);   // OpenAI error shape
    auto slow = w.app->post("/api/publish/ag_a/keys", R"({"rate_per_min":1})").json()["secret"].str();
    CHECK_EQ(v1(w, slow, kStreamBody).status, 200);
    CHECK_EQ(v1(w, slow, kStreamBody).status, 429);                                              // per-key rate
}

TEST(v1_stream_stops_the_run_when_the_client_goes_away) {
    World w("v1-gone");
    REQUIRE(w.app->ok());
    auto [secret, kid] = publish_key(w);
    w.runner->hold = true;
#if ASTRALA_WINDOWS
    {
        WSADATA wsa{};
        REQUIRE(::WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    }
    const SOCKET fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    REQUIRE(fd != INVALID_SOCKET);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(w.app->port());
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0);   // sockaddr cast (C API)
    const std::string req = std::format("POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Type: application/json\r\n"
                                        "Authorization: Bearer {}\r\nContent-Length: {}\r\n\r\n{}",
                                        w.app->port(), secret, kStreamBody.size(), kStreamBody);
    REQUIRE(::send(fd, req.data(), static_cast<int>(req.size()), 0) == static_cast<int>(req.size()));
    std::string got;
    std::array<char, 4096> buf{};
    for (int i = 0; i < 50 && got.find("Hello there") == std::string::npos; ++i) {
        const int n = ::recv(fd, buf.data(), static_cast<int>(buf.size()), 0);
        if (n <= 0) break;
        got.append(buf.data(), static_cast<std::size_t>(n));
    }
    CHECK(got.find("Hello there") != std::string::npos);
    CHECK(got.find("[DONE]") == std::string::npos);
    ::closesocket(fd);   // the client goes away mid-stream
    ::WSACleanup();
#else
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(w.app->port());
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0);   // sockaddr cast (C API)
    const std::string req = std::format("POST /v1/chat/completions HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Type: application/json\r\n"
                                        "Authorization: Bearer {}\r\nContent-Length: {}\r\n\r\n{}",
                                        w.app->port(), secret, kStreamBody.size(), kStreamBody);
    REQUIRE(::send(fd, req.data(), req.size(), 0) == static_cast<ssize_t>(req.size()));
    std::string got;
    std::array<char, 4096> buf{};
    for (int i = 0; i < 50 && got.find("Hello there") == std::string::npos; ++i) {
        const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n <= 0) break;
        got.append(buf.data(), static_cast<std::size_t>(n));
    }
    CHECK(got.find("Hello there") != std::string::npos);
    CHECK(got.find("[DONE]") == std::string::npos);
    ::close(fd);   // the client goes away mid-stream
#endif
    bool stopped = false;
    for (int i = 0; i < 50 && !stopped; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        stopped = w.runner->stops->load() > 0;
    }
    CHECK(stopped);                                   // the agent run was stopped
    CHECK_EQ(w.store().requests_today(kid), 1);       // the request stays counted
    w.runner->hold = false;
    CHECK_EQ(v1(w, secret, kStreamBody).status, 200);  // nothing left busy or stuck
}

TEST(sign_caps_every_lifetime_at_twelve_hours) {
    World w("sign-cap");
    REQUIRE(w.app->ok());
    auto [secret, kid] = publish_key(w);
    auto key = w.store().key_row(kid);
    REQUIRE(key && *key);
    const double before = w.store().now();
    auto t = w.store().sign("ws", **key, 30 * 86400.0, std::string_view("visitor-0000000001"));
    REQUIRE(t.has_value());
    CHECK(t->second <= static_cast<std::int64_t>(before) + 12 * 3600 + 2);
    CHECK(t->second >= static_cast<std::int64_t>(before) + 12 * 3600 - 2);
    auto boot = w.store().sign("wb", **key, 1e12);
    REQUIRE(boot.has_value());
    CHECK(boot->second <= static_cast<std::int64_t>(before) + 12 * 3600 + 2);
}

TEST(lanserve_reports_listen_info_not_the_host_header) {
    World w("lan-listen", "local");
    REQUIRE(w.app->ok());
    const std::uint16_t main = w.app->port();
    auto st = w.app->get("/api/lanserve", "X-Forwarded-Host: evil.example\r\n");
    REQUIRE(st.status == 200);
    CHECK_EQ(st.json()["main_port"].int_or(-1), static_cast<std::int64_t>(main));
    // a Host naming another port (still loopback, so the main listener accepts it) changes nothing
    auto forged = testing::http_request(main, "GET", "/api/lanserve", {}, "Host: 127.0.0.1:18999\r\n", false);
    if (forged.status == 200) CHECK_EQ(forged.json()["main_port"].int_or(-1), static_cast<std::int64_t>(main));
    CHECK_EQ(testing::http_request(main, "PUT", "/api/lanserve", R"({"port":18999})",
                                   "Host: 127.0.0.1:18999\r\nContent-Type: application/json\r\n", false).status == 400,
             false);   // 18999 is not the main port, whatever Host says
    auto own = testing::http_request(main, "PUT", "/api/lanserve", std::format(R"({{"port":{}}})", main),
                                     "Host: 127.0.0.1:18999\r\nContent-Type: application/json\r\n", false);
    CHECK_EQ(own.status, 400);
    CHECK(own.body.find("Astrala's own port") != std::string::npos);
    // On the LAN listener a forged Host is refused before anything, so it can never make a foreign Origin "same origin".
    (void)w.app->post("/api/publish/ag_a/publish", "{}");
    (void)w.app->post("/api/publish/ag_a/keys", R"({"kind":"page"})");
    auto on = w.app->put("/api/lanserve", R"({"enabled":true,"port":18953,"interface":"127.0.0.1"})");
    REQUIRE(on.status == 200);
    auto evil = testing::http_request(18953, "POST", "/api/pub/session", "{}",
                                      "Host: evil.example:18953\r\nOrigin: http://evil.example:18953\r\nContent-Type: application/json\r\n", false);
    CHECK_EQ(evil.status, 403);
    CHECK(evil.body.find("Unexpected Host header.") != std::string::npos);
    auto page = testing::http_request(18953, "GET", "/a/shop-helper", {}, "Host: 127.0.0.1:18953\r\n", false);
    std::smatch m;
    REQUIRE(std::regex_search(page.body, m, std::regex("(wb_[A-Za-z0-9_.\\-]+)")));
    auto cross = testing::http_request(18953, "POST", "/api/pub/session", "{}",
                                       std::format("Host: 127.0.0.1:18953\r\nOrigin: http://evil.example:18953\r\n{}Content-Type: application/json\r\n", bearer(m[1].str())), false);
    CHECK_EQ(cross.status, 403);
    auto same = testing::http_request(18953, "POST", "/api/pub/session", "{}",
                                      std::format("Host: 127.0.0.1:18953\r\nOrigin: http://127.0.0.1:18953\r\n{}Content-Type: application/json\r\n", bearer(m[1].str())), false);
    CHECK_EQ(same.status, 200);
    (void)w.app->put("/api/lanserve", R"({"enabled":false})");
}
