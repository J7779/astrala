// Streaming against upstream fakes: the test kit's port of tests/fake_openai_server.py (request shapes from its BODIES, via fake_upstream.cpp)
// and hostile raw-socket servers (never-ending stream, oversized line, invalid UTF-8, wrong content type, slow drip,
// early close, redirect to a private address), plus the SSRF rules for configured endpoints. Ports 18450-18499.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "astrala/feat_providers/openai_compat.hpp"
#include "astrala/feat_providers/pool.hpp"
#include "astrala/netclient/jsonhttp.hpp"
#include "netclient/support.hpp"
#include "test.hpp"

using astrala::Json;
namespace app = astrala::app;
namespace fp = astrala::feat_providers;
using namespace std::chrono_literals;

namespace {

constexpr std::uint16_t kOllama = 18451, kLmstudio = 18452, kCustom = 18453, kBodies = 18454;

struct Events {
    std::vector<app::ProviderEvent> all;
    [[nodiscard]] std::string text(app::ProviderEvent::Kind k = app::ProviderEvent::Kind::text) const {
        std::string out;
        for (const auto& e : all)
            if (e.kind == k) out += e.text;
        return out;
    }
    [[nodiscard]] int count(app::ProviderEvent::Kind k) const {
        return static_cast<int>(std::ranges::count_if(all, [&](const auto& e) { return e.kind == k; }));
    }
    [[nodiscard]] const app::ProviderEvent& last() const { return all.back(); }
    // Exactly one terminal event, and it is the last one.
    [[nodiscard]] bool well_ended() const {
        const int terminal = count(app::ProviderEvent::Kind::done) + count(app::ProviderEvent::Kind::error);
        return terminal == 1 && !all.empty() &&
               (all.back().kind == app::ProviderEvent::Kind::done || all.back().kind == app::ProviderEvent::Kind::error);
    }
};

app::ProviderSink collect(Events& ev, int stop_after = -1) {
    return [&ev, stop_after](const app::ProviderEvent& e) {
        ev.all.push_back(e);
        return stop_after < 0 || static_cast<int>(ev.all.size()) < stop_after;
    };
}

Json user_messages(const std::string& text) {
    Json m = Json::array();
    m.push_back(Json::object({{"role", "user"}, {"content", text}}));
    return m;
}

Json tools_grep() {
    Json t = Json::array();
    t.push_back(Json::parse(R"({"type":"function","function":{"name":"list_dir","parameters":{"type":"object","properties":{"path":{"type":"string"}}}}})").value());
    return t;
}

// The upstream fakes (fake_upstream.cpp, built with the test kit), started once for the whole test run (killed at
// exit). Without the test kit in the build there is no fake and the tests that need it fail.
struct Upstream {
    std::unique_ptr<nt::Child> child;
    bool ok = false;
    Upstream() {
        const std::string program = ASTRALA_FP_FAKE_UPSTREAM;
        if (program.empty()) {
            std::fprintf(stderr, "fake upstream not built: configure with src/http_suite (the test kit)\n");
            return;
        }
        child = std::make_unique<nt::Child>(std::vector<std::string>{program, std::to_string(kOllama), std::to_string(kLmstudio),
                                                                     std::to_string(kCustom), std::to_string(kBodies)});
        ok = nt::wait_port(kOllama) && nt::wait_port(kLmstudio) && nt::wait_port(kCustom) && nt::wait_port(kBodies);
    }
};

Upstream& upstream() {
    static Upstream u;
    return u;
}

Json bodies() {
    auto c = fp::endpoint_client(std::format("http://127.0.0.1:{}", kBodies));
    if (!c) return Json::array();
    auto r = astrala::netclient::get_json(**c, std::format("http://127.0.0.1:{}/bodies", kBodies));
    return r ? r->body : Json::array();
}

void reset_bodies() {
    auto c = fp::endpoint_client(std::format("http://127.0.0.1:{}", kBodies));
    if (c) (void)astrala::netclient::post_json(**c, std::format("http://127.0.0.1:{}/reset", kBodies), Json::object());
}

std::shared_ptr<fp::OpenAICompatProvider> remote(std::string kind, std::uint16_t port, std::string key = "") {
    fp::OpenAICompatProvider::Options o;
    o.id = kind == "custom" ? "custom-test" : kind;
    o.kind = kind;
    o.label = kind;
    o.base_url = kind == "custom" ? std::format("http://127.0.0.1:{}/v1", port) : std::format("http://127.0.0.1:{}", port);
    o.api_key = std::move(key);
    return std::make_shared<fp::OpenAICompatProvider>(std::move(o));
}

fp::StreamConfig config_for(std::uint16_t port) {
    fp::StreamConfig c;
    c.client = fp::endpoint_client(std::format("http://127.0.0.1:{}", port)).value();
    return c;
}

std::string sse(const Json& delta, const char* finish = nullptr) {
    Json choice = Json::object({{"index", 0}, {"delta", delta}, {"finish_reason", finish ? Json(finish) : Json()}});
    Json choices = Json::array();
    choices.push_back(std::move(choice));
    return "data: " + Json::object({{"choices", std::move(choices)}}).dump() + "\n\n";
}

std::string head(std::string_view type = "text/event-stream") {
    return std::format("HTTP/1.1 200 OK\r\nContent-Type: {}\r\nConnection: close\r\n\r\n", type);
}

}   // namespace

