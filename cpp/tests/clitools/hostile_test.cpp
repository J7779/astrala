// `astrala` against hostile and broken servers (fakes written byte by byte): oversized, slow and dribbling answers,
// invalid JSON, redirects to another host, refusals, a hostile run id, broken event streams and reconnects,
// certificates that do not match, Ctrl-C, a closed stdout, and the key-handling rules. Most run in process; the
// signal and pipe tests run the real `astrala` binary.
#include <csignal>
#include <sys/stat.h>
#include <thread>

#include "astrala/clitools/cli.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace tt;
using namespace astrala;
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kKey = "ak_HOSTILE-TEST-KEY-7f3e9a";

clitools::Env env_for(std::uint16_t port, bool with_key = true) {
    clitools::Env e;
    e.set("HOME", (scratch_root() / "hostile-home").string());
    e.set("ASTRALA_URL", std::format("http://127.0.0.1:{}", port));
    if (with_key) e.set("ASTRALA_API_KEY", kKey);
    return e;
}

void no_key_leak(const Ran& r) {
    CHECK(r.out.find(kKey) == std::string::npos);
    CHECK(r.err.find(kKey) == std::string::npos);
}

std::string sse(long id, const Json& ev) { return std::format("id: {}\ndata: {}\n\n", id, ev.dump()); }

// A run fake: POST /api/runs -> id, events from `events`, GET /api/runs/<id> -> row.
struct RunFake {
    std::function<void(const RawRequest&, RawConn&)> events;
    Json row = Json::object({{"id", "r1"}, {"status", "done"}, {"result", "ok"}});
    std::string run_id = "r1";
    void operator()(const RawRequest& r, RawConn& c) const {
        if (r.method == "POST" && r.path == "/api/runs") (void)c.write(reply(200, Json::object({{"id", run_id}}).dump()));
        else if (r.path.ends_with("/events")) events(r, c);
        else if (r.method == "POST" && r.path.ends_with("/cancel")) (void)c.write(reply(200, "{\"ok\": true}"));
        else (void)c.write(reply(200, row.dump()));
    }
};

const char* kSseHead = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n";

}   // namespace

TEST(hostile_oversized_answer_is_refused) {
    RawServer s(kHostilePort, [](const RawRequest&, RawConn& c) {
        const std::string big(clitools::cli::kMaxResponseBytes + 1024, 'x');
        (void)c.write(reply(200, "{\"models\": [\"" + big + "\"]}"));
    });
    REQUIRE(s.ok());
    const Ran r = run_cli_inprocess({"models"}, env_for(kHostilePort));
    CHECK_EQ(r.code, 1);
    CHECK(r.err.find("larger than 16 MB") != std::string::npos);
    no_key_leak(r);
}

