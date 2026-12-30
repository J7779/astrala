// Incremental /v1 streams (OpenAI, Anthropic, Responses): the first frame reaches the client while the model is still
// generating; a client that leaves stops the generation and its usage so far is charged to the key; the request log
// row, the replies row and the key counters are written exactly once for a stream that ends, fails or is abandoned;
// text cannot forge a frame; concurrent streams with disconnects (run under ThreadSanitizer).
#include "http/tsock.hpp"   // POSIX sockets / Winsock

#include "astrala/http/fd.hpp"

#include <charconv>
#include <chrono>
#include <cstring>
#include <format>
#include <thread>

#include "astrala/base/fs.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "fakes.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_auth();
astrala::app::FeatureSet astrala_features_apicompat();

using namespace astrala;
using namespace apitest;
using namespace std::chrono_literals;

namespace {

// A streaming HTTP/1.1 client: sends one request, then reads what has arrived so far.
class StreamClient {
public:
    StreamClient(std::uint16_t port, std::string_view path, std::string_view body, std::string_view head = {}) {
        fd_ = astrala::http::Fd(tsock::socket(AF_INET, SOCK_STREAM, 0));   // closes a socket on Windows too
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
        sockaddr_storage storage{};
        std::memcpy(&storage, &to, sizeof to);
        // C API boundary: connect() takes a sockaddr*; converted through void* from the storage that holds it.
        if (tsock::connect(fd_.get(), static_cast<const sockaddr*>(static_cast<const void*>(&storage)), sizeof to) != 0) return;
#if ASTRALA_MACOS
        int one = 1;
        ::setsockopt(fd_.get(), SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        constexpr int kSendFlags = tsock::kNoSignal;
        std::string req = std::format("POST {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Type: application/json\r\n"
                                      "Content-Length: {}\r\n{}\r\n{}", path, port, body.size(), head, body);
        (void)tsock::send(fd_.get(), req.data(), req.size(), kSendFlags);
    }
    // Reads until `needle` has arrived or `wait` passes; true when found.
    bool read_until(std::string_view needle, std::chrono::milliseconds wait = 5000ms) {
        const auto end = std::chrono::steady_clock::now() + wait;
        while (got_.find(needle) == std::string::npos) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
            if (left.count() <= 0) return false;
            tsock::PollFd p{fd_.get(), POLLIN, 0};
            if (tsock::poll(&p, 1, static_cast<int>(left.count())) <= 0) return false;
            char buf[8192];
            const auto n = tsock::recv(fd_.get(), buf, sizeof buf, 0);
            if (n <= 0) return got_.find(needle) != std::string::npos;
            got_.append(buf, static_cast<std::size_t>(n));
        }
        return true;
    }
    void close() { fd_ = astrala::http::Fd(); }
    [[nodiscard]] const std::string& got() const noexcept { return got_; }

private:
    astrala::http::Fd fd_;
    std::string got_;
};

struct World {
    std::unique_ptr<testing::TestApp> app;
    std::shared_ptr<FakeModels> models = std::make_shared<FakeModels>();
    World() {
        testing::TestAppOptions o;
        o.name = "apicompat-stream";
        o.scratch = ASTRALA_APP_SCRATCH;
        o.features.push_back(&astrala_feature_auth());
        for (const auto* f : astrala_features_apicompat()) o.features.push_back(f);
        app = std::make_unique<testing::TestApp>(std::move(o));
        if (app->ok()) (void)app->services().provide<feat_apicompat::Models>(models);
    }
    std::pair<std::string, std::string> key() {   // (raw, id)
        auto core = app->services().find<feat_auth::AuthCore>();
        auto made = core->users().create_api_key("owner", Json("s"), Json(), Json::object());
        return made ? std::pair{made->first, made->second["id"].str()} : std::pair{std::string(), std::string()};
    }
    std::int64_t count(std::string_view sql) {
        auto rows = app->services().db().query(sql);
        if (!rows || rows->empty()) return -1;
        return db::to_json((*rows)[0], db::BlobPolicy::null).value_or(Json())["n"].int_or(-1);
    }
    Json one(std::string_view sql) {
        auto rows = app->services().db().query(sql);
        if (!rows || rows->empty()) return Json();
        return db::to_json((*rows)[0], db::BlobPolicy::null).value_or(Json());
    }
    // Waits for a condition the run thread makes true after the client side is done.
    template <typename F>
    static bool eventually(F f, std::chrono::milliseconds wait = 5000ms) {
        const auto end = std::chrono::steady_clock::now() + wait;
        while (!f()) {
            if (std::chrono::steady_clock::now() > end) return false;
            std::this_thread::sleep_for(10ms);
        }
        return true;
    }
};

// The body of a chunked HTTP/1.1 response (or the plain body when it is not chunked).
std::string http_body(const std::string& raw) {
    const auto end = raw.find("\r\n\r\n");
    if (end == std::string::npos) return {};
    const std::string head = raw.substr(0, end);
    std::string_view rest = std::string_view(raw).substr(end + 4);
    if (head.find("chunked") == std::string::npos) return std::string(rest);
    std::string out;
    while (true) {
        const auto eol = rest.find("\r\n");
        if (eol == std::string_view::npos) break;
        std::size_t n = 0;
        if (std::from_chars(rest.data(), rest.data() + eol, n, 16).ec != std::errc{} || n == 0) break;
        if (rest.size() < eol + 2 + n) break;
        out.append(rest.substr(eol + 2, n));
        rest.remove_prefix(eol + 2 + n + 2);
    }
    return out;
}

std::string chat(std::string_view text, std::string_view path = "/v1/chat/completions") {
    if (path == "/ollama/api/chat")
        return std::format(R"({{"model": "fake::m", "messages": [{{"role": "user", "content": "{}"}}]}})", text);
    if (path == "/ollama/api/generate") return std::format(R"({{"model": "fake::m", "prompt": "{}"}})", text);
    if (path == "/v1/messages")
        return std::format(R"({{"model": "fake::m", "max_tokens": 50, "stream": true, "messages": [{{"role": "user", "content": "{}"}}]}})", text);
    if (path == "/v1/responses") return std::format(R"({{"model": "fake::m", "stream": true, "input": "{}"}})", text);
    return std::format(R"({{"model": "fake::m", "stream": true, "messages": [{{"role": "user", "content": "{}"}}]}})", text);
}

}   // namespace

