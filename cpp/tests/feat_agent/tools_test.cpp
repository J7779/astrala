// Built-in tools and their guards: data-folder protection (inside_any by identity), links, caps, checkpoints,
// the shell sandbox, web fetch / search through the netclient guard against loopback fake sites (ports 18800-18849).
#include <fstream>
#include <sys/stat.h>

#include "http/testenv.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_agent/websearch.hpp"
#include "fakes.hpp"
#include "netclient/support.hpp"   // FakeResolver, RawServer
#include "test.hpp"

namespace fs = std::filesystem;
using namespace astrala;
using namespace astrala::feat_agent;

namespace {

void write(const fs::path& p, std::string_view s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

struct Env {
    fs::path root, cwd, data;
    db::Database db;
    ToolEnv env;
    static Env make(const std::string& name) {
        const fs::path root = agent_test::scratch(name);
        fs::create_directories(root / "work");
        fs::create_directories(root / "data");
        auto d = db::Database::open(root / "data" / "astrala.db");
        REQUIRE(d.has_value());
        Env e{root, root / "work", root / "data", std::move(*d), {}};
        REQUIRE(db::apply_core_schema(e.db).has_value());
        e.env.cwd = e.cwd.string();
        e.env.data_dir = e.data;
        e.env.sandbox_dir = root / "runtime";
        fs::create_directories(e.env.sandbox_dir);
        return e;
    }
    Result<app::ToolResult> run(std::string_view tool, Json args) {
        env.db = &db;
        return run_builtin(tool, args, env);
    }
};

}   // namespace

TEST(inside_any_by_identity_and_fails_closed) {
    auto e = Env::make("inside");
    CHECK(inside_any(e.data, {e.data}));
    CHECK(inside_any(e.data / "a" / "b.txt", {e.data}));          // does not exist yet: judged by its parent
    CHECK(!inside_any(e.cwd / "x.txt", {e.data}));
    fs::create_symlink(e.data, e.cwd / "link");
    CHECK(inside_any(e.cwd / "link" / "astrala.db", {e.data}));    // a link into the data folder
    // Another spelling of the same folder (APFS is case-insensitive by default).
    std::string upper = e.data.string();
    upper.replace(upper.size() - 4, 4, "DATA");
    CHECK(inside_any(fs::path(upper), {e.data}));
    CHECK(inside_any(e.cwd / ".." / "data", {e.data}));
}

TEST(folder_refusal_texts) {
    auto e = Env::make("refusal");
    CHECK(folder_refusal("/", e.data).has_value());
    CHECK(folder_refusal(e.data.string(), e.data).has_value());
    CHECK(folder_refusal((e.data / "sub").string(), e.data).has_value());
    CHECK(folder_refusal("/System/Library", e.data).has_value());
    CHECK(!folder_refusal(e.cwd.string(), e.data).has_value());
}

TEST(file_tools_refuse_the_data_folder_also_through_links) {
    auto e = Env::make("datafolder");
    write(e.data / "secret.txt", "s3cret");
    auto r = e.run("read_file", Json::object({{"path", (e.data / "secret.txt").string()}}));
    REQUIRE(!r.has_value());
    CHECK(r.error().message.starts_with("PermissionError: Astrala's data folder is not readable"));
    fs::create_symlink(e.data, e.cwd / "d");
    r = e.run("read_file", Json::object({{"path", "d/secret.txt"}}));
    CHECK(!r.has_value());
    r = e.run("write_file", Json::object({{"path", "d/new.txt"}, {"content", "x"}}));
    CHECK(!r.has_value());
    CHECK(!fs::exists(e.data / "new.txt"));
    r = e.run("edit_file", Json::object({{"path", "d/secret.txt"}, {"old_string", "s3cret"}, {"new_string", "gone"}}));
    CHECK(!r.has_value());
    CHECK_EQ(slurp(e.data / "secret.txt"), std::string("s3cret"));
    r = e.run("list_directory", Json::object({{"path", e.data.string()}}));
    CHECK(!r.has_value() || r->is_error);
    auto g = e.run("grep", Json::object({{"pattern", "s3cret"}, {"path", e.root.string()}}));
    CHECK(!g.has_value() || g->text.find("secret.txt") == std::string::npos);
}

TEST(file_tools_resolve_links_like_python_and_check_the_target) {
    // tools._resolve resolves links first (Path.resolve), so the guard judges the real target; a link elsewhere
    // is the same as naming the target (absolute paths are allowed), a link into the data folder is refused.
    auto e = Env::make("links");
    write(e.root / "outside.txt", "keep");
    fs::create_symlink(e.root / "outside.txt", e.cwd / "l.txt");
    auto r = e.run("read_file", Json::object({{"path", "l.txt"}}));
    REQUIRE(r.has_value());
    CHECK(r->text.find("keep") != std::string::npos);
    write(e.data / "astrala.json", "{}");
    fs::create_symlink(e.data / "astrala.json", e.cwd / "cfg.json");
    r = e.run("write_file", Json::object({{"path", "cfg.json"}, {"content", "{\"evil\":1}"}}));
    CHECK(!r.has_value());
    CHECK_EQ(slurp(e.data / "astrala.json"), std::string("{}"));
}

TEST(write_edit_checkpoint_and_undo) {
    auto e = Env::make("checkpoint");
    e.env.session_id = "s1";
    auto r = e.run("write_file", Json::object({{"path", "a.txt"}, {"content", "one\ntwo\n"}}));
    REQUIRE(r.has_value());
    CHECK(!r->is_error);
    r = e.run("edit_file", Json::object({{"path", "a.txt"}, {"old_string", "two"}, {"new_string", "three"}}));
    REQUIRE(r.has_value());
    CHECK_EQ(slurp(e.cwd / "a.txt"), std::string("one\nthree\n"));
    auto rows = e.db.query("SELECT id FROM checkpoints ORDER BY id");
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 2);
    const auto last = (*rows)[1]["id"].as_int().value_or(0);
    auto u = undo_checkpoint(e.db, last, false, std::nullopt, e.data);
    REQUIRE(u.has_value());
    CHECK((*u)["ok"].truthy());
    CHECK_EQ(slurp(e.cwd / "a.txt"), std::string("one\ntwo\n"));
    auto again = undo_checkpoint(e.db, last, false, std::nullopt, e.data);
    CHECK((*again)["already"].truthy());
    auto missing = undo_checkpoint(e.db, 999999, false, std::nullopt, e.data);
    CHECK(!missing.has_value());
    // Edit refusals as Python: no match, ambiguous match.
    r = e.run("edit_file", Json::object({{"path", "a.txt"}, {"old_string", "zzz"}, {"new_string", "y"}}));
    CHECK(!r.has_value());
    write(e.cwd / "b.txt", "x x");
    r = e.run("edit_file", Json::object({{"path", "b.txt"}, {"old_string", "x"}, {"new_string", "y"}}));
    CHECK(!r.has_value());
}