TEST(hostile_silent_server_times_out) {
    RawServer s(kHostilePort + 1, [](const RawRequest&, RawConn& c) {
        (void)c.write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 100\r\n\r\n{");
        (void)c.pause(20s);
    });
    REQUIRE(s.ok());
    const auto t0 = std::chrono::steady_clock::now();
    const Ran r = run_cli_inprocess({"--timeout", "0.5", "models"}, env_for(kHostilePort + 1));
    CHECK_EQ(r.code, 3);
    CHECK(r.err.find("Cannot reach Astrala at http://127.0.0.1:19761/: ReadTimeout") != std::string::npos);
    CHECK(std::chrono::steady_clock::now() - t0 < 4500ms);   // the 2 s stall limit, not the 5 s total limit
}

TEST(hostile_dribbling_server_hits_the_total_limit) {
    RawServer s(kHostilePort + 2, [](const RawRequest&, RawConn& c) {
        (void)c.write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 100000\r\n\r\n[");
        for (int i = 0; i < 400 && c.write(" "); ++i)
            if (!c.pause(100ms)) break;
    });
    REQUIRE(s.ok());
    const auto t0 = std::chrono::steady_clock::now();
    const Ran r = run_cli_inprocess({"--timeout", "0.5", "status"}, env_for(kHostilePort + 2));
    CHECK_EQ(r.code, 3);
    const auto took = std::chrono::steady_clock::now() - t0;
    CHECK(took >= 4s && took < 20s);   // 10 x 0.5 s, at least 5 s
}

TEST(hostile_invalid_json_and_non_objects) {
    std::atomic<int> which{0};
    RawServer s(kHostilePort + 3, [&](const RawRequest&, RawConn& c) {
        const int w = which.load();
        (void)c.write(reply(200, w == 0 ? "{not json" : w == 1 ? "[1, 2]" : "\"str\""));
    });
    REQUIRE(s.ok());
    for (int w = 0; w < 3; ++w) {
        which = w;
        const Ran r = run_cli_inprocess({"models"}, env_for(kHostilePort + 3));
        CHECK_EQ(r.code, 1);
        CHECK(r.err.find("not a JSON object") != std::string::npos);
    }
}

TEST(hostile_redirects_are_never_followed) {
    RawServer other(kOtherHostPort, [](const RawRequest&, RawConn& c) { (void)c.write(reply(200, "{\"models\": []}")); });
    REQUIRE(other.ok());
    const std::string loc = std::format("Location: http://localhost:{}/api/models\r\n", kOtherHostPort);
    std::atomic<int> where{0};   // 0: on /api/models, 1: on POST /api/runs, 2: on the event stream
    RunFake fake;
    fake.events = [&](const RawRequest&, RawConn& c) { (void)c.write(reply(302, "", "text/plain", loc)); };
    RawServer s(kHostilePort + 4, [&](const RawRequest& r, RawConn& c) {
        if (where == 0 || (where == 1 && r.method == "POST")) return (void)c.write(reply(302, "{\"models\": []}", "application/json", loc));
        fake(r, c);
    });
    REQUIRE(s.ok());
    Ran r = run_cli_inprocess({"models"}, env_for(kHostilePort + 4));
    CHECK_EQ(r.code, 1);
    CHECK(r.err.find("redirect (302)") != std::string::npos);
    where = 1;
    r = run_cli_inprocess({"--no-tools", "hi"}, env_for(kHostilePort + 4));
    CHECK_EQ(r.code, 1);
    where = 2;
    r = run_cli_inprocess({"--no-tools", "hi"}, env_for(kHostilePort + 4));
    CHECK_EQ(r.code, 1);
    CHECK(r.err.find("redirect (302)") != std::string::npos);
    CHECK(other.requests().empty());   // the key never reached the other host
    no_key_leak(r);
}

TEST(hostile_refusals_map_to_exit_codes) {
    std::atomic<int> which{0};
    RawServer s(kHostilePort + 5, [&](const RawRequest&, RawConn& c) {
        switch (which.load()) {
            case 0: (void)c.write(reply(401, "{\"detail\": \"Sign in first.\"}")); break;
            case 1: (void)c.write(reply(403, "{\"detail\": \"This key may not use runs.\"}")); break;
            case 2: (void)c.write(reply(403, "{\"detail\": \"Admins only.\"}")); break;
            case 3: (void)c.write(reply(500, std::string(400, 'E') + "\x1b[31m", "text/plain")); break;
            default: (void)c.write(reply(422, "{\"detail\": [{\"loc\": [\"body\"], \"msg\": \"bad\"}]}")); break;
        }
    });
    REQUIRE(s.ok());
    which = 0;
    Ran r = run_cli_inprocess({"status"}, env_for(kHostilePort + 5));
    CHECK_EQ(r.code, 4);
    CHECK(r.err.find("Not signed in: set ASTRALA_API_KEY or a key file (see --help).") != std::string::npos);
    which = 1;
    r = run_cli_inprocess({"status"}, env_for(kHostilePort + 5));
    CHECK_EQ(r.code, 4);
    CHECK(r.err.find("Server refused (403): This key may not use runs.") != std::string::npos);
    which = 2;
    r = run_cli_inprocess({"status"}, env_for(kHostilePort + 5));
    CHECK_EQ(r.code, 1);
    which = 3;
    r = run_cli_inprocess({"models"}, env_for(kHostilePort + 5));
    CHECK_EQ(r.code, 1);
    CHECK(r.err.find("Server refused (500): " + std::string(300, 'E') + "\n") != std::string::npos);
    CHECK(r.err.find('\x1b') == std::string::npos);
    which = 4;
    r = run_cli_inprocess({"models"}, env_for(kHostilePort + 5));
    CHECK_EQ(r.code, 1);
    CHECK(r.err.find("Server refused (422): [{'loc': ['body'], 'msg': 'bad'}]") != std::string::npos);
}

TEST(hostile_run_id_is_not_used_in_a_path) {
    RunFake fake;
    fake.run_id = "../../api/admin/users";
    fake.events = [](const RawRequest&, RawConn& c) { (void)c.write(kSseHead); };
    RawServer s(kHostilePort + 6, [&](const RawRequest& r, RawConn& c) { fake(r, c); });
    REQUIRE(s.ok());
    const Ran r = run_cli_inprocess({"--no-tools", "hi"}, env_for(kHostilePort + 6));
    CHECK_EQ(r.code, 1);
    CHECK(r.err.find("usable run id") != std::string::npos);
    CHECK_EQ(s.requests().size(), std::size_t{1});
}

TEST(hostile_event_stream_bad_event_and_huge_line) {
    std::atomic<int> which{0};
    RunFake fake;
    fake.events = [&](const RawRequest&, RawConn& c) {
        (void)c.write(kSseHead);
        if (which == 0) (void)c.write("id: 1\ndata: {broken\n\n");
        else if (which == 1) (void)c.write("id: 1\ndata: [1]\n\n");
        else (void)c.write("data: \"" + std::string(clitools::cli::kMaxEventLineBytes + 10, 'a'));
    };
    RawServer s(kHostilePort + 7, [&](const RawRequest& r, RawConn& c) { fake(r, c); });
    REQUIRE(s.ok());
    for (int w = 0; w < 3; ++w) {
        which = w;
        const Ran r = run_cli_inprocess({"--no-tools", "hi"}, env_for(kHostilePort + 7));
        CHECK_EQ(r.code, 1);
        CHECK(r.err.find(w < 2 ? "not a JSON object" : "longer than 4 MB") != std::string::npos);
    }
}

TEST(hostile_dropped_stream_reconnects_with_last_event_id_then_gives_up) {
    std::atomic<int> n{0};
    RunFake fake;
    fake.events = [&](const RawRequest&, RawConn& c) {
        const int k = n.fetch_add(1);
        (void)c.write(kSseHead);
        if (k == 0) {
            (void)c.write(sse(3, Json::object({{"type", "text"}, {"text", "a"}})));
            (void)c.write("id: x\ndata: {\"type\": \"notice\", \"message\": \"no id\"}\n\n");
        }
        if (k == 1) (void)c.write(sse(7, Json::object({{"type", "text"}, {"text", "b"}})));
        // then close without an end frame
    };
    RawServer s(kHostilePort + 8, [&](const RawRequest& r, RawConn& c) { fake(r, c); });
    REQUIRE(s.ok());
    const Ran r = run_cli_inprocess({"--no-tools", "hi"}, env_for(kHostilePort + 8));
    CHECK_EQ(r.code, 3);
    CHECK(r.err.find("Lost the connection to the server.") != std::string::npos);
    CHECK_EQ(r.out, std::string("ab"));
    std::vector<std::string> ids;
    for (const auto& q : s.requests())
        if (q.path.ends_with("/events")) ids.push_back(q.header("last-event-id"));
    REQUIRE(ids.size() == std::size_t{6});   // the first try + 5 reconnects
    CHECK_EQ(ids[0], std::string("0"));
    CHECK_EQ(ids[1], std::string("3"));
    CHECK_EQ(ids[2], std::string("7"));
    CHECK_EQ(ids[5], std::string("7"));
}

TEST(hostile_text_mode_lines_and_terminal_escapes) {
    RunFake fake;
    fake.row = Json::object({{"id", "r1"}, {"status", "failed"}, {"error", "model broke \x1b]0;pwned\x07"}});
    fake.events = [&](const RawRequest&, RawConn& c) {
        (void)c.write(kSseHead);
        (void)c.write(": keep-alive\n\n");
        (void)c.write(sse(1, Json::object({{"type", "run_status"}, {"status", "queued"}})));
        (void)c.write(sse(2, Json::object({{"type", "tool_call"}, {"name", "write_file"},
                                           {"arguments", Json::object({{"path", std::string(300, 'p')}})}})));
        (void)c.write(sse(3, Json::object({{"type", "permission"}, {"name", "write_file"}})));
        (void)c.write(sse(4, Json::object({{"type", "notice"}, {"message", "careful\x1b[2J"}})));
        (void)c.write(sse(5, Json::object({{"type", "text"}, {"text", "sub"}, {"parent", "c1"}})));
        (void)c.write(sse(6, Json::object({{"type", "text"}, {"text", "Hello"}})));
        (void)c.write(sse(7, Json::object({{"type", "end"}, {"status", "failed"}})));
    };
    RawServer s(kHostilePort + 9, [&](const RawRequest& r, RawConn& c) { fake(r, c); });
    REQUIRE(s.ok());
    Ran r = run_cli_inprocess({"--no-tools", "hi"}, env_for(kHostilePort + 9));
    CHECK_EQ(r.code, 1);
    CHECK_EQ(r.out, std::string("Hello\n"));
    CHECK(r.err.find("[queued] waiting for a free slot\xe2\x80\xa6\n") != std::string::npos);
    CHECK(r.err.find("[tool] write_file {\"path\": \"" + std::string(200 - 10, 'p') + "\n") != std::string::npos);
    CHECK(r.err.find("[approval] write_file: refused (headless; use --allow write_file)\n") != std::string::npos);
    CHECK(r.err.find("[notice] careful?[2J\n") != std::string::npos);
    CHECK(r.err.find("astrala-cli: model broke ?]0;pwned?\n") != std::string::npos);
    CHECK(r.err.find('\x1b') == std::string::npos);
    r = run_cli_inprocess({"-q", "--no-tools", "hi"}, env_for(kHostilePort + 9));
    CHECK(r.err.find("[tool]") == std::string::npos && r.err.find("[approval]") == std::string::npos);
    r = run_cli_inprocess({"--output-format", "stream-json", "--no-tools", "hi"}, env_for(kHostilePort + 9));
    CHECK(r.out.find("{\"type\": \"text\", \"text\": \"sub\", \"parent\": \"c1\"}\n") != std::string::npos);
    CHECK(r.out.find("\"end\"") == std::string::npos);
    r = run_cli_inprocess({"--json", "--no-tools", "hi"}, env_for(kHostilePort + 9));
    CHECK_EQ(r.out, std::string("{\"id\": \"r1\", \"status\": \"failed\", \"result\": null, \"error\": \"model broke \\u001b]0;pwned\\u0007\", "
                                "\"session_id\": null, \"model\": null, \"prompt_tokens\": null, \"output_tokens\": null}\n"));
}

namespace {
class FakeResolver final : public netclient::Resolver {
public:
    Result<std::vector<netclient::IpAddress>> resolve(std::string_view, std::uint16_t, const netclient::ResolveContext&) override {
        return std::vector<netclient::IpAddress>{*netclient::parse_ip("203.0.113.5")};
    }
};
}   // namespace

TEST(tls_certificate_is_verified) {
    const fs::path good = scratch("certs-good"), bad = scratch("certs-bad");
    REQUIRE(make_certs(good, "astrala.example"));
    REQUIRE(make_certs(bad, "other.example"));
    auto handler = [](const RawRequest& r, RawConn& c) {
        (void)c.write(reply(200, Json::object({{"models", Json(Json::Array{Json::object({{"id", "m-" + r.header("authorization").substr(0, 6)}})})}}).dump()));
    };
    RawServer ok_srv(kTlsPort, handler, good / "leaf.pem", good / "leaf.key");
    RawServer bad_srv(kTlsPort + 1, handler, bad / "leaf.pem", bad / "leaf.key");
    REQUIRE(ok_srv.ok());
    REQUIRE(bad_srv.ok());
    clitools::Env e;
    e.set("HOME", (scratch_root() / "hostile-home").string());
    e.set("ASTRALA_API_KEY", kKey);
    e.set("ASTRALA_URL", "https://astrala.example");   // a remote host: a key may go there over https
    auto seams = tls_seams(kTlsPort, good / "ca.pem");
    seams.resolver = std::make_shared<FakeResolver>();
    Ran r = run_cli_inprocess({"models"}, e, {}, seams);
    CHECK_EQ(r.code, 0);
    CHECK_EQ(r.out, std::string("m-Bearer\n"));
    // the certificate names another host
    auto seams_bad = tls_seams(kTlsPort + 1, bad / "ca.pem");
    seams_bad.resolver = std::make_shared<FakeResolver>();
    r = run_cli_inprocess({"models"}, e, {}, seams_bad);
    CHECK_EQ(r.code, 3);
    CHECK(r.err.find("Cannot reach Astrala at https://astrala.example/: ConnectError") != std::string::npos);
    // an issuer nobody trusts
    auto seams_untrusted = tls_seams(kTlsPort, bad / "ca.pem");
    seams_untrusted.resolver = std::make_shared<FakeResolver>();
    r = run_cli_inprocess({"models"}, e, {}, seams_untrusted);
    CHECK_EQ(r.code, 3);
    CHECK(bad_srv.requests().empty());
    // plain http to the same remote host: refused before any connection
    e.set("ASTRALA_URL", "http://astrala.example");
    r = run_cli_inprocess({"models"}, e, {}, seams);
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("Refusing to send an API key over plain http to a remote server. Use https.") != std::string::npos);
    no_key_leak(r);
}

TEST(key_file_rules) {
    const fs::path home = scratch("keyhome");
    const fs::path keyf = home / ".config" / "astrala" / "api_key";
    write_file(keyf, std::string(kKey) + "\n");
    set_test_mode(keyf, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read);
    clitools::Env e;
    e.set("HOME", home.string()).set("USERPROFILE", home.string());   // "~" on Windows
    e.set("ASTRALA_URL", std::format("http://127.0.0.1:{}", kDeadPort));
    Ran r = run_cli_inprocess({"status"}, e);
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("can be read by other users. Run: chmod 600 " + home.string() + "/.config/astrala/api_key") != std::string::npos);
    no_key_leak(r);
    set_test_mode(keyf, fs::perms::owner_read | fs::perms::owner_write);
    r = run_cli_inprocess({"status"}, e);   // the key is read; nothing listens
    CHECK_EQ(r.code, 3);
    // a key file that is not a regular file, or too large
    const fs::path fifo = home / "fifo";
#if ASTRALA_WINDOWS   // no FIFO in the file system: a directory is the not-a-regular-file case here
    REQUIRE(fs::create_directory(fifo));
#else
    REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
#endif
    r = run_cli_inprocess({"--key-file", fifo.string(), "status"}, e);
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("is not a regular file") != std::string::npos);
    const fs::path big = home / "big";
    write_file(big, std::string(clitools::cli::kMaxKeyFileBytes + 1, 'a'));
    set_test_mode(big, fs::perms::owner_read | fs::perms::owner_write);
    r = run_cli_inprocess({"--key-file", big.string(), "status"}, e);
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("larger than 64 KB") != std::string::npos);
    r = run_cli_inprocess({"--key-file", (home / "missing").string(), "status"}, e);
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("Key file not found: " + (home / "missing").string()) != std::string::npos);
    // a key that cannot be a header value
    clitools::Env bad = e;
    bad.set("ASTRALA_API_KEY", "ak_x\r\nX-Evil: 1");
    r = run_cli_inprocess({"status"}, bad);
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("X-Evil") == std::string::npos);
    // an empty key file means no key
    write_file(keyf, "  \n");
    r = run_cli_inprocess({"status"}, e);
    CHECK_EQ(r.code, 3);
    // user info in the URL is refused and not printed
    clitools::Env ui = e;
    ui.set("ASTRALA_URL", "http://me:hunter2@127.0.0.1:1");
    r = run_cli_inprocess({"status"}, ui);
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("hunter2") == std::string::npos);
    ui.set("ASTRALA_URL", "ftp://127.0.0.1");
    r = run_cli_inprocess({"status"}, ui);
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("Not a server URL: ftp://127.0.0.1") != std::string::npos);
}

