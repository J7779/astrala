// `astrala-mcp-stdio` against fakes: what is sent (each JSON line, stripped, with the key; notifications too), what is
// answered (pass-through of JSON-RPC 2.0, the -32000 error answer for anything else, nothing for notifications),
// hostile stdin (blank, invalid JSON, invalid UTF-8, CR/CRLF line ends, oversized lines, a mutation loop), hostile
// answers (oversized, redirect to another host, non-JSON, HTTP errors, certificate mismatch), configuration refusals,
// and a clean exit when stdin closes (the real binary).
#include <random>
#include <thread>

#include "astrala/clitools/mcp_stdio.hpp"
#include "astrala/proc/line_reader.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace tt;
using namespace astrala;
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kKey = "ak_BRIDGE-TEST-KEY-51c0d7";
constexpr std::uint16_t kPort = kOtherHostPort + 3;   // 19773: the bridge fakes

clitools::Env bridge_env(std::uint16_t port, std::string_view key = kKey) {
    clitools::Env e;
    e.set("ASTRALA_URL", std::format("http://127.0.0.1:{}/", port));
    e.set("ASTRALA_API_KEY", key);
    return e;
}

// Echoes the request as a JSON-RPC result, or answers by the method name.
void rpc_fake(const RawRequest& r, RawConn& c) {
    auto msg = Json::parse(r.body);
    const std::string method = msg && msg->is_object() ? std::string((*msg)["method"].string_or("")) : "";
    if (method == "http500") return (void)c.write(reply(500, "{\"detail\": \"" + std::string(400, 'd') + "\"}"));
    if (method == "error-dict") return (void)c.write(reply(400, "{\"error\": {\"code\": 7, \"why\": \"bad\"}}"));
    if (method == "text") return (void)c.write(reply(502, "<html>bad gateway</html>", "text/html"));
    if (method == "empty") return (void)c.write(reply(204, ""));
    if (method == "wrongrpc") return (void)c.write(reply(200, "{\"jsonrpc\": \"1.0\", \"id\": 1}"));
    if (method == "huge") return (void)c.write(reply(200, "{\"jsonrpc\": \"2.0\", \"result\": \"" + std::string(clitools::mcp_stdio::kMaxAnswerBytes, 'h') + "\"}"));
    if (method == "redirect")
        return (void)c.write(reply(302, "", "text/plain", std::format("Location: http://localhost:{}/v1/mcp\r\n", kOtherHostPort)));
    Json out = Json::object({{"jsonrpc", "2.0"}, {"id", msg && msg->is_object() ? (*msg)["id"] : Json()},
                             {"result", Json::object({{"auth", r.header("authorization") == "Bearer " + std::string(kKey)},
                                                      {"path", r.path}, {"accept", r.header("accept")}, {"body", r.body},
                                                      {"text", "caf\xc3\xa9"}})}});
    (void)c.write(reply(200, out.dump()));
}

std::vector<Json> lines_of(const std::string& out) {
    std::vector<Json> v;
    std::size_t start = 0;
    while (start < out.size()) {
        const auto nl = out.find('\n', start);
        const std::string line = out.substr(start, nl - start);
        v.push_back(Json::parse(line).value_or(Json("UNPARSEABLE: " + line)));
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return v;
}

}   // namespace

TEST(bridge_passes_messages_and_skips_notifications) {
    RawServer s(kPort, rpc_fake);
    REQUIRE(s.ok());
    const std::string in = "\n   \n{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/list\"}  \r\n"
                           "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\r"
                           "not json at all\n"
                           "\xff\xfe{\"id\": 9}\n"
                           "[{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"x\"}]\n"
                           "{\"jsonrpc\":\"2.0\",\"id\":\"s-1\",\"method\":\"ping\"}";   // last line without a newline
    const Ran r = run_bridge_inprocess({}, bridge_env(kPort), in);
    CHECK_EQ(r.code, 0);
    const auto out = lines_of(r.out);
    REQUIRE(out.size() == std::size_t{2});
    CHECK(r.out.find("\"id\": 7") != std::string::npos);   // json.dumps separators (the Python test's assertion)
    CHECK_EQ(out[0]["id"].int_or(0), 7);
    CHECK(out[0]["result"]["auth"].bool_or(false));
    CHECK_EQ(std::string(out[0]["result"]["path"].string_or("")), std::string("/v1/mcp"));
    CHECK_EQ(std::string(out[0]["result"]["accept"].string_or("")), std::string("application/json, text/event-stream"));
    CHECK_EQ(std::string(out[0]["result"]["body"].string_or("")), std::string("{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/list\"}"));
    CHECK(r.out.find("caf\\u00e9") != std::string::npos);   // ensure_ascii, as json.dumps
    CHECK_EQ(std::string(out[1]["id"].string_or("")), std::string("s-1"));
    // POSTed: the request, the notification, the batch and the last one; not the blank, broken or invalid lines
    CHECK_EQ(s.requests().size(), std::size_t{4});
    CHECK(r.out.find(kKey) == std::string::npos && r.err.find(kKey) == std::string::npos);
}

