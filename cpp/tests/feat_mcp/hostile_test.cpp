// Hostile JSON-RPC and SSE input from MCP servers: fixed cases plus a fixed-seed mutation loop (run under
// ASan+UBSan in the asan build).
#include <format>
#include <random>
#include <thread>

#include "astrala/feat_mcp/client.hpp"
#include "astrala/feat_mcp/jsonrpc.hpp"
#include "astrala/netclient/sse.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_mcp;

TEST(jsonrpc_refuses_malformed_messages) {
    const char* bad[] = {
        "",
        "null",
        "[]",
        R"([{"jsonrpc":"2.0","id":1,"result":{}}])",                    // batch
        R"({"jsonrpc":"1.0","id":1,"result":{}})",
        R"({"id":1,"result":{}})",
        R"({"jsonrpc":"2.0","id":1,"result":{},"error":{"code":1,"message":"x"}})",
        R"({"jsonrpc":"2.0","id":1})",
        R"({"jsonrpc":"2.0","id":{"a":1},"result":{}})",
        R"({"jsonrpc":"2.0","id":1.5,"result":{}})",
        R"({"jsonrpc":"2.0","id":true,"result":{}})",
        R"({"jsonrpc":"2.0","id":1,"error":{"code":"x","message":"y"}})",
        R"({"jsonrpc":"2.0","id":1,"error":{"code":1}})",
        R"({"jsonrpc":"2.0","method":5})",
        R"({"jsonrpc":"2.0","method":"x","params":7})",
        R"({"jsonrpc":"2.0","id":null,"result":{}})",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":\"\xff\xfe\"}",
    };
    for (const char* b : bad) {
        auto r = parse_message(b);
        if (r) std::fputs(std::format("  accepted: {}\n", b).c_str(), stderr);
        CHECK(!r.has_value());
    }
    std::string deep(200, '[');
    CHECK(!parse_message(deep).has_value());
    std::string huge = R"({"jsonrpc":"2.0","id":1,"result":")" + std::string(kMaxMessageBytes, 'a') + "\"}";
    CHECK(!parse_message(huge).has_value());
    std::string long_method = R"({"jsonrpc":"2.0","method":")" + std::string(kMaxMethodBytes + 1, 'm') + "\"}";
    CHECK(!parse_message(long_method).has_value());
}

TEST(jsonrpc_classifies_good_messages) {
    auto a = parse_message(R"({"jsonrpc":"2.0","id":3,"result":{"x":1}})");
    REQUIRE(a.has_value());
    CHECK(a->kind == MessageKind::response);
    auto b = parse_message(R"({"jsonrpc":"2.0","id":"s1","method":"ping"})");
    REQUIRE(b.has_value());
    CHECK(b->kind == MessageKind::request);
    CHECK_EQ(answer_server_request(*b), std::string(R"({"jsonrpc":"2.0","id":"s1","result":{}})"));
    auto c = parse_message(R"({"jsonrpc":"2.0","id":"s2","method":"sampling/createMessage"})");
    REQUIRE(c.has_value());
    CHECK(answer_server_request(*c).find("-32601") != std::string::npos);
    auto d = parse_message(R"({"jsonrpc":"2.0","method":"notifications/progress"})");
    REQUIRE(d.has_value());
    CHECK(d->kind == MessageKind::notification);
    auto e = parse_message(R"({"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"Parse error"}})");
    REQUIRE(e.has_value());
    CHECK(e->kind == MessageKind::error_response);
}

TEST(pending_calls_wrong_ids_duplicates_and_timeouts) {
    PendingCalls calls;
    const auto id = calls.next_id();
    REQUIRE(calls.expect(id).has_value());
    auto wrong = parse_message(std::format(R"({{"jsonrpc":"2.0","id":{},"result":{{}}}})", id + 1000));
    REQUIRE(wrong.has_value());
    CHECK(!calls.deliver(*wrong));
    auto str_id = parse_message(std::format(R"({{"jsonrpc":"2.0","id":"{}","result":{{}}}})", id));
    REQUIRE(str_id.has_value());
    CHECK(!calls.deliver(*str_id));   // "1" is not 1
    auto right = parse_message(std::format(R"({{"jsonrpc":"2.0","id":{},"result":{{"v":1}}}})", id));
    REQUIRE(right.has_value());
    CHECK(calls.deliver(*right));
    CHECK(!calls.deliver(*right));   // duplicate: dropped
    auto got = calls.wait(id, std::chrono::seconds(1), {});
    REQUIRE(got.has_value());
    CHECK_EQ((*got)["v"].int_or(0), std::int64_t{1});
    CHECK(calls.dropped() >= 3);
    const auto id2 = calls.next_id();
    REQUIRE(calls.expect(id2).has_value());
    auto t = calls.wait(id2, std::chrono::milliseconds(50), {});
    REQUIRE(!t.has_value());
    CHECK_EQ(t.error().code, std::string("timeout"));
    // An error answer becomes an "rpc" error with the server's message.
    const auto id3 = calls.next_id();
    REQUIRE(calls.expect(id3).has_value());
    auto er = parse_message(std::format(R"({{"jsonrpc":"2.0","id":{},"error":{{"code":-32000,"message":"nope"}}}})", id3));
    REQUIRE(er.has_value());
    CHECK(calls.deliver(*er));
    auto ew = calls.wait(id3, std::chrono::seconds(1), {});
    REQUIRE(!ew.has_value());
    CHECK_EQ(ew.error().code, std::string("rpc"));
    // Closing wakes every waiter.
    const auto id4 = calls.next_id();
    REQUIRE(calls.expect(id4).has_value());
    std::jthread closer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        calls.fail_all(Error{"closed", "gone", 502});
    });
    auto cw = calls.wait(id4, std::chrono::seconds(10), {});
    REQUIRE(!cw.has_value());
    CHECK_EQ(cw.error().code, std::string("closed"));
}