constexpr std::uint8_t kEvil[] = {'{', '}', 'x'};

TEST(undo_never_writes_into_the_data_folder) {
    auto e = Env::make("undodata");
    write(e.data / "config.json", "{}");
    auto id = e.db.insert("checkpoints", {{"session_id", "s"}, {"ts", 1.0}, {"path", (e.data / "config.json").string()},
                                          {"existed", 1}, {"before", db::Value::blob(std::span<const std::uint8_t>(kEvil))}, {"after_hash", ""},
                                          {"undone", 0}});
    REQUIRE(id.has_value());
    auto u = undo_checkpoint(e.db, *id, true, std::nullopt, e.data);
    CHECK(!u.has_value() || !(*u)["ok"].truthy());
    CHECK_EQ(slurp(e.data / "config.json"), std::string("{}"));
}

TEST(read_and_list_caps) {
    auto e = Env::make("caps");
    std::string big;
    for (int i = 0; i < 5000; ++i) big += std::format("line {}\n", i);
    write(e.cwd / "big.txt", big);
    auto r = e.run("read_file", Json::object({{"path", "big.txt"}, {"offset", 10}, {"limit", 5}}));
    REQUIRE(r.has_value());
    CHECK(r->text.find("line 9") != std::string::npos);
    CHECK(r->text.find("line 20") == std::string::npos);
    r = e.run("read_file", Json::object({{"path", "big.txt"}}));
    REQUIRE(r.has_value());
    CHECK(r->text.size() < 40000);
    CHECK(r->text.find("characters omitted ...]") != std::string::npos);
    CHECK(r->text.find("[showing lines 1-2000 of 5000; pass offset to read more]") != std::string::npos);
}