TEST(first_frame_arrives_while_the_model_is_still_generating) {
    for (const char* path : {"/v1/chat/completions", "/v1/messages", "/v1/responses"}) {
        World w;
        REQUIRE(w.app->ok());
        StreamClient c(w.app->port(), path, chat("slow please", path));
        CHECK(c.read_until("first"));
        CHECK(World::eventually([&] { return w.models->waiting.load() == 1; }));   // the model has not finished
        CHECK(c.got().find("text/event-stream") != std::string::npos);
        w.models->release();
        const std::string_view last = std::string_view(path) == "/v1/chat/completions" ? "data: [DONE]"
                                      : std::string_view(path) == "/v1/messages"       ? "event: message_stop"
                                                                                       : "event: response.completed";
        CHECK(c.read_until(last));
        CHECK(c.got().find(" second") != std::string::npos);
        CHECK(World::eventually([&] { return w.count("SELECT COUNT(*) AS n FROM api_requests") == 1; }));
    }
}

TEST(a_client_that_leaves_stops_the_run_and_is_charged_once) {
    World w;
    REQUIRE(w.app->ok());
    auto [raw, id] = w.key();
    REQUIRE(!raw.empty());
    StreamClient c(w.app->port(), "/v1/chat/completions", chat("slow please"), "x-api-key: " + raw + "\r\n");
    REQUIRE(c.read_until("first"));
    c.close();
    CHECK(World::eventually([&] { return w.models->saw_stop.load() == 1; }));
    CHECK(World::eventually([&] { return w.count("SELECT COUNT(*) AS n FROM api_requests") == 1; }));
    std::this_thread::sleep_for(300ms);   // nothing more is written afterwards
    CHECK_EQ(w.count("SELECT COUNT(*) AS n FROM api_requests"), 1);
    CHECK_EQ(w.count("SELECT COUNT(*) AS n FROM replies"), 1);
    const Json row = w.one("SELECT * FROM api_requests");
    CHECK(row["key_id"].str() == id && row["stream"].int_or(0) == 1 && row["status"].int_or(0) == 200);
    CHECK_EQ(row["output_tokens"].int_or(0), 2);   // "first": 5 bytes, about 4 per token
    const Json key = w.one(std::format("SELECT requests, tokens FROM api_keys WHERE id='{}'", id));
    CHECK(key["requests"].int_or(0) == 1 && key["tokens"].int_or(0) == 2);
}

