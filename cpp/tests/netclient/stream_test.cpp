// Streaming: SSE/line parsing as astrala/providers/openai_compat.py and the MCP client read streams; slow, stalled,
// broken and hostile servers; cancellation latency; the mutation loops over raw HTTP responses and SSE streams;
// concurrent clients (run once under -fsanitize=thread).
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "astrala/netclient/sse.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace nt;

namespace {

constexpr std::uint16_t kPort = 18160;

struct Prng {   // xorshift64*, fixed seed: the same mutations on every run
    std::uint64_t s;
    std::uint64_t next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 2685821657736338717ULL;
    }
    std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
};

std::string mutate(std::string s, Prng& rng) {
    const std::size_t n = 1 + rng.below(4);
    for (std::size_t i = 0; i < n; ++i) {
        switch (rng.below(5)) {
            case 0:
                if (!s.empty()) s[rng.below(s.size())] = static_cast<char>(rng.below(256));
                break;
            case 1: s.insert(s.begin() + static_cast<std::ptrdiff_t>(rng.below(s.size() + 1)), static_cast<char>(rng.below(256))); break;
            case 2:
                if (!s.empty()) s.erase(rng.below(s.size()), 1);
                break;
            case 3: {
                if (s.empty()) break;
                const auto at = rng.below(s.size());
                const auto len = std::min<std::size_t>(rng.below(64), s.size() - at);
                s.insert(at, s.substr(at, len));
                break;
            }
            default: s.resize(rng.below(s.size() + 1)); break;
        }
    }
    return s;
}

struct Fixture {
    std::shared_ptr<FakeResolver> dns = std::make_shared<FakeResolver>();
    std::unique_ptr<RawServer> server;
    explicit Fixture(RawServer::Handler h) {
        dns->set("example.com", {kPublicV4});
        server = std::make_unique<RawServer>(kPort, std::move(h));
    }
    [[nodiscard]] Client client() const {
        ClientOptions o;
        o.resolver = dns;
        o.test = Seam{kPort}.seam();
        return Client(Policy::public_only(), o);
    }
};

Request get(std::string url) {
    Request r;
    r.url = std::move(url);
    return r;
}

}   // namespace

// ------------------------------------------------------------------ parsers

TEST(line_splitter_handles_every_terminator_and_split) {
    const std::string stream = "a\nb\r\nc\rd\r\n\r\ne";
    for (std::size_t cut = 0; cut <= stream.size(); ++cut) {
        LineSplitter s;
        std::vector<std::string> lines;
        auto add = [&](std::string_view l) {
            lines.emplace_back(l);
            return true;
        };
        REQUIRE(s.feed(std::string_view(stream).substr(0, cut), add).has_value());
        REQUIRE(s.feed(std::string_view(stream).substr(cut), add).has_value());
        REQUIRE(s.finish(add).has_value());
        CHECK_EQ(lines, (std::vector<std::string>{"a", "b", "c", "d", "", "e"}));
    }
    LineSplitter small(8);
    CHECK(!small.feed("0123456789", [](std::string_view) { return true; }).has_value());
}

TEST(sse_data_lines_like_openai_compat) {
    const std::string stream =
        ": keep-alive comment\r\n"
        "event: delta\r\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hel\"}}]}\r\n\r\n"
        "data:{\"choices\":[{\"delta\":{\"content\":\"lo\"}}]}  \n\n"
        "data: line one\ndata: line two\n\n"   // each data line is its own payload (Python reads lines)
        "data: [DONE]\n\n"
        "data: after done\n\n";
    for (std::size_t step = 1; step <= stream.size(); step += 7) {
        SseDataLines p;
        std::vector<std::string> got;
        for (std::size_t i = 0; i < stream.size(); i += step) {
            (void)p.feed(std::string_view(stream).substr(i, step), [&](std::string_view d) {
                got.emplace_back(d);
                return true;
            });
        }
        (void)p.finish([&](std::string_view d) {
            got.emplace_back(d);
            return true;
        });
        CHECK(p.done());
        CHECK_EQ(got, (std::vector<std::string>{"{\"choices\":[{\"delta\":{\"content\":\"Hel\"}}]}",
                                                "{\"choices\":[{\"delta\":{\"content\":\"lo\"}}]}", "line one", "line two"}));
    }
}