TEST(bridge_error_answers) {
    RawServer s(kPort, rpc_fake);
    RawServer other(kOtherHostPort, [](const RawRequest&, RawConn& c) { (void)c.write(reply(200, "{\"jsonrpc\": \"2.0\", \"id\": 1, \"result\": 1}")); });
    REQUIRE(s.ok());
    REQUIRE(other.ok());
    std::string in;
    for (const char* m : {"http500", "error-dict", "text", "empty", "wrongrpc", "huge", "redirect"})
        in += std::format("{{\"jsonrpc\": \"2.0\", \"id\": \"{}\", \"method\": \"{}\"}}\n", m, m);
    const Ran r = run_bridge_inprocess({}, bridge_env(kPort), in);
    CHECK_EQ(r.code, 0);
    const auto out = lines_of(r.out);
    REQUIRE(out.size() == std::size_t{7});
    auto msg = [&](std::size_t i) { return std::string(out[i]["error"]["message"].string_or("")); };
    for (std::size_t i = 0; i < out.size(); ++i) {
        CHECK_EQ(std::string(out[i]["jsonrpc"].string_or("")), std::string("2.0"));
        CHECK_EQ(out[i]["error"]["code"].int_or(0), -32000);
    }
    CHECK_EQ(msg(0), "Astrala answered HTTP 500: " + std::string(300, 'd'));
    CHECK_EQ(msg(1), std::string("Astrala answered HTTP 400: {'code': 7, 'why': 'bad'}"));
    CHECK_EQ(msg(2), std::string("Astrala answered HTTP 502: "));
    CHECK_EQ(msg(3), std::string("Astrala answered HTTP 204: "));
    CHECK_EQ(msg(4), std::string("Astrala answered HTTP 200: "));
    CHECK_EQ(msg(5), std::string("Astrala's answer is larger than 16 MB."));
    CHECK_EQ(msg(6), std::string("Astrala answered HTTP 302: "));
    CHECK_EQ(std::string(out[6]["id"].string_or("")), std::string("redirect"));
    CHECK(other.requests().empty());   // the redirect was not followed: the key went nowhere else
}

TEST(bridge_unreachable_server_and_configuration_refusals) {
    Ran r = run_bridge_inprocess({}, bridge_env(kDeadPort), "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"x\"}\n");
    CHECK_EQ(r.code, 0);
    CHECK(r.out.find("\"message\": \"Astrala answered HTTP 0: \"") != std::string::npos);
    CHECK(r.err.find(std::format("astrala-mcp: cannot reach http://127.0.0.1:{}/v1/mcp:", kDeadPort)) != std::string::npos);
    for (const char* key : {"", "sk-wrong", "AK_upper"}) {
        r = run_bridge_inprocess({}, bridge_env(kPort, key), "{}\n");
        CHECK_EQ(r.code, 2);
        CHECK_EQ(r.err, std::string("astrala-mcp: set ASTRALA_API_KEY to a personal API key (ak_...)\n"));
        CHECK(r.out.empty());
    }
    clitools::Env e = bridge_env(kPort);
    e.set("ASTRALA_URL", "http://astrala.example:8080");
    r = run_bridge_inprocess({}, e, "{}\n");
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("plain http") != std::string::npos);
    e.set("ASTRALA_URL", "file:///etc/passwd");
    r = run_bridge_inprocess({}, e, "{}\n");
    CHECK_EQ(r.code, 2);
    e.set("ASTRALA_URL", "ftp://127.0.0.1:1");
    r = run_bridge_inprocess({}, e, "{}\n");
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("not a server URL") != std::string::npos);
    e.set("ASTRALA_URL", "http://u:hunter2@127.0.0.1:1");
    r = run_bridge_inprocess({}, e, "{}\n");
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("hunter2") == std::string::npos);
    e = bridge_env(kPort, "ak_x\nX-Evil: 1");
    r = run_bridge_inprocess({}, e, "{}\n");
    CHECK_EQ(r.code, 2);
    r = run_bridge_inprocess({"--help"}, clitools::Env(), "");
    CHECK_EQ(r.code, 0);
    CHECK(r.out.find("ASTRALA_API_KEY") != std::string::npos);
}