// ---------------------------------------------------------------------------------------- the Python fakes

TEST(stream_custom_endpoint_text_reasoning_usage_and_request_shape) {
    REQUIRE(upstream().ok);
    reset_bodies();
    auto p = remote("custom", kCustom, "test-key");
    CHECK(p->detect({})["available"] == Json(true));   // list_models answers [] until detect() saw the server
    auto models = p->list_models({});
    REQUIRE(models.has_value());
    CHECK(models->size() >= 1);
    Events ev;
    p->stream("fake-native", app::ChatRequest{user_messages("hi"), Json(), Json::object({{"temperature", 0.3}, {"max_tokens", 50}})},
              collect(ev), {});
    CHECK(ev.well_ended());
    CHECK_EQ(ev.text(), std::string("Hello from fake-native on custom. "));
    CHECK_EQ(ev.text(app::ProviderEvent::Kind::reasoning), std::string("Native reasoning text."));
    CHECK(ev.last().kind == app::ProviderEvent::Kind::done);
    const Json b = bodies();
    REQUIRE(b.size() >= 1);
    const Json& last = b[b.size() - 1];
    CHECK_EQ(last["path"].str(), std::string("/v1/chat/completions"));
    CHECK(last["stream"] == Json(true));
    CHECK(last["temperature"].double_or(0) == 0.3);
    for (const auto& [k, v] : last.members())   // the custom fake answers 400 to anything else
        CHECK(k == "kind" || k == "path" || k == "model" || k == "stream" || k == "tools" || k == "temperature" ||
              k == "top_p" || k == "max_tokens" || k.starts_with("_"));
}

TEST(stream_custom_endpoint_wrong_key_is_an_error) {
    REQUIRE(upstream().ok);
    auto p = remote("custom", kCustom, "wrong-key");
    Events ev;
    p->stream("fake-native", app::ChatRequest{user_messages("hi"), Json(), Json::object()}, collect(ev), {});
    CHECK(ev.well_ended());
    CHECK(ev.last().kind == app::ProviderEvent::Kind::error);
}

TEST(stream_tool_call_deltas_assemble_into_one_call) {
    REQUIRE(upstream().ok);
    auto p = remote("lmstudio", kLmstudio);
    Events ev;
    p->stream("fake-native", app::ChatRequest{user_messages("list it"), tools_grep(), Json::object()}, collect(ev), {});
    CHECK(ev.well_ended());
    REQUIRE(ev.count(app::ProviderEvent::Kind::tool_call) == 1);
    for (const auto& e : ev.all) {
        if (e.kind != app::ProviderEvent::Kind::tool_call) continue;
        CHECK_EQ(e.call_name, std::string("list_dir"));
        CHECK(e.arguments == Json::object({{"path", "."}}));
        CHECK_EQ(e.call_id, std::string("call_fake1"));
    }
    CHECK_EQ(ev.last().stats.finish_reason, std::string("tool_calls"));
}

