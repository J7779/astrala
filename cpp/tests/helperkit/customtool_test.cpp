// The custom-tool contract (customtool.hpp) and the `custom_tool` helper program (JavaScript, protocol v1) through
// proc::Helper. The http host function is answered here by a fake on_ask (the core side is tested in feat_helpers).
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "astrala/base/fs.hpp"
#include "astrala/helperkit/customtool.hpp"
#include "astrala/proc/helper.hpp"
#include "test.hpp"
#include <cstdio>

// JavaScriptCore exists only on macOS (src/helperkit/CMakeLists.txt): elsewhere the JavaScript programs are not built
// and the tests that run them are skipped with a note.
[[maybe_unused]] static bool skip_without_js(const char* test) {
#if ASTRALA_HAVE_JS
    (void)test;
    return false;
#else
    std::fprintf(stderr, "SKIP %s: needs JavaScriptCore (macOS only)\n", test);
    return true;
#endif
}

using namespace astrala;
using namespace std::chrono_literals;
namespace ct = astrala::helperkit::customtool;

namespace {

proc::HelperConfig tool_config(const std::string& name) {
    proc::HelperConfig c;
    c.name = "custom_tool";
    c.argv = {ASTRALA_CUSTOM_TOOL};
    std::filesystem::path p = std::filesystem::weakly_canonical(ASTRALA_NP02_SCRATCH) / "tool" / name;
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    (void)fs::create_directories(p, 0700);
    c.temp_root = std::filesystem::canonical(p);
    c.log_path = c.temp_root / "helper.log";
    c.start_timeout = 20'000ms;
    c.shutdown_grace = 2'000ms;
    return c;
}

Json run_tool(const std::string& name, const std::string& code, const Json& args = Json::object(),
              std::function<Result<Json>(std::string_view, const Json&)> on_ask = {}, std::string* log = nullptr) {
    proc::Helper h(tool_config(name));
    auto r = h.call("run", Json::object({{"code", code}, {"args", args}}),
                    {.timeout = 20'000ms, .on_event = {}, .stop = {}, .on_ask = std::move(on_ask)});
    if (!r) return Json::object({{"call_error", r.error().code}, {"message", r.error().message}});
    if (log != nullptr && (*r)["log_path"].is_string()) {
        std::ifstream f((*r)["log_path"].str());
        log->assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }
    return *r;
}

constexpr std::string_view kPythonTemplate =
    "def run(text: str, times: int = 1) -> str:\n    \"\"\"Return the text repeated.\"\"\"\n    return \" \".join([text] * times)\n";

}   // namespace

TEST(customtool_python_detection) {
    CHECK(ct::looks_like_python(kPythonTemplate));
    CHECK(ct::looks_like_python("import json\n\ndef run():\n    return 1\n"));
    CHECK(ct::looks_like_python("from pathlib import Path\n"));
    CHECK(ct::looks_like_python("import os.path as p  # comment\n"));
    CHECK(ct::looks_like_python("  def helper(x):  # indented\n"));
    for (std::string_view js : {"function run(args) { return args.text.repeat(args.times || 1); }",
                                "const run = (a) => a; // def run(x): in a comment is fine",
                                "import x from 'y';", "import { a } from \"b\"", "import('m')",
                                "let def = 1; def(2)", "const from = 1, imp = 2;", "/* import os */ 1"}) {
        CHECK(!ct::looks_like_python(js));
    }
    CHECK(ct::defines_run("function run(args) {}"));
    CHECK(ct::defines_run("async  function run (a) {}"));
    CHECK(ct::defines_run("const run = (a) => 1"));
    CHECK(ct::defines_run("  var run= function(){}"));
    CHECK(!ct::defines_run("function runner(a) {}"));
    CHECK(!ct::defines_run("const run2 = 1"));
    CHECK(!ct::defines_run(kPythonTemplate));
}

TEST(customtool_http_request_validation) {
    auto ok = ct::validate_http_request(Json::object({{"url", "https://example.com/x"}, {"headers", Json::object({{"Accept", "text/plain"}})}}));
    REQUIRE(ok.has_value());
    CHECK_EQ(std::string((*ok)["method"].str()), std::string("GET"));
    CHECK_EQ((*ok)["timeout_ms"].int_or(0), 15'000);
    CHECK_EQ((*ok)["headers"].size(), std::size_t{1});
    auto post = ct::validate_http_request(Json::object({{"url", "https://e/"}, {"method", "post"}, {"body", "{}"}, {"timeout_ms", 99'999}}));
    REQUIRE(post.has_value());
    CHECK_EQ(std::string((*post)["method"].str()), std::string("POST"));
    CHECK_EQ((*post)["timeout_ms"].int_or(0), ct::kMaxHttpTimeout.count());
    const Json bad[] = {
        Json(), Json("https://x/"), Json::object(), Json::object({{"url", ""}}),
        Json::object({{"url", std::string(ct::kMaxUrlBytes + 1, 'a')}}),
        Json::object({{"url", "https://x/"}, {"method", "DELETE"}}),
        Json::object({{"url", "https://x/"}, {"method", "PUT"}}),
        Json::object({{"url", "https://x/"}, {"headers", Json::object({{"Host", "evil"}})}}),
        Json::object({{"url", "https://x/"}, {"headers", Json::object({{"Cookie", "a=b"}})}}),
        Json::object({{"url", "https://x/"}, {"headers", Json::object({{"X-A", "a\r\nX-B: b"}})}}),
        Json::object({{"url", "https://x/"}, {"headers", Json::object({{"Bad Name", "v"}})}}),
        Json::object({{"url", "https://x/"}, {"headers", Json::object({{"X-A", 5}})}}),
        Json::object({{"url", "https://x/"}, {"headers", Json("x")}}),
        Json::object({{"url", "https://x/"}, {"body", "x"}}),                      // GET with a body
        Json::object({{"url", "https://x/"}, {"method", "POST"}, {"body", std::string(ct::kMaxRequestBody + 1, 'b')}}),
        Json::object({{"url", "https://x/"}, {"method", "POST"}, {"body", 5}}),
        Json::object({{"url", "https://x/"}, {"timeout_ms", -1}}),
        Json::object({{"url", "https://x/"}, {"timeout_ms", "10"}}),
    };
    for (const auto& b : bad) {
        auto r = ct::validate_http_request(b);
        CHECK(!r.has_value());
        if (!r) CHECK_EQ(r.error().code, std::string("invalid"));
    }
    Json many = Json::object();
    for (std::size_t i = 0; i <= ct::kMaxHttpHeaders; ++i) many.set(std::format("X-{}", i), "v");
    CHECK(!ct::validate_http_request(Json::object({{"url", "https://x/"}, {"headers", many}})).has_value());
}

TEST(customtool_runs_javascript_tools) {
    if (skip_without_js("customtool_runs_javascript_tools")) return;
    std::string log;
    auto r = run_tool("basic", "function run(args) {\n  console.log('called with', args);\n  return Array(args.times || 1).fill(args.text).join(' ');\n}",
                      Json::object({{"text", "hi"}, {"times", 3}}), {}, &log);
    CHECK(r["ok"].bool_or(false));
    CHECK_EQ(std::string(r["result"].str()), std::string("hi hi hi"));
    CHECK_EQ(log, std::string("called with {\"text\":\"hi\",\"times\":3}\n"));
    // objects come back as JSON; undefined as null; a promise is awaited
    auto o = run_tool("object", "function run(a) { return {n: a.n * 2, list: [1, 'x', null]} }", Json::object({{"n", 21}}));
    CHECK_EQ(o["result"]["n"].int_or(0), 42);
    auto u = run_tool("undef", "function run() {}");
    CHECK(u["ok"].bool_or(false) && u["result"].is_null());
    auto p = run_tool("promise", "async function run(a) { const v = await Promise.resolve(a.x); return v + 1 }", Json::object({{"x", 1}}));
    CHECK_EQ(p["result"].int_or(0), 2);
    auto never = run_tool("never", "function run() { return new Promise(() => {}) }");
    CHECK(!never["ok"].bool_or(true));
    // a value JSON cannot hold: its display text (Python: repr)
    auto f = run_tool("func", "function run() { return Symbol('s') }");
    CHECK(f["ok"].bool_or(false));
    CHECK_EQ(std::string(f["result"].str()), std::string("Symbol(s)"));
}

TEST(customtool_errors_and_refusals) {
    if (skip_without_js("customtool_errors_and_refusals")) return;
    auto e = run_tool("throw", "function run() {\n  throw new RangeError('too far');\n}");
    CHECK(!e["ok"].bool_or(true));
    CHECK_EQ(std::string(e["error"].str()), std::string("RangeError: too far"));
    CHECK(e["traceback"].str().find("run@tool:2") != std::string::npos);
    auto norun = run_tool("norun", "function other() {}");
    CHECK_EQ(std::string(norun["error"].str()), std::string("Error: The tool code must define a function named run(args)."));
    auto syn = run_tool("syntax", "function run( {");
    CHECK(syn["error"].str().starts_with("SyntaxError"));
    auto py = run_tool("python", std::string(kPythonTemplate), Json::object({{"text", "x"}}));
    CHECK(!py["ok"].bool_or(true));
    CHECK_EQ(std::string(py["error"].str()), std::string(ct::kPythonToolMessage));
    auto args = run_tool("args", "function run() { return 1 }", Json::array());
    CHECK_EQ(std::string(args["error"].str()), std::string("Error: The tool arguments must be an object."));
    auto big = run_tool("big", "function run() { return 'x'.repeat(600 * 1024) }");
    CHECK_EQ(std::string(big["error"].str()), std::string("Error: The tool's result is larger than 512 KiB."));
    // no network API but the core's, no timers, no processes, no files
    auto apis = run_tool("apis", "function run() { return [typeof fetch, typeof XMLHttpRequest, typeof require, typeof process, "
                                 "typeof setTimeout, typeof fs].join(' ') }");
    CHECK_EQ(std::string(apis["result"].str()), std::string("undefined undefined undefined undefined undefined undefined"));
    // one call per process
    proc::Helper h(tool_config("twice"));
    auto first = h.call("run", Json::object({{"code", "function run() { return 1 }"}, {"args", Json::object()}}));
    CHECK(first.has_value());
    auto second = h.call("run", Json::object({{"code", "function run() { return 1 }"}, {"args", Json::object()}}));
    REQUIRE(!second.has_value());
    CHECK_EQ(second.error().message, std::string(ct::kOnePerProcess));
}

TEST(customtool_check_never_runs_the_code) {
    if (skip_without_js("customtool_check_never_runs_the_code")) return;
    proc::Helper h(tool_config("check"));
    auto ok = h.call("check", Json::object({{"code", "function run(a) { while (true) {} }\nrun()"}}));
    REQUIRE(ok.has_value());   // the endless loop was parsed, never run
    CHECK((*ok)["problem"].is_null());
    CHECK((*ok)["has_run"].bool_or(false));
    CHECK(!(*ok)["python"].bool_or(true));
    auto bad = h.call("check", Json::object({{"code", "function run(a) {\n  return (1 +;\n}"}}));
    REQUIRE(bad.has_value());
    CHECK_EQ((*bad)["problem"]["lineno"].int_or(0), 2);
    CHECK((*bad)["problem"]["msg"].str().starts_with("SyntaxError"));
    auto py = h.call("check", Json::object({{"code", std::string(kPythonTemplate)}}));
    REQUIRE(py.has_value());
    CHECK((*py)["python"].bool_or(false));
}

TEST(customtool_http_goes_through_the_core) {
    if (skip_without_js("customtool_http_goes_through_the_core")) return;
    std::vector<Json> asked;
    auto on_ask = [&](std::string_view q, const Json& d) -> Result<Json> {
        asked.push_back(Json::object({{"q", q}, {"d", d}}));
        if (d["url"].str().find("blocked") != std::string::npos) return fail("blocked", "That address is not allowed.");
        return Json::object({{"status", 200}, {"url", d["url"]}, {"headers", Json::object({{"content-type", "text/plain"}})},
                             {"body", "pong"}, {"truncated", false}});
    };
    auto r = run_tool("http", "function run(a) {\n  const r = http.get(a.url, {Accept: 'text/plain'});\n"
                              "  const p = http.post(a.url, '{\"x\":1}', {'Content-Type': 'application/json'});\n"
                              "  let refused = '';\n  try { http.get('https://blocked.example/') } catch (e) { refused = String(e) }\n"
                              "  let invalid = '';\n  try { http.request({url: a.url, method: 'DELETE'}) } catch (e) { invalid = String(e) }\n"
                              "  return {status: r.status, body: r.body, post: p.status, refused, invalid};\n}",
                      Json::object({{"url", "https://example.com/ping"}}), on_ask);
    REQUIRE(r["ok"].bool_or(false));
    CHECK_EQ(r["result"]["status"].int_or(0), 200);
    CHECK_EQ(std::string(r["result"]["body"].str()), std::string("pong"));
    CHECK_EQ(r["result"]["post"].int_or(0), 200);
    CHECK_EQ(std::string(r["result"]["refused"].str()), std::string("Error: The request was refused: That address is not allowed."));
    CHECK(r["result"]["invalid"].str().find("Only GET, HEAD and POST") != std::string::npos);
    REQUIRE(asked.size() == 3);   // the invalid one never reached the core
    CHECK_EQ(std::string(asked[0]["q"].str()), std::string("http"));
    CHECK_EQ(std::string(asked[1]["d"]["method"].str()), std::string("POST"));
    // without an answer (no on_ask) every request is refused
    auto none = run_tool("http-none", "function run() { try { http.get('https://example.com/'); return 'went' } catch (e) { return 'refused' } }");
    CHECK_EQ(std::string(none["result"].str()), std::string("refused"));
    // at most kMaxHttpRequests per call
    auto many = run_tool("http-many", "function run() { let n = 0; try { for (;;) { http.get('https://e/'); n++ } } catch (e) { return n } }",
                         Json::object(), on_ask);
    CHECK_EQ(many["result"].int_or(0), static_cast<long long>(ct::kMaxHttpRequests));
}

// The time limit holds against an endless loop: the call times out, the cancel ends the process at once.
TEST(customtool_endless_loop_is_stopped) {
    if (skip_without_js("customtool_endless_loop_is_stopped")) return;
    auto cfg = tool_config("loop");
    cfg.shutdown_grace = 30'000ms;
    proc::Helper h(std::move(cfg));
    REQUIRE(h.start().has_value());
    const pid_t pid = h.status().pid;
    const auto t0 = std::chrono::steady_clock::now();
    auto r = h.call("run", Json::object({{"code", "function run() { while (true) {} }"}, {"args", Json::object()}}),
                    {.timeout = 1'000ms, .on_event = {}, .stop = {}, .on_ask = {}});
    CHECK(!r.has_value() && r.error().code == "timeout");
    for (int i = 0; i < 50 && proc::pid_alive(pid); ++i) std::this_thread::sleep_for(50ms);
    CHECK(!proc::pid_alive(pid));   // gone by itself, long before the core's 30 s grace
    CHECK(std::chrono::steady_clock::now() - t0 < 5s);
}