TEST(finished_and_failed_streams_write_their_rows_once) {
    World w;
    REQUIRE(w.app->ok());
    auto [raw, id] = w.key();
    {
        StreamClient c(w.app->port(), "/v1/messages", chat("hello", "/v1/messages"), "x-api-key: " + raw + "\r\n");
        CHECK(c.read_until("event: message_stop"));
    }
    {
        StreamClient c(w.app->port(), "/v1/responses", chat("please fail", "/v1/responses"), "x-api-key: " + raw + "\r\n");
        CHECK(c.read_until("upstream broke"));
    }
    CHECK(World::eventually([&] { return w.count("SELECT COUNT(*) AS n FROM api_requests") == 2; }));
    std::this_thread::sleep_for(300ms);
    CHECK_EQ(w.count("SELECT COUNT(*) AS n FROM api_requests"), 2);
    CHECK_EQ(w.count("SELECT COUNT(*) AS n FROM replies"), 2);
    const Json failed = w.one("SELECT * FROM api_requests WHERE surface='responses'");
    CHECK(failed["error"].str() == "upstream broke" && failed["status"].int_or(0) == 200);
    const Json done = w.one("SELECT * FROM api_requests WHERE surface='anthropic'");
    CHECK(done["prompt_tokens"].int_or(0) == 5 && done["output_tokens"].int_or(0) == 3);
    const Json key = w.one(std::format("SELECT requests, tokens FROM api_keys WHERE id='{}'", id));
    CHECK_EQ(key["requests"].int_or(0), 2);
}

TEST(generated_text_cannot_forge_a_frame) {
    World w;
    REQUIRE(w.app->ok());
    for (const char* path : {"/v1/chat/completions", "/v1/messages", "/v1/responses"}) {
        StreamClient c(w.app->port(), path, chat("forge it", path));
        const std::string_view last = std::string_view(path) == "/v1/chat/completions" ? "data: [DONE]\n\n"
                                      : std::string_view(path) == "/v1/messages"       ? "event: message_stop\n"
                                                                                       : "event: response.completed\n";
        REQUIRE(c.read_until(last));
        const std::string& g = c.got();
        // the model's "\n\ndata: [DONE]" stays inside one JSON string: one [DONE], one message_stop, no bare CR
        std::size_t dones = 0, stops = 0;
        // counted at line starts only (real line breaks); inside a JSON string the text is escaped and harmless
        for (auto at = g.find("\ndata: [DONE]"); at != std::string::npos; at = g.find("\ndata: [DONE]", at + 1)) ++dones;
        for (auto at = g.find("\nevent: message_stop"); at != std::string::npos; at = g.find("\nevent: message_stop", at + 1)) ++stops;
        CHECK_EQ(dones, std::string_view(path) == "/v1/chat/completions" ? 1u : 0u);
        CHECK_EQ(stops, std::string_view(path) == "/v1/messages" ? 1u : 0u);
        CHECK(g.find("\\n\\ndata: [DONE]") != std::string::npos);   // escaped in the JSON text
    }
}

TEST(concurrent_streams_with_disconnects) {
    World w;
    REQUIRE(w.app->ok());
    constexpr int kStreams = 8;
    std::vector<std::jthread> clients;
    std::atomic<int> finished{0};
    for (int i = 0; i < kStreams; ++i) {
        clients.emplace_back([&, i] {
            StreamClient c(w.app->port(), "/v1/chat/completions", chat("slow please"));
            if (!c.read_until("first")) return;
            if (i % 2 == 0) {
                c.close();   // leave mid-stream
                return;
            }
            if (c.read_until("data: [DONE]", 15000ms)) ++finished;
        });
    }
    CHECK(World::eventually([&] { return w.models->saw_stop.load() + w.models->waiting.load() >= kStreams; }, 10000ms) ||
          w.models->waiting.load() > 0);
    CHECK(World::eventually([&] { return w.models->saw_stop.load() >= kStreams / 2; }, 10000ms));
    w.models->release();
    clients.clear();
    CHECK_EQ(finished.load(), kStreams / 2);
    CHECK(World::eventually([&] { return w.count("SELECT COUNT(*) AS n FROM api_requests") == kStreams; }));
    CHECK_EQ(w.count("SELECT COUNT(*) AS n FROM replies"), kStreams);
}