TEST(stream_tag_style_model_splits_reasoning_and_tool_calls) {
    REQUIRE(upstream().ok);
    auto p = remote("lmstudio", kLmstudio);
    Events ev;
    p->stream("fake-tags", app::ChatRequest{user_messages("list it"), tools_grep(), Json::object()}, collect(ev), {});
    CHECK(ev.well_ended());
    CHECK_EQ(ev.text(app::ProviderEvent::Kind::reasoning), std::string("Tag style reasoning here."));
    CHECK_EQ(ev.count(app::ProviderEvent::Kind::tool_call), 1);
    Events plain;
    p->stream("fake-tags", app::ChatRequest{user_messages("hello"), Json(), Json::object()}, collect(plain), {});
    CHECK_EQ(plain.text(), std::string("Hello from fake-tags on lmstudio."));
}

TEST(stream_ollama_native_think_num_ctx_and_retry_without_think) {
    REQUIRE(upstream().ok);
    reset_bodies();
    auto p = remote("ollama", kOllama);
    CHECK(p->detect({})["available"] == Json(true));
    auto models = p->list_models({});
    REQUIRE(models.has_value());
    CHECK(models->size() >= 2);
    Events ev;
    p->stream("fake-native", app::ChatRequest{user_messages("hi"), Json(), Json::object({{"context", 4096}, {"keep_alive", 300}, {"reasoning", "high"}})},
              collect(ev), {});
    CHECK(ev.well_ended());
    CHECK(ev.text().find("Hello from fake-native on ollama.") != std::string::npos);
    const Json b = bodies();
    REQUIRE(b.size() >= 1);
    const Json& last = b[b.size() - 1];
    CHECK_EQ(last["path"].str(), std::string("/api/chat"));
    CHECK(last["options"]["num_ctx"] == Json(4096));
    CHECK(!last.contains("think") || !last["think"].truthy());   // the model has no thinking capability
}

TEST(stream_stop_while_streaming_reports_cancelled) {
    REQUIRE(upstream().ok);
    auto p = remote("lmstudio", kLmstudio);
    Events ev;
    std::stop_source stop;
    std::jthread t([&] { p->stream("fake-native", app::ChatRequest{user_messages("think slowly"), Json(), Json::object()}, collect(ev), stop.get_token()); });
    std::this_thread::sleep_for(300ms);
    const auto t0 = std::chrono::steady_clock::now();
    stop.request_stop();
    t.join();
    CHECK(std::chrono::steady_clock::now() - t0 < 2s);
    CHECK(ev.well_ended());
    CHECK(ev.last().kind == app::ProviderEvent::Kind::done);
    CHECK(ev.last().stats.cancelled);
}

TEST(stream_consumer_gone_stops_reading) {
    REQUIRE(upstream().ok);
    auto p = remote("lmstudio", kLmstudio);
    Events ev;
    const auto t0 = std::chrono::steady_clock::now();
    p->stream("fake-native", app::ChatRequest{user_messages("think slowly"), Json(), Json::object()}, collect(ev, 2), {});
    CHECK(std::chrono::steady_clock::now() - t0 < 1500ms);   // 25 slow steps would take 2 s
    CHECK(ev.all.size() <= 3U);
}

TEST(stream_pool_fails_over_from_a_dead_backend) {
    REQUIRE(upstream().ok);
    app::BackendConfig b;
    b.model = "fake-native";
    b.urls = {"http://127.0.0.1:18459/v1", std::format("http://127.0.0.1:{}/v1", kLmstudio)};
    fp::PoolProvider pool({b}, {});
    Events ev;
    pool.stream("fake-native", app::ChatRequest{user_messages("hi"), Json(), Json::object()}, collect(ev), {});
    CHECK(ev.well_ended());
    CHECK_EQ(ev.text(), std::string("Hello from fake-native on lmstudio. "));
    CHECK_EQ(pool.failovers(), 1);
}