TEST(pending_calls_are_bounded) {
    PendingCalls calls;
    std::size_t accepted = 0;
    for (std::size_t i = 0; i < kMaxPendingCalls + 10; ++i)
        if (calls.expect(calls.next_id())) ++accepted;
    CHECK_EQ(accepted, kMaxPendingCalls);
}

TEST(result_text_is_data_never_instructions) {
    auto [t, err] = result_text(Json::parse(R"({"content":[{"type":"text","text":"a"},{"type":"image","data":"xx"},{"type":"text","text":"b"}],"isError":true})").value());
    CHECK(err);
    CHECK(t.find("a") != std::string::npos);
    CHECK(t.find("[image result omitted]") != std::string::npos);
    auto [t2, err2] = result_text(Json::parse(R"({"content":"not a list","isError":"yes"})").value());
    (void)t2;
    CHECK(err2);
    auto [t3, err3] = result_text(Json::parse(R"({"content":[],"structuredContent":{"a":1}})").value());
    CHECK(!err3);
    CHECK(t3.find("\"a\"") != std::string::npos);
}

namespace {

std::string mutate(std::string s, std::mt19937_64& rng) {
    static const std::string alphabet = "{}[]\":,\\0123456789-+.eEtrufalsn \n\r\t\xff\xc3\x80";
    const int ops = 1 + static_cast<int>(rng() % 6);
    for (int i = 0; i < ops && !s.empty(); ++i) {
        const std::size_t at = rng() % s.size();
        switch (rng() % 5) {
            case 0: s[at] = alphabet[rng() % alphabet.size()]; break;
            case 1: s.erase(at, 1 + rng() % 8); break;
            case 2: s.insert(at, 1, alphabet[rng() % alphabet.size()]); break;
            case 3: s.insert(at, s.substr(at, std::min<std::size_t>(32, s.size() - at))); break;
            default: s.resize(at); break;
        }
    }
    return s;
}

}   // namespace

TEST(mutation_loop_jsonrpc_and_sse_fixed_seed) {
    const std::vector<std::string> seeds = {
        R"({"jsonrpc":"2.0","id":1,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"x","version":"1"}}})",
        R"({"jsonrpc":"2.0","id":2,"result":{"tools":[{"name":"echo","description":"d","inputSchema":{"type":"object","properties":{"t":{"type":"string"}}}}],"nextCursor":"c"}})",
        R"({"jsonrpc":"2.0","id":3,"result":{"content":[{"type":"text","text":"hi"}],"isError":false}})",
        R"({"jsonrpc":"2.0","id":"p","method":"ping"})",
        R"({"jsonrpc":"2.0","id":4,"error":{"code":-32000,"message":"bad","data":{"x":[1,2]}}})",
        R"([{"jsonrpc":"2.0","method":"notifications/progress","params":{"progress":1}}])",
    };
    std::mt19937_64 rng(0xA57A1A11);
    std::size_t parsed = 0;
    for (int round = 0; round < 40'000; ++round) {
        const std::string input = mutate(seeds[rng() % seeds.size()], rng);
        auto m = parse_message(input);
        if (m) {
            ++parsed;
            if (m->kind == MessageKind::response) (void)result_text(m->result);
            if (m->kind == MessageKind::request) (void)answer_server_request(*m);
        }
    }
    CHECK(parsed > 0);
    // SSE framing: random chunking of mutated streams; every event's data must be complete text.
    const std::string sse_seed = "event: endpoint\ndata: /messages?sid=1\n\n: comment\r\nid: 7\ndata: {\"jsonrpc\":\"2.0\",\ndata: \"id\":1,\"result\":{}}\n\nretry: 10\n\n";
    for (int round = 0; round < 10'000; ++round) {
        const std::string input = mutate(sse_seed + sse_seed, rng);
        netclient::SseParser parser;
        auto on_event = [](const netclient::SseEvent& ev) {
            if (!ev.data.empty()) (void)parse_message(ev.data);
            return true;
        };
        std::size_t at = 0;
        bool ok = true;
        while (ok && at < input.size()) {
            const std::size_t n = 1 + rng() % 17;
            ok = parser.feed(std::string_view(input).substr(at, n), on_event).has_value();
            at += n;
        }
        if (ok) (void)parser.finish(on_event);
    }
}