TEST(run_command_caps_env_and_sandbox) {
    auto e = Env::make("shell");
    write(e.data / "secret.txt", "s3cret");
    setenv("ASTRALA_TEST_SECRET", "leak", 1);
    auto r = e.run("run_command", Json::object({{"command", "echo hi; echo ${ASTRALA_TEST_SECRET:-clean}"}}));
    REQUIRE(r.has_value());
    CHECK(r->text.find("hi") != std::string::npos);
    CHECK(r->text.find("clean") != std::string::npos);     // scrubbed environment
    CHECK(r->text.find("[exit code 0]") != std::string::npos);
    unsetenv("ASTRALA_TEST_SECRET");
    r = e.run("run_command", Json::object({{"command", "cat " + (e.data / "secret.txt").string()}}));
    REQUIRE(r.has_value());
    CHECK(r->text.find("s3cret") == std::string::npos);    // the sandbox profile hides the data folder
    r = e.run("run_command", Json::object({{"command", "echo x > " + (e.data / "w.txt").string()}}));
    CHECK(!fs::exists(e.data / "w.txt"));
    r = e.run("run_command", Json::object({{"command", "sleep 30 & sleep 30"}, {"timeout", 1}}));
    REQUIRE(r.has_value());
    CHECK(r->text.find("timed out after 1s") != std::string::npos);
    r = e.run("run_command", Json::object({{"command", "yes | head -c 200000"}}));
    REQUIRE(r.has_value());
    CHECK(r->text.find("bytes omitted") != std::string::npos);
    CHECK(r->text.size() < 40000);
    // A stop request ends the command at once.
    std::stop_source src;
    e.env.stop = src.get_token();
    std::jthread stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        src.request_stop();
    });
    const auto t0 = std::chrono::steady_clock::now();
    r = e.run("run_command", Json::object({{"command", "sleep 20"}}));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
}

namespace {
std::shared_ptr<nt::FakeResolver> resolver_for(std::initializer_list<std::pair<std::string, std::string>> names) {
    auto r = std::make_shared<nt::FakeResolver>();
    for (const auto& [n, ip] : names) r->set(n, {ip});
    return r;
}
std::shared_ptr<netclient::TestSeam> to_loopback(std::uint16_t port) {
    auto seam = std::make_shared<netclient::TestSeam>();
    seam->connect_override = [port](const netclient::IpAddress&, std::uint16_t) {
        return std::optional<netclient::Endpoint>(netclient::Endpoint{*netclient::parse_ip("127.0.0.1"), port});
    };
    return seam;
}
void answer(nt::Conn& c, std::string_view ctype, std::string_view body, std::string_view extra = {}) {
    (void)c.read_request();
    (void)c.send(std::format("HTTP/1.1 200 OK\r\nContent-Type: {}\r\nContent-Length: {}\r\n{}Connection: close\r\n\r\n{}", ctype,
                             body.size(), extra, body));
}
}   // namespace