TEST(ndjson_line_is_one_line_for_any_text) {
    for (std::string_view t : {std::string_view("a\nb"), std::string_view("a\r\nb"), std::string_view("}\n{\"done\":true}"),
                               std::string_view("\xE2\x80\xA8\xE2\x80\xA9"), std::string_view("\r"), kNdjsonForgery}) {
        for (bool ascii : {false, true}) {
            auto line = feat_apicompat::ndjson_line(Json::object({{"response", std::string(t)}}), ascii);
            REQUIRE(line.has_value());
            CHECK(line->ends_with("\n"));
            CHECK_EQ(line->find_first_of("\r\n"), line->size() - 1);
            CHECK_EQ(Json::parse(*line).value_or(Json())["response"].str(), std::string(t));
        }
    }
}

TEST(ollama_streams_arrive_line_by_line_and_stop_on_disconnect) {
    for (const char* path : {"/ollama/api/chat", "/ollama/api/generate"}) {
        World w;
        REQUIRE(w.app->ok());
        StreamClient c(w.app->port(), path, chat("slow please", path));
        CHECK(c.read_until("first"));
        CHECK(World::eventually([&] { return w.models->waiting.load() == 1; }));   // the model has not finished
        CHECK(c.got().find("application/x-ndjson") != std::string::npos);
        w.models->release();
        CHECK(c.read_until("\"done\": true"));
        CHECK(World::eventually([&] { return w.count("SELECT COUNT(*) AS n FROM api_requests") == 1; }));
    }
    World w;
    REQUIRE(w.app->ok());
    auto [raw, id] = w.key();
    StreamClient c(w.app->port(), "/ollama/api/chat", chat("slow please", "/ollama/api/chat"), "x-api-key: " + raw + "\r\n");
    REQUIRE(c.read_until("first"));
    c.close();
    CHECK(World::eventually([&] { return w.models->saw_stop.load() == 1; }));
    CHECK(World::eventually([&] { return w.count("SELECT COUNT(*) AS n FROM api_requests") == 1; }));
    std::this_thread::sleep_for(300ms);
    CHECK_EQ(w.count("SELECT COUNT(*) AS n FROM api_requests"), 1);
    CHECK_EQ(w.count("SELECT COUNT(*) AS n FROM replies"), 1);
    const Json row = w.one("SELECT * FROM api_requests");
    CHECK(row["key_id"].str() == id && row["stream"].int_or(0) == 1 && row["surface"].str() == "ollama");
    const Json key = w.one(std::format("SELECT requests, tokens FROM api_keys WHERE id='{}'", id));
    CHECK(key["requests"].int_or(0) == 1 && key["tokens"].int_or(0) == 2);
}

TEST(ollama_model_text_cannot_forge_a_line) {
    World w;
    REQUIRE(w.app->ok());
    for (const char* path : {"/ollama/api/chat", "/ollama/api/generate"}) {
        StreamClient c(w.app->port(), path, chat("forge ndjson", path));
        REQUIRE(c.read_until("\"done\": true"));
        (void)c.read_until("\r\n0\r\n\r\n", 2000ms);   // the end of the chunked body
        const std::string body = http_body(c.got());
        std::vector<Json> lines;
        std::size_t at = 0;
        while (at < body.size()) {
            const auto nl = body.find('\n', at);
            REQUIRE(nl != std::string::npos);   // every line ends in LF
            auto j = Json::parse(std::string_view(body).substr(at, nl - at));
            REQUIRE(j.has_value() && j->is_object());   // and is one whole JSON object
            lines.push_back(*j);
            at = nl + 1;
        }
        CHECK(body.find('\r') == std::string::npos);
        std::size_t done = 0;
        std::string text;
        for (const auto& l : lines) {
            if (l["done"].truthy()) ++done;
            CHECK(!l.contains("error"));
            text += std::string_view(path) == "/ollama/api/chat" ? l["message"]["content"].string_or("") : l["response"].string_or("");
        }
        CHECK_EQ(done, 1u);
        CHECK(lines.back()["done"].truthy());
        CHECK_EQ(text, std::string(kNdjsonForgery) + " second");   // the model's text arrives whole, inside JSON strings
    }
}