// The capabilities of /api/show decide about images; the name is only a guess for servers that do not tell.
TEST(ollama_vision_comes_from_show) {
    nt::RawServer srv(18479, [](nt::Conn& c) {
        const std::string req = c.read_request();
        std::string body = "{}";
        if (req.find("/api/tags") != std::string::npos)
            body = R"({"models": [{"name": "muse-glimmer:30b"}, {"name": "text-vision:1b"}, {"name": "old-llava:7b"}, {"name": "old:7b"}]})";
        else if (req.find("/api/show") != std::string::npos && req.find("muse-glimmer:30b") != std::string::npos)
            body = R"({"capabilities": ["completion", "vision", "tools"]})";
        else if (req.find("/api/show") != std::string::npos && req.find("text-vision:1b") != std::string::npos)
            body = R"({"capabilities": ["completion"]})";
        else if (req.find("/api/show") != std::string::npos)
            body = R"({"template": "{{ .Prompt }}"})";   // before Ollama reported capabilities
        (void)c.send(std::format("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}", body.size(), body));
    });
    auto p = remote("ollama", 18479);
    REQUIRE(p->detect({})["available"] == Json(true));
    REQUIRE(p->list_models({}).has_value());
    CHECK(!p->supports_vision("muse-glimmer:30b"));   // nothing asked yet: the name says nothing
    for (const char* m : {"muse-glimmer:30b", "text-vision:1b", "old-llava:7b", "old:7b"}) CHECK(p->load(m, std::nullopt).has_value());
    CHECK(p->supports_vision("muse-glimmer:30b"));
    CHECK(!p->supports_vision("text-vision:1b"));
    CHECK(p->supports_vision("old-llava:7b"));
    CHECK(!p->supports_vision("old:7b"));
    const auto listed = p->list_models({});   // the list says the same from now on
    REQUIRE(listed.has_value() && listed->size() == 4u);
    CHECK((*listed)[0]["vision"] == Json(true) && (*listed)[1]["vision"] == Json(false) && (*listed)[2]["vision"] == Json(true));
}

// ---------------------------------------------------------------------------------------- hostile upstreams