TEST(sse_events_follow_the_event_stream_rules) {
    const std::string stream =
        "\xEF\xBB\xBF: comment\n"
        "retry: 1500\n"
        "event: endpoint\n"
        "data: /messages?session=1\n\n"
        "id: 7\n"
        "data:first\n"
        "data:  second\n\n"
        "data\n\n"           // a field without colon: empty data
        "event: ignored-without-data\n\n"
        "data: unterminated";
    std::vector<SseEvent> got;
    SseParser p;
    for (const char c : stream) {
        REQUIRE(p.feed(std::string_view(&c, 1), [&](const SseEvent& e) {
                     got.push_back(e);
                     return true;
                 }).has_value());
    }
    REQUIRE(p.finish([&](const SseEvent& e) {
                 got.push_back(e);
                 return true;
             }).has_value());
    REQUIRE(got.size() == 3);
    CHECK_EQ(got[0].event, std::string("endpoint"));
    CHECK_EQ(got[0].data, std::string("/messages?session=1"));
    CHECK_EQ(got[0].retry.value_or(0), 1500L);
    CHECK_EQ(got[1].event, std::string("message"));
    CHECK_EQ(got[1].data, std::string("first\n second"));
    CHECK_EQ(got[1].id, std::string("7"));
    CHECK_EQ(got[2].data, std::string(""));
    CHECK_EQ(got[2].id, std::string("7"));
}

TEST(sse_mutation_loop) {
    const std::vector<std::string> samples = {
        "event: message\ndata: {\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}\n\n",
        "data: {\"choices\":[{\"delta\":{\"content\":\"x\"}}]}\r\n\r\ndata: [DONE]\r\n\r\n",
        ": c\nid: 1\nretry: 10\ndata: a\ndata: b\n\n"};
    Prng rng{0x5eed5eed12345678ULL};
    constexpr int kIterations = 20000;
    std::size_t events = 0;
    for (int i = 0; i < kIterations; ++i) {
        const std::string s = mutate(samples[static_cast<std::size_t>(i) % samples.size()], rng);
        SseParser p;
        SseDataLines d;
        const std::size_t step = 1 + rng.below(16);
        for (std::size_t at = 0; at < s.size(); at += step) {
            (void)p.feed(std::string_view(s).substr(at, step), [&](const SseEvent&) { return ++events > 0; });
            (void)d.feed(std::string_view(s).substr(at, step), [&](std::string_view) { return true; });
        }
        (void)p.finish([&](const SseEvent&) { return true; });
        (void)d.finish([&](std::string_view) { return true; });
    }
    CHECK(events > 0);
}

// ------------------------------------------------------------------ streaming over the network

TEST(stream_delivers_chunks_as_they_arrive) {
    Fixture f([](Conn& c) {
        if (c.read_request().empty()) return;
        c.send("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n");
        for (int i = 0; i < 5; ++i) {
            const std::string ev = std::format("data: {{\"n\":{}}}\n\n", i);
            if (!c.send(std::format("{:x}\r\n{}\r\n", ev.size(), ev)) || !c.pause(100ms)) return;
        }
        c.send("e\r\ndata: [DONE]\n\n\r\n0\r\n\r\n");
    });
    SseDataLines parser;
    std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> got;
    StreamHandlers h;
    int status = 0;
    h.on_head = [&](const ResponseHead& head) {
        status = head.status;
        return true;
    };
    h.on_data = [&](std::span<const char> chunk) {
        auto r = parser.feed(std::string_view(chunk.data(), chunk.size()), [&](std::string_view d) {
            got.emplace_back(std::string(d), std::chrono::steady_clock::now());
            return true;
        });
        return r.has_value() && *r;
    };
    Request req = get("http://example.com/v1/chat/completions");
    req.method = "POST";
    req.body = R"({"stream":true})";
    req.headers = {{"Content-Type", "application/json"}, {"Authorization", "Bearer sk-test"}};
    Limits l;
    l.total_timeout = 0ms;   // providers: no total limit
    l.stall = {1, 5000ms};
    const auto t0 = std::chrono::steady_clock::now();
    auto r = f.client().stream(req, l, h);
    REQUIRE(r.has_value());
    CHECK_EQ(status, 200);
    REQUIRE(got.size() == 5);
    CHECK(parser.done());
    CHECK_EQ(got[0].first, std::string("{\"n\":0}"));
    CHECK(got[0].second - t0 < 300ms);                 // the first event did not wait for the stream to end
    CHECK(got[4].second - got[0].second >= 300ms);
}

TEST(stream_error_body_is_readable) {
    Fixture f([](Conn& c) {
        if (c.read_request().empty()) return;
        c.send(http_response(400, {{"Content-Type", "application/json"}}, R"({"error":{"message":"context too long"}})"));
    });
    std::string body;
    int status = 0;
    StreamHandlers h;
    h.on_head = [&](const ResponseHead& head) {
        status = head.status;
        return true;
    };
    h.on_data = [&](std::span<const char> c) {
        body.append(c.data(), c.size());
        return true;
    };
    Request req = get("http://example.com/v1/chat/completions");
    req.method = "POST";
    req.body = "{}";
    REQUIRE(f.client().stream(req, Limits{}, h).has_value());
    CHECK_EQ(status, 400);
    CHECK(body.find("context too long") != std::string::npos);
}