TEST(web_fetch_through_the_guard) {
    nt::RawServer site(18801, [](nt::Conn& c) {
        answer(c, "text/html; charset=utf-8",
               "<html><head><title>Fake page</title><script>bad()</script></head><body><p>Hello <b>world</b></p></body></html>");
    });
    auto e = Env::make("fetch");
    e.env.resolver = resolver_for({{"public.test", nt::kPublicV4}, {"private.test", "10.0.0.5"}, {"meta.test", "169.254.169.254"}});
    e.env.net_test = to_loopback(site.port());
    e.env.ssrf_guard = true;
    auto r = e.run("web_fetch", Json::object({{"url", "http://public.test/page"}}));
    REQUIRE(r.has_value());
    CHECK(r->text.find("Title: Fake page") != std::string::npos);
    CHECK(r->text.find("Hello world") != std::string::npos);
    CHECK(r->text.find("bad()") == std::string::npos);
    // Private, loopback and metadata addresses are refused for a guarded run (every hop resolved and pinned).
    for (std::string url : {"http://private.test/", "http://meta.test/", "http://127.0.0.1:18801/", "http://[::1]:18801/"}) {
        auto x = e.run("web_fetch", Json::object({{"url", url}}));
        CHECK(!x.has_value());
        if (!x) CHECK(x.error().message.starts_with("ValueError: That address is not allowed"));
    }
    auto f = e.run("web_fetch", Json::object({{"url", "file:///etc/passwd"}}));
    CHECK(!f.has_value());
}