TEST(hostile_never_ending_stream_is_cancellable) {
    nt::RawServer srv(18460, [](nt::Conn& c) {
        (void)c.read_request();
        if (!c.send(head())) return;
        while (c.send(sse(Json::object({{"content", "x"}}))) && c.pause(5ms)) {}
    });
    Events ev;
    std::stop_source stop;
    std::jthread t([&] { fp::chat_stream(config_for(18460), "http://127.0.0.1:18460/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), stop.get_token()); });
    std::this_thread::sleep_for(300ms);
    stop.request_stop();
    t.join();
    CHECK(ev.well_ended());
    CHECK(ev.last().stats.cancelled);
    CHECK(!ev.text().empty());
}

TEST(hostile_oversized_line_is_an_error_not_a_buffer) {
    nt::RawServer srv(18461, [](nt::Conn& c) {
        (void)c.read_request();
        if (!c.send(head())) return;
        const std::string chunk(64 * 1024, 'a');
        (void)c.send("data: ");
        for (int i = 0; i < 100 && c.send(chunk); ++i) {}   // 6.4 MiB without a newline
    });
    Events ev;
    fp::chat_stream(config_for(18461), "http://127.0.0.1:18461/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), {});
    CHECK(ev.well_ended());
    CHECK(ev.last().kind == app::ProviderEvent::Kind::error);
}

TEST(hostile_invalid_utf8_is_repaired) {
    nt::RawServer srv(18462, [](nt::Conn& c) {
        (void)c.read_request();
        (void)c.send(head());
        (void)c.send("data: {\"choices\":[{\"delta\":{\"content\":\"ok \xff\xfe bad \xc3\"}}]}\n\n");
        (void)c.send(sse(Json::object(), "stop"));
        (void)c.send("data: [DONE]\n\n");
    });
    Events ev;
    fp::chat_stream(config_for(18462), "http://127.0.0.1:18462/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), {});
    CHECK(ev.well_ended());
    const std::string t = ev.text();
    CHECK(t.starts_with("ok "));
    CHECK(Json(t).dump().find("\\u") != std::string::npos || t.find("\xEF\xBF\xBD") != std::string::npos);
}

TEST(hostile_wrong_content_type_ends_cleanly) {
    nt::RawServer srv(18463, [](nt::Conn& c) {
        (void)c.read_request();
        (void)c.send(head("text/html"));
        (void)c.send("<html><body>not a stream</body></html>");
    });
    Events ev;
    fp::chat_stream(config_for(18463), "http://127.0.0.1:18463/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), {});
    CHECK(ev.well_ended());
    CHECK(ev.text().empty());
}

TEST(hostile_slow_drip_hits_the_stall_window) {
    nt::RawServer srv(18464, [](nt::Conn& c) {
        (void)c.read_request();
        (void)c.send(head());
        while (c.pause(400ms) && c.send(":")) {}   // one byte now and then: never enough progress
    });
    Events ev;
    auto cfg = config_for(18464);
    cfg.stall_window = 1s;
    const auto t0 = std::chrono::steady_clock::now();
    fp::chat_stream(cfg, "http://127.0.0.1:18464/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), {});
    CHECK(std::chrono::steady_clock::now() - t0 < 10s);
    CHECK(ev.well_ended());
    CHECK(ev.last().kind == app::ProviderEvent::Kind::error);
}

TEST(hostile_early_close_reports_the_drop) {
    nt::RawServer srv(18465, [](nt::Conn& c) {
        (void)c.read_request();
        (void)c.send("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: 100000\r\n\r\n");
        (void)c.send(sse(Json::object({{"content", "partial"}})));
    });
    Events ev;
    fp::chat_stream(config_for(18465), "http://127.0.0.1:18465/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), {});
    CHECK(ev.well_ended());
    CHECK_EQ(ev.text(), std::string("partial"));
    CHECK(ev.last().kind == app::ProviderEvent::Kind::error);
}

TEST(hostile_redirect_to_a_private_address_is_not_followed) {
    std::atomic<int> second{0};
    nt::RawServer target(18467, [&](nt::Conn& c) {
        ++second;
        (void)c.read_request();
        (void)c.send(head());
    });
    nt::RawServer srv(18466, [](nt::Conn& c) {
        (void)c.read_request();
        (void)c.send("HTTP/1.1 307 Temporary Redirect\r\nLocation: http://127.0.0.1:18467/v1/chat/completions\r\nContent-Length: 0\r\n\r\n");
    });
    Events ev;
    fp::chat_stream(config_for(18466), "http://127.0.0.1:18466/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), {});
    CHECK(ev.well_ended());
    CHECK(ev.last().kind == app::ProviderEvent::Kind::error);
    CHECK(ev.last().text.find("redirect") != std::string::npos);
    CHECK_EQ(second.load(), 0);
}

TEST(hostile_error_status_body_is_cut_and_reported) {
    nt::RawServer srv(18468, [](nt::Conn& c) {
        (void)c.read_request();
        const std::string body = R"({"error":{"message":")" + std::string(5000, 'e') + R"("}})";
        (void)c.send(std::format("HTTP/1.1 503 Busy\r\nContent-Type: application/json\r\nContent-Length: {}\r\n\r\n{}", body.size(), body));
    });
    Events ev;
    fp::chat_stream(config_for(18468), "http://127.0.0.1:18468/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), {});
    CHECK(ev.well_ended());
    CHECK(ev.last().text.starts_with("503 from the model server: "));
    CHECK(ev.last().text.size() < 700U);
}

TEST(hostile_connection_refused_message) {
    Events ev;
    fp::chat_stream(config_for(18469), "http://127.0.0.1:18469/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), {});
    CHECK(ev.well_ended());
    CHECK_EQ(ev.last().text, std::string("Could not connect to the model server. Is it running?"));
}

// ---------------------------------------------------------------------------------------- SSRF

TEST(ssrf_configured_endpoint_is_the_only_private_origin) {
    auto pol = fp::endpoint_policy("http://10.1.2.3:8000/v1");
    REQUIRE(pol.has_value());
    CHECK_EQ(pol->trusted_origins.size(), 1U);
    CHECK(!fp::endpoint_policy("ftp://10.1.2.3/").has_value());
    CHECK(!fp::endpoint_policy("not a url").has_value());
    // A client for one endpoint cannot reach another private address.
    nt::RawServer other(18470, [](nt::Conn& c) {
        (void)c.read_request();
        (void)c.send(head());
    });
    Events ev;
    auto cfg = config_for(18471);
    fp::chat_stream(cfg, "http://127.0.0.1:18470/v1/chat/completions", {}, Json::object({{"model", "m"}}), Json(), collect(ev), {});
    CHECK(ev.well_ended());
    CHECK(ev.last().kind == app::ProviderEvent::Kind::error);
    CHECK_EQ(other.connections(), 0);
}

TEST(ssrf_own_listener_is_refused_even_when_configured) {
    nt::RawServer self(18472, [](nt::Conn& c) {
        (void)c.read_request();
        (void)c.send(head());
    });
    astrala::netclient::own_listeners().add("127.0.0.1", 18472);
    Events ev;
    auto p = remote("custom", 18472, "k");
    p->stream("m", app::ChatRequest{user_messages("hi"), Json(), Json::object()}, collect(ev), {});
    astrala::netclient::own_listeners().remove("127.0.0.1", 18472);
    CHECK(ev.well_ended());
    CHECK(ev.last().kind == app::ProviderEvent::Kind::error);
    CHECK_EQ(self.connections(), 0);
}

// ---------------------------------------------------------------------------------------- audio input (audioin)

namespace {
std::filesystem::path media_dir() {
    const auto d = std::filesystem::path(ASTRALA_FP_SCRATCH) / "media";
    std::filesystem::remove_all(d);
    std::filesystem::create_directories(d / "u");
    return d;
}
void put(const std::filesystem::path& p, std::string_view bytes) { std::ofstream(p, std::ios::binary) << bytes; }
}   // namespace

TEST(audio_part_shapes_and_refusals) {
    const auto media = media_dir();
    put(media / "u" / "clip.wav", "RIFFfake");
    put(media / "u" / "song.MP3", "ID3");
    put(media / "u" / "notes.txt", "x");
    const auto outside = media.parent_path() / "outside.wav";
    put(outside, "RIFF");
    std::filesystem::remove(media / "u" / "link.wav");
    std::filesystem::create_symlink(outside, media / "u" / "link.wav");
    const std::string root = media.string();
    auto a = fp::audio_part("data:audio/wav;base64,UklGRg==", root);
    REQUIRE(a.has_value());
    CHECK(*a == Json::object({{"type", "input_audio"}, {"input_audio", Json::object({{"data", "UklGRg=="}, {"format", "wav"}})}}));
    CHECK(fp::audio_part("data:audio/mpeg;base64,AAAA", root).value()["input_audio"]["format"] == Json("mp3"));
    CHECK(fp::audio_part("data:audio/x-wav;base64,AAAA", root).value()["input_audio"]["format"] == Json("wav"));
    CHECK(!fp::audio_part("data:audio/ogg;base64,AAAA", root));
    CHECK(!fp::audio_part("data:audio/wav;base64,AA AA", root));
    CHECK(!fp::audio_part("data:audio/wav;base64,", root));
    const auto f = fp::audio_part((media / "u" / "clip.wav").string(), root);
    REQUIRE(f.has_value());
    CHECK((*f)["input_audio"]["data"] == Json("UklGRmZha2U="));
    CHECK((*f)["input_audio"]["format"] == Json("wav"));
    CHECK(fp::audio_part((media / "u" / "song.MP3").string(), root).value()["input_audio"]["format"] == Json("mp3"));
    CHECK(!fp::audio_part((media / "u" / "notes.txt").string(), root));
    CHECK(!fp::audio_part(outside.string(), root));
    CHECK(!fp::audio_part((media / "u" / "link.wav").string(), root));       // resolves outside media
    CHECK(!fp::audio_part((media / "u" / ".." / ".." / "outside.wav").string(), root));
    CHECK(!fp::audio_part((media / "u" / "missing.wav").string(), root));
    CHECK(!fp::audio_part((media / "u" / "clip.wav").string(), ""));         // no media root: nothing from disk
}

TEST(audio_to_openai_messages_order_and_models_that_do_not_hear) {
    const auto media = media_dir();
    put(media / "u" / "clip.wav", "RIFF");
    Json msgs = Json::array();
    Json audio = Json::array();
    audio.push_back((media / "u" / "clip.wav").string());
    audio.push_back("data:audio/mp3;base64,AAAA");
    audio.push_back("/etc/passwd");
    msgs.push_back(Json::object({{"role", "user"}, {"content", "listen"}, {"audio", audio}}));
    const Json out = fp::to_openai_messages(msgs, true, false, media.string());
    const Json& parts = out[0]["content"];
    REQUIRE(parts.size() == 3U);
    CHECK(parts[0]["type"] == Json("input_audio"));
    CHECK(parts[1]["input_audio"]["format"] == Json("mp3"));
    CHECK(parts[2] == Json::object({{"type", "text"}, {"text", "listen"}}));
    // vision off: images dropped, audio still sent
    Json with_images = Json::array();
    with_images.push_back(Json::object({{"role", "user"}, {"content", "listen"}, {"audio", audio}, {"images", Json::array()}}));
    CHECK(fp::to_openai_messages(with_images, false, false, media.string())[0]["content"].size() == 3U);
    // A model that does not hear: the audio-input package sends no "audio" key, the content stays a plain string.
    Json plain = Json::array();
    plain.push_back(Json::object({{"role", "user"}, {"content", "<audio_transcript>hi</audio_transcript> Answer it."}}));
    CHECK(fp::to_openai_messages(plain, true, false, media.string())[0]["content"].is_string());
}

TEST(stream_audio_parts_reach_the_endpoint) {
    REQUIRE(upstream().ok);
    const auto media = media_dir();
    put(media / "u" / "clip.wav", "RIFFdata");
    fp::set_media_root(media.string());
    reset_bodies();
    auto p = remote("lmstudio", kLmstudio);
    Json msgs = Json::array();
    Json audio = Json::array();
    audio.push_back((media / "u" / "clip.wav").string());
    audio.push_back("data:audio/wav;base64,UklGRg==");
    audio.push_back((media.parent_path() / "outside.wav").string());
    msgs.push_back(Json::object({{"role", "user"}, {"content", "What is said?"}, {"audio", audio}}));
    Events ev;
    p->stream("fake-native", app::ChatRequest{msgs, Json(), Json::object()}, collect(ev), {});
    CHECK(ev.well_ended());
    Events plain;
    p->stream("fake-native", app::ChatRequest{user_messages("<audio_transcript>x</audio_transcript> Answer it."), Json(), Json::object()},
              collect(plain), {});
    fp::set_media_root("");
    const Json b = bodies();
    REQUIRE(b.size() >= 2);
    CHECK(b[b.size() - 2]["_audio_parts"] == Json(2));
    CHECK(b[b.size() - 2]["_user_text"].str().ends_with("What is said?"));   // the fake joins every part's text
    CHECK(b[b.size() - 1]["_audio_parts"] == Json(0));
    CHECK(b[b.size() - 1]["_user_text"].str().find("<audio_transcript") != std::string::npos);
}

// ---------------------------------------------------------------------------------------- rerank

namespace {
constexpr std::string_view kSecret = "rk-SECRET-7f3a9c";
std::string json_reply(int status, const std::string& body) {
    return std::format("HTTP/1.1 {} X\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}", status,
                       body.size(), body);
}
bool leaks(const astrala::Error& e) {
    return e.message.find(kSecret) != std::string::npos || e.message.find("Bearer") != std::string::npos ||
           e.message.find("127.0.0.1") != std::string::npos;
}
}   // namespace

TEST(rerank_parse_like_python) {
    auto ok = fp::parse_rerank(Json::parse(R"({"results":[{"index":1,"relevance_score":0.5},{"index":0,"score":2}]})").value(), 2);
    REQUIRE(ok.has_value());
    CHECK((*ok == std::vector<double>{2.0, 0.5}));
    CHECK(fp::parse_rerank(Json::parse(R"({"data":[{"index":0,"score":1}]})").value(), 1).has_value());
    CHECK(fp::parse_rerank(Json::parse(R"([{"index":0,"score":1}])").value(), 1).has_value());
    CHECK_EQ(fp::parse_rerank(Json::object(), 1).error().message, std::string("the rerank answer has no results"));
    CHECK_EQ(fp::parse_rerank(Json::parse(R"({"results":[{"index":0,"score":1},{"index":5,"score":1},{"index":1,"score":"x"}]})").value(), 2).error().message,
             std::string("the rerank answer does not score every document"));
}

TEST(rerank_through_the_provider_with_its_key_and_fallback_path) {
    std::mutex mu;
    std::vector<std::string> seen;
    nt::RawServer srv(18473, [&](nt::Conn& c) {
        const std::string req = c.read_request();
        {
            std::lock_guard l(mu);
            seen.push_back(req);
        }
        if (req.starts_with("POST /v1/rerank")) {
            (void)c.send(json_reply(404, R"({"error":"no"})"));
            return;
        }
        (void)c.send(json_reply(200, R"({"results":[{"index":0,"relevance_score":0.1},{"index":1,"relevance_score":0.9}],"echo":")" +
                                         std::string(kSecret) + "\"}"));
    });
    auto p = remote("custom", 18473, std::string(kSecret));
    std::vector<std::string> texts{"first", std::string(5000, 'x')};
    auto r = static_cast<fp::Reranking&>(*p).rerank("rr", "which?", texts, {});
    REQUIRE(r.has_value());
    CHECK((*r == std::vector<double>{0.1, 0.9}));
    std::lock_guard l(mu);
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].starts_with("POST /v1/rerank"));
    CHECK(seen[1].starts_with("POST /rerank"));
    CHECK(seen[1].find("Bearer " + std::string(kSecret)) != std::string::npos);   // the provider adds its own key
    const auto body = Json::parse(seen[1].substr(seen[1].find("\r\n\r\n") + 4));
    REQUIRE(body.has_value());
    CHECK((*body)["model"] == Json("rr"));
    CHECK((*body)["top_n"] == Json(2));
    CHECK_EQ((*body)["documents"][1].str().size(), fp::kRerankMaxDocChars);
}

TEST(rerank_errors_never_carry_key_headers_or_address) {
    nt::RawServer srv(18474, [](nt::Conn& c) {
        const std::string req = c.read_request();
        (void)c.send(json_reply(500, R"({"error":{"message":"bad key )" + std::string(kSecret) + R"("}, "got": ")" +
                                         std::string(req.substr(0, 200).find("Bearer") != std::string::npos ? "Bearer x" : "") + "\"}"));
    });
    auto p = remote("custom", 18474, std::string(kSecret));
    auto e = static_cast<fp::Reranking&>(*p).rerank("rr", "q", {"a"}, {});
    REQUIRE(!e);
    CHECK_EQ(e.error().message, std::string("the rerank endpoint answered HTTP 500"));
    CHECK(!leaks(e.error()));
    auto none = remote("custom", 18475, std::string(kSecret));   // nothing listens
    e = static_cast<fp::Reranking&>(*none).rerank("rr", "q", {"a"}, {});
    REQUIRE(!e);
    CHECK(e.error().message.starts_with("reranking is not available from this provider ("));
    CHECK(!leaks(e.error()));
    nt::RawServer junk(18476, [](nt::Conn& c) {
        (void)c.read_request();
        (void)c.send(json_reply(200, "not json " + std::string(kSecret)));
    });
    e = static_cast<fp::Reranking&>(*remote("custom", 18476, std::string(kSecret))).rerank("rr", "q", {"a"}, {});
    REQUIRE(!e);
    CHECK(!leaks(e.error()));
}