TEST(upload_from_a_reader_chunked) {
    std::string seen;
    std::mutex m;
    Fixture f([&](Conn& c) {
        auto raw = c.read_request();
        {
            const std::scoped_lock l(m);
            seen = raw;
        }
        c.send(http_response(200, {}, "ok"));
    });
    int calls = 0;
    Request req = get("http://example.com/upload");
    req.method = "POST";
    req.body_reader = [&](std::span<char> into) -> astrala::Result<std::size_t> {
        if (calls++ >= 3) return std::size_t{0};
        const std::string part = std::format("part{};", calls);
        std::ranges::copy(part, into.begin());
        return part.size();
    };
    auto r = f.client().fetch(req, Limits{});
    REQUIRE(r.has_value());
    const std::scoped_lock l(m);
    CHECK(seen.find("part1;") != std::string::npos);
    CHECK(seen.find("part3;") != std::string::npos);
}

TEST(stalled_stream_is_aborted) {
    Fixture f([](Conn& c) {
        if (c.read_request().empty()) return;
        c.send("HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\nsome bytes");
        c.pause(10s);   // then nothing: 0 bytes/s
    });
    Limits l;
    l.total_timeout = 0ms;
    l.stall = {1, 300ms};
    const auto t0 = std::chrono::steady_clock::now();
    auto r = f.client().stream(get("http://example.com/file"), l, StreamHandlers{});
    const auto took = std::chrono::steady_clock::now() - t0;
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("stalled"));
    CHECK(took >= 300ms);
    CHECK(took < 1500ms);
}

TEST(slowloris_response_is_cut) {
    Fixture f([](Conn& c) {
        if (c.read_request().empty()) return;
        c.send("HTTP/1.1 200 OK\r\n");
        for (int i = 0; i < 1000; ++i) {
            if (!c.send("X") || !c.pause(50ms)) return;   // one header byte at a time, forever
        }
    });
    Limits l;
    l.stall = {64, 500ms};
    l.total_timeout = 10s;
    auto r = f.client().fetch(get("http://example.com/"), l);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("stalled"));
    Limits t;
    t.total_timeout = 700ms;
    const auto t0 = std::chrono::steady_clock::now();
    r = f.client().fetch(get("http://example.com/"), t);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("timeout"));
    CHECK(std::chrono::steady_clock::now() - t0 < 1500ms);
}

TEST(broken_bodies_are_errors) {
    std::atomic<int> mode{0};
    Fixture f([&](Conn& c) {
        if (c.read_request().empty()) return;
        switch (mode.load()) {
            case 0: c.send("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n10\r\nonly-part"); break;   // truncated chunk
            case 1: c.send("HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nten bytes!"); break;          // wrong length
            case 2: c.send("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n"); break;        // bad chunk size
            case 3: c.send("garbage that is not HTTP\r\n\r\n"); break;
            default: break;   // closes without a byte
        }
    });
    for (int m = 0; m < 5; ++m) {
        mode = m;
        auto r = f.client().fetch(get("http://example.com/"), Limits{});
        if (r.has_value()) std::fputs(std::format("  mode {} accepted\n", m).c_str(), stderr);
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("io"));
    }
}