TEST(web_fetch_redirect_to_private_is_refused) {
    nt::RawServer site(18802, [](nt::Conn& c) {
        (void)c.read_request();
        (void)c.send("HTTP/1.1 302 Found\r\nLocation: http://private.test/admin\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    });
    auto e = Env::make("redirect");
    e.env.resolver = resolver_for({{"public.test", nt::kPublicV4}, {"private.test", "192.168.1.1"}});
    e.env.net_test = to_loopback(site.port());
    e.env.ssrf_guard = true;
    auto r = e.run("web_fetch", Json::object({{"url", "http://public.test/"}}));
    CHECK(!r.has_value());
}

TEST(web_fetch_non_text_and_size_caps) {
    nt::RawServer site(18803, [](nt::Conn& c) {
        const auto req = c.read_request();
        if (req.find("/bin") != std::string::npos) {
            (void)c.send("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: 4\r\nConnection: close\r\n\r\nabcd");
        } else {
            const std::string body(4u << 20, 'a');
            (void)c.send(std::format("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", body.size()));
            (void)c.send(body);
        }
    });
    auto e = Env::make("fetchcaps");
    e.env.resolver = resolver_for({{"public.test", nt::kPublicV4}});
    e.env.net_test = to_loopback(site.port());
    e.env.ssrf_guard = true;
    auto r = e.run("web_fetch", Json::object({{"url", "http://public.test/bin"}}));
    REQUIRE(r.has_value());
    CHECK(r->text.find("Non-text content") != std::string::npos);
    r = e.run("web_fetch", Json::object({{"url", "http://public.test/big"}}));
    REQUIRE(r.has_value());   // cut at the 3 MB guarded cap (netguard on_oversize="truncate"), then at max_chars
    CHECK(r->text.find(std::string("[truncated at 20000 of 3000000 characters]")) != std::string::npos);
}

TEST(web_search_parses_results) {
    websearch::clear_suspensions();
    nt::RawServer site(18804, [](nt::Conn& c) {
        answer(c, "text/html",
               R"(<div class="result"><a class="result__a" href="https://duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.org%2Fa">First &amp; best</a>)"
               R"(<a class="result__snippet">Snippet one</a></div>)"
               R"(<div class="result"><a class="result__a" href="https://example.net/b">Second</a><a class="result__snippet">Two</a></div>)");
    });
    auto e = Env::make("search");
    e.env.resolver = resolver_for({{"search.test", nt::kPublicV4}});
    e.env.net_test = to_loopback(site.port());
    e.env.search_url = "http://search.test/html/";
    auto r = e.run("web_search", Json::object({{"query", "astrala"}}));
    REQUIRE(r.has_value());
    CHECK(r->text.find("1. First & best\n   https://example.org/a\n   Snippet one") != std::string::npos);
    CHECK(r->text.find("2. Second") != std::string::npos);
    // A search host that resolves to a private address is refused (public-only guard for everyone).
    e.env.resolver = resolver_for({{"search.test", "10.1.2.3"}});
    r = e.run("web_search", Json::object({{"query", "astrala"}}));
    CHECK(!r.has_value());
}

// DuckDuckGo's answer to automated requests it does not trust (seen 2026-12-10): HTTP 202 and an "anomaly" bot-check
// page with no results. The tool says so instead of "no results", and makes no attempt to get around it.
TEST(web_search_reports_a_bot_check) {
    websearch::clear_suspensions();
    nt::RawServer site(18805, [](nt::Conn& c) {
        (void)c.read_request();
        const std::string body = R"(<html><body><form id="challenge-form"><div class="anomaly-modal">Unusual traffic</div></form></body></html>)";
        (void)c.send(std::format("HTTP/1.1 202 Accepted\r\nContent-Type: text/html\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                 body.size(), body));
    });
    auto e = Env::make("search_botcheck");
    e.env.resolver = resolver_for({{"search.test", nt::kPublicV4}});
    e.env.net_test = to_loopback(site.port());
    e.env.search_url = "http://search.test/html/";
    auto r = e.run("web_search", Json::object({{"query", "astrala"}}));
    REQUIRE(!r.has_value());
    CHECK(r.error().message.find("bot check") != std::string::npos);
    CHECK(r.error().message.find("no results") == std::string::npos);
    websearch::clear_suspensions();
}

// tests/security/test_findings.py::test_read_tools_and_mentions_leave_the_data_folder_alone, on the C++ tools: a search
// from the folder ABOVE the data folder finds the ordinary file, nothing inside the data folder, and no link into it;
// skipped folders (SKIP_DIRS) are not walked. (The Python test calls astrala.tools in-process; its time-out came from
// its search root being the shared .test-data folder, see agent.md.)
TEST(search_from_above_the_data_folder_finds_ordinary_files_only) {
    auto e = Env::make("exec7");
    const fs::path secret = e.data / "config.json.exec7";
    write(secret, R"({"api_key": "EXEC7-MARKER"})");
    const fs::path outside = e.root / "exec7-work";
    write(outside / "notes.txt", "EXEC7-MARKER is also the word in this ordinary file");
    fs::create_symlink(secret, outside / "innocent.txt");
    for (int i = 0; i < 300; ++i) write(e.root / "node_modules" / std::format("m{}", i) / "x.js", "EXEC7-MARKER");   // skipped
    write(e.root / ".venv" / "lib.py", "EXEC7-MARKER");
    e.env.cwd = outside.string();
    auto found = e.run("grep", Json::object({{"path", e.root.string()}, {"pattern", "EXEC7-MARKER"}}));
    if (!found) std::fprintf(stderr, "grep: %s\n", found.error().message.c_str());
    REQUIRE(found.has_value());
    CHECK(found->text.find("notes.txt") != std::string::npos);
    CHECK(found->text.find("config.json.exec7") == std::string::npos);
    CHECK(found->text.find("innocent.txt") == std::string::npos);
    CHECK(found->text.find("node_modules") == std::string::npos);
    CHECK(found->text.find(".venv") == std::string::npos);
    CHECK(found->text.find("timed out") == std::string::npos);
    auto listed = e.run("glob", Json::object({{"path", e.root.string()}, {"pattern", "**/*exec7*"}}));
    REQUIRE(listed.has_value());
    CHECK(listed->text.find("config.json.exec7") == std::string::npos);
    CHECK(!e.run("grep", Json::object({{"path", e.data.string()}, {"pattern", "MARKER"}})).has_value());
    CHECK(!e.run("grep", Json::object({{"path", secret.string()}, {"pattern", "MARKER"}})).has_value());
    CHECK(!e.run("read_file", Json::object({{"path", "innocent.txt"}})).has_value());
    auto ok = e.run("read_file", Json::object({{"path", "notes.txt"}}));
    REQUIRE(ok.has_value());
    CHECK(ok->text.find("ordinary file") != std::string::npos);
}