TEST(bridge_oversized_stdin_line_is_skipped) {
    RawServer s(kPort, rpc_fake);
    REQUIRE(s.ok());
    std::string in = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"a\",\"pad\":\"" + std::string(clitools::mcp_stdio::kMaxMessageBytes, 'x') + "\"}\n";
    in += "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"b\"}\n";
    const Ran r = run_bridge_inprocess({}, bridge_env(kPort), in);
    CHECK_EQ(r.code, 0);
    const auto out = lines_of(r.out);
    REQUIRE(out.size() == std::size_t{1});
    CHECK_EQ(out[0]["id"].int_or(0), 2);
    CHECK(r.err.find("skipped a message larger than 16 MB") != std::string::npos);
    CHECK_EQ(s.requests().size(), std::size_t{1});
}

TEST(bridge_certificate_mismatch_is_an_unreachable_server) {
    const fs::path bad = scratch("bridge-certs");
    REQUIRE(make_certs(bad, "other.example"));
    RawServer tls_srv(kTlsPort + 2, rpc_fake, bad / "leaf.pem", bad / "leaf.key");
    REQUIRE(tls_srv.ok());
    clitools::Env e = bridge_env(kTlsPort + 2);
    e.set("ASTRALA_URL", std::format("https://localhost:{}", kTlsPort + 2));
    Ran r = run_bridge_inprocess({}, e, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"x\"}\n", tls_seams(kTlsPort + 2, bad / "ca.pem"));
    CHECK(r.out.find("Astrala answered HTTP 0: ") != std::string::npos);
    CHECK(tls_srv.requests().empty());
    // the same server under its own name works through the bridge
    const fs::path good = scratch("bridge-certs-good");
    REQUIRE(make_certs(good, "localhost"));
    RawServer tls_ok(kTlsPort + 3, rpc_fake, good / "leaf.pem", good / "leaf.key");
    REQUIRE(tls_ok.ok());
    e.set("ASTRALA_URL", std::format("https://localhost:{}", kTlsPort + 3));
    r = run_bridge_inprocess({}, e, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"x\"}\n", tls_seams(kTlsPort + 3, good / "ca.pem"));
    CHECK(r.out.find("\"result\"") != std::string::npos);
}

TEST(bridge_binary_exits_when_stdin_closes) {
    RawServer s(kPort, rpc_fake);
    REQUIRE(s.ok());
    astrala::proc::SpawnOptions o;
    o.argv = {bridge_bin()};
    o.env.set("ASTRALA_URL", std::format("http://127.0.0.1:{}", kPort)).set("ASTRALA_API_KEY", kKey).set("PATH", "/usr/bin:/bin");
    o.in = astrala::proc::Stdio::pipe();
    o.out = astrala::proc::Stdio::file(scratch("bridge-bin") / "out");
    o.err = astrala::proc::Stdio::file(scratch_root() / "bridge-bin" / "err");
    auto p = astrala::proc::Process::spawn(o);
    REQUIRE(p.has_value());
    {
        auto in = p->take_stdin();
        const std::string msg = "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/list\"}\n";
        REQUIRE(astrala::proc::write_all(in.get(), msg, std::chrono::seconds(10)).has_value());
        std::this_thread::sleep_for(300ms);
        CHECK(p->running());   // waits for more input
    }   // stdin closed
    auto st = p->wait_for(10s);
    REQUIRE(st.has_value());
    CHECK_EQ(st->returncode(), 0);
    const std::string out = read_file(scratch_root() / "bridge-bin" / "out");
    CHECK(out.find("\"id\": 11") != std::string::npos);
}

// Fixed-seed mutation loop over stdin: every run ends with exit 0 and only JSON lines on stdout.
TEST(bridge_mutation_loop_stdin) {
    RawServer s(kPort, rpc_fake);
    REQUIRE(s.ok());
    std::mt19937 rng(0x6d63'7006U);
    const std::vector<std::string> samples{"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}\n",
                                           "{\"jsonrpc\":\"2.0\",\"method\":\"n\"}\r\n", "{\"id\":[1,{\"a\":null}]}\r",
                                           "\n\n", "{\"id\": 1e400}\n", "[[[[[[[[[[]]]]]]]]]]\n"};
    for (int i = 0; i < 300; ++i) {
        std::string in;
        for (int k = 0; k < 3; ++k) in += samples[rng() % samples.size()];
        const auto edits = rng() % 6;
        for (unsigned k = 0; k < edits && !in.empty(); ++k) {
            const auto pos = rng() % in.size();
            switch (rng() % 3) {
                case 0: in[pos] = static_cast<char>(rng() % 256); break;
                case 1: in.insert(pos, 1, static_cast<char>(rng() % 256)); break;
                default: in.erase(pos, 1); break;
            }
        }
        const Ran r = run_bridge_inprocess({}, bridge_env(kPort), in);
        CHECK_EQ(r.code, 0);
        for (const auto& j : lines_of(r.out)) CHECK(j.is_object());
    }
}