TEST(huge_headers_are_refused) {
    std::atomic<int> mode{0};
    Fixture f([&](Conn& c) {
        if (c.read_request().empty()) return;
        std::string head = "HTTP/1.1 200 OK\r\n";
        if (mode == 0) {
            for (int i = 0; i < 100; ++i) head += std::format("X-Pad-{}: {}\r\n", i, std::string(1000, 'p'));
        } else if (mode == 1) {
            head += "X-Big: " + std::string(300'000, 'b') + "\r\n";
        } else {
            for (int i = 0; i < 300; ++i) head += std::format("X-{}: 1\r\n", i);
        }
        c.send(head + "Content-Length: 2\r\n\r\nok");
    });
    for (int m = 0; m < 3; ++m) {
        mode = m;
        auto r = f.client().fetch(get("http://example.com/"), Limits{});
        REQUIRE(!r.has_value());
        CHECK(r.error().code == "limit" || r.error().code == "io");
    }
}

TEST(endless_redirect_while_streaming) {
    Fixture f([](Conn& c) {
        while (true) {
            auto raw = c.read_request();
            if (raw.empty()) return;
            if (!c.send(http_response(302, {{"Location", "/loop"}}, std::string(100000, 'r')))) return;
        }
    });
    auto r = f.client().stream(get("http://example.com/"), Limits{}, StreamHandlers{});
    REQUIRE(!r.has_value());
    CHECK(r.error().message.find("Too many redirects") != std::string::npos);
}

TEST(cancellation_latency) {
    Fixture f([](Conn& c) {
        if (c.read_request().empty()) return;
        c.send("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
        c.pause(10s);
    });
    std::stop_source stop;
    std::atomic<std::int64_t> stopped_at{0};
    std::jthread canceller([&] {
        std::this_thread::sleep_for(300ms);
        stopped_at = std::chrono::steady_clock::now().time_since_epoch().count();
        stop.request_stop();
    });
    Limits l;
    l.total_timeout = 0ms;
    auto r = f.client().stream(get("http://example.com/"), l, StreamHandlers{}, stop.get_token());
    const auto returned = std::chrono::steady_clock::now().time_since_epoch().count();
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("cancelled"));
    const auto latency = std::chrono::steady_clock::duration(returned - stopped_at.load());
    std::fputs(std::format("  cancellation latency: {} us\n", std::chrono::duration_cast<std::chrono::microseconds>(latency).count()).c_str(),
               stderr);
    CHECK(latency < 100ms);
    // A stop requested before the call returns at once, without a connection.
    std::stop_source early;
    early.request_stop();
    const auto early_result = f.client().fetch(get("http://example.com/"), Limits{}, early.get_token());
    REQUIRE(!early_result.has_value());
    CHECK_EQ(early_result.error().code, std::string("cancelled"));
}

TEST(consumer_can_stop_a_stream) {
    Fixture f([](Conn& c) {
        if (c.read_request().empty()) return;
        c.send("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n");
        for (int i = 0; i < 1000; ++i) {
            if (!c.send("6\r\ndata: \r\n") || !c.pause(1ms)) return;
        }
    });
    int chunks = 0;
    StreamHandlers h;
    h.on_data = [&](std::span<const char>) { return ++chunks < 3; };
    auto r = f.client().stream(get("http://example.com/"), Limits{}, h);
    REQUIRE(r.has_value());
    CHECK_EQ(chunks, 3);
}

TEST(http_response_mutation_loop) {
    const std::vector<std::string> samples = {
        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 5\r\n\r\nhello",
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n",
        "HTTP/1.1 302 Found\r\nLocation: /next\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok",
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\ndata: {\"a\":1}\n\ndata: [DONE]\n\n",
        "HTTP/1.0 404 Not Found\r\nX-A: 1\r\n  folded\r\n\r\nnope"};
    constexpr int kIterations = 1500;
    Prng rng{0xC0FFEE1234ULL};
    std::vector<std::string> responses;
    for (int i = 0; i < kIterations; ++i) responses.push_back(mutate(samples[static_cast<std::size_t>(i) % samples.size()], rng));
    std::atomic<std::size_t> next{0};
    Fixture f([&](Conn& c) {
        if (c.read_request(2000ms).empty()) return;
        const auto i = next.fetch_add(1);
        c.send(responses[i % responses.size()]);
    });
    Limits l;
    l.total_timeout = 2000ms;
    l.max_redirects = 1;
    const Client client = f.client();
    int ok = 0, errors = 0;
    for (int i = 0; i < kIterations; ++i) {
        SseParser sse;
        StreamHandlers h;
        h.on_data = [&](std::span<const char> c) {
            (void)sse.feed(std::string_view(c.data(), c.size()), [](const SseEvent&) { return true; });
            return true;
        };
        auto r = (i % 2 == 0) ? client.fetch(get("http://example.com/"), l).transform([](const Response& x) { return x.status; })
                              : client.stream(get("http://example.com/"), l, h).transform([](const ResponseHead& x) { return x.status; });
        if (r) {
            ++ok;
        } else {
            ++errors;
        }
    }
    std::fputs(std::format("  mutation loop: {} iterations, {} answered, {} errors\n", kIterations, ok, errors).c_str(), stderr);
    CHECK_EQ(ok + errors, kIterations);
    CHECK(ok > 0);
}

TEST(concurrent_clients) {
    Recorder rec;
    rec.respond = [](const SeenRequest& r) { return http_response(200, {}, r.target); };
    auto dns = std::make_shared<FakeResolver>();
    dns->set("example.com", {kPublicV4});
    RawServer server(kPort, rec.handler());
    ClientOptions o;
    o.resolver = dns;
    o.test = Seam{kPort}.seam();
    const Client client(Policy::public_only(), o);   // one client shared by all threads
    std::atomic<int> good{0};
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < 20; ++i) {
                    const std::string path = std::format("/t{}/{}", t, i);
                    auto r = client.fetch(get("http://example.com" + path), Limits{});
                    if (r && r->body == path) ++good;
                }
            });
        }
    }
    CHECK_EQ(good.load(), 160);
}