TEST(sigint_cancels_the_run_on_the_server) {
#if ASTRALA_WINDOWS
    std::fputs("  SKIPPED: Windows has no SIGINT to send to another program (Ctrl-C comes from its console)\n", stderr);
    return;
#endif
    std::atomic<bool> streaming{false};
    RunFake fake;
    fake.events = [&](const RawRequest&, RawConn& c) {
        (void)c.write(kSseHead);
        (void)c.write(sse(1, Json::object({{"type", "text"}, {"text", "first "}})));
        streaming = true;
        (void)c.pause(20s);
    };
    RawServer srv(kOtherHostPort + 1, [&](const RawRequest& r, RawConn& c) { fake(r, c); });
    REQUIRE(srv.ok());
    astrala::proc::SpawnOptions o;
    o.argv = {cli_bin(), "--url", std::format("http://127.0.0.1:{}", kOtherHostPort + 1), "--no-tools", "hold on"};
    for (const auto& [k, v] : cli_env(scratch_root() / "sigint-home")) o.env.set(k, v);
    o.out = astrala::proc::Stdio::pipe();
    o.err = astrala::proc::Stdio::pipe();
    o.group = astrala::proc::Group::new_group;
    auto p = astrala::proc::Process::spawn(o);
    REQUIRE(p.has_value());
    auto out_fd = p->take_stdout();   // kept open: the CLI writes the first text
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    while (!streaming && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(20ms);
    REQUIRE(streaming.load());
    std::this_thread::sleep_for(200ms);
    REQUIRE(p->signal(SIGINT).has_value());
    auto st = p->wait_for(20s);
    REQUIRE(st.has_value());
    CHECK_EQ(st->returncode(), 130);
    bool cancelled = false;
    for (const auto& q : srv.requests()) cancelled = cancelled || (q.method == "POST" && q.path == "/api/runs/r1/cancel");
    CHECK(cancelled);
}

TEST(closed_stdout_ends_quietly) {
    RawServer s(kOtherHostPort + 2, [](const RawRequest&, RawConn& c) {
        Json models = Json::array();
        for (int i = 0; i < 20000; ++i) models.push_back(Json::object({{"id", std::format("model-{}", i)}}));
        (void)c.write(reply(200, Json::object({{"models", models}}).dump()));
    });
    REQUIRE(s.ok());
    astrala::proc::SpawnOptions o;
    o.argv = {cli_bin(), "--url", std::format("http://127.0.0.1:{}", kOtherHostPort + 2), "models"};
    for (const auto& [k, v] : cli_env(scratch_root() / "pipe-home")) o.env.set(k, v);
    o.out = astrala::proc::Stdio::pipe();
    o.err = astrala::proc::Stdio::pipe();
    auto p = astrala::proc::Process::spawn(o);
    REQUIRE(p.has_value());
    { auto fd = p->take_stdout(); }   // the reader goes away at once
    auto st = p->wait_for(30s);
    REQUIRE(st.has_value());
    CHECK_EQ(st->returncode(), 0);
}

TEST(stdin_larger_than_the_limit_is_refused) {
    RawServer s(kHostilePort + 6, [](const RawRequest&, RawConn& c) { (void)c.write(reply(200, "{\"id\": \"r1\"}")); });
    REQUIRE(s.ok());
    Ran r = run_cli_inprocess({"x"}, env_for(kHostilePort + 6, false), std::string(clitools::cli::kMaxStdin + 1, 'a'));
    CHECK_EQ(r.code, 2);
    CHECK(r.err.find("Standard input is larger than 1000 KB.") != std::string::npos);
    CHECK(s.requests().empty());
    r = run_cli_inprocess({"--detach", "x"}, env_for(kHostilePort + 6, false), std::string(clitools::cli::kMaxStdin, 'a'));
    CHECK_EQ(r.code, 0);
    CHECK_EQ(r.out, std::string("r1\n"));
}
