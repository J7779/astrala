// WP-16 code interpreter (test_interpreter.py, round 5 EXEC-3/4/11), JavaScript since the no-Python move: the job runs
// the C++ `interpreter` program (JavaScriptCore) under the deny-default profile (no network, no fork, writes only in
// its folder, no home / data folder / other jobs), and the limits kill the whole group: wall clock, memory, output,
// folder size, cancellation and server stop.
#include <unistd.h>

#include <chrono>
#include <format>
#include <thread>

#include "astrala/feat_devtools/interpreter.hpp"
#include "rig.hpp"
#include "test.hpp"

namespace ip = astrala::feat_devtools::interpreter;
using astrala::Json;
using namespace wp16;
using namespace std::chrono_literals;

namespace {

struct Env {
    ip::Runtime rt;
    bool usable = false;
    std::string why;
};
Env runtime(std::string_view name = "interp") {
    Env e;
    auto [ok, why] = ip::Interpreter::available();
    const std::string prog = ASTRALA_INTERPRETER_PROGRAM;
    if (!ok || prog.empty() || ::access(prog.c_str(), X_OK) != 0) {
        e.why = ok ? std::string("the interpreter program is not built in this configuration (add helperkit)") : why;
        return e;
    }
    e.rt.program = prog;
    const auto base = fresh(name);
    e.rt.data_dir = (base / "data").string();
    stdfs::create_directories(e.rt.data_dir);
    e.rt.temp_root = base / "tmp";
    e.rt.profile_dir = base / "profiles";
    stdfs::create_directories(e.rt.temp_root);
    stdfs::create_directories(e.rt.profile_dir);
    e.usable = true;
    return e;
}

#define NEED_RUNTIME(e)                                                                      \
    if (!(e).usable) {                                                                       \
        std::fprintf(stderr, "SKIP (interpreter unavailable here): %s\n", (e).why.c_str()); \
        return;                                                                              \
    }

}   // namespace

TEST(interp_profile_denies_by_default_and_allows_only_the_program_and_job_folder) {
    ip::ProfileInputs in;
    in.home = "/Users/someone";
    in.exe_path = "/Applications/Astrala.app/Contents/Helpers/interpreter";
    in.data_dir = "/Users/someone/Library/Application Support/Astrala";
    in.config_env = "";
    const std::string p = ip::profile("/private/tmp/astrala-js-abc", in);
    CHECK(p.starts_with("(version 1)\n(deny default)\n"));
    CHECK(p.find("(allow process-exec (literal \"/Applications/Astrala.app/Contents/Helpers/interpreter\"))") != std::string::npos);
    CHECK(p.find("(allow file-read* (literal \"/Applications/Astrala.app/Contents/Helpers/interpreter\") (subpath \"/private/tmp/astrala-js-abc\"))") !=
          std::string::npos);
    CHECK(p.find("(allow file-write* (subpath \"/private/tmp/astrala-js-abc\") (literal \"/dev/null\"))") != std::string::npos);
    CHECK(p.find("(deny file-read* file-write* (subpath \"/Users/someone/Library/Application Support/Astrala\")") != std::string::npos);
    for (const char* rule : {"(deny network*)", "(deny process-fork)", "(deny mach-lookup)", "(deny appleevent-send)",
                             "(deny signal (target others))"})
        CHECK(p.find(rule) != std::string::npos);
    CHECK(p.find("python") == std::string::npos);
    // The deny of /Users comes before the allow of the program and the job folder (later rules win in SBPL).
    CHECK(p.find("(subpath \"/Users\")") < p.find("(allow file-read* (literal \"/Applications"));
}

TEST(interp_validate_files_matches_python) {
    CHECK(ip::validate_files(Json()).has_value());
    CHECK(ip::validate_files(Json::object({{"data.csv", "a,b\n"}})).has_value());
    for (const char* bad : {"../x", "a/b", ".hidden", "", "x y", "é.txt"}) CHECK(!ip::validate_files(Json::object({{bad, "t"}})).has_value());
    CHECK(!ip::validate_files(Json::object({{"a.txt", 5}})).has_value());
    Json many = Json::object();
    for (int i = 0; i < 11; ++i) many.set(std::format("f{}.txt", i), "x");
    CHECK(!ip::validate_files(many).has_value());
    CHECK(!ip::validate_files(Json::object({{"big.txt", std::string(ip::kMaxInputBytes + 1, 'x')}})).has_value());
}

TEST(interp_runs_code_and_returns_files) {
    auto e = runtime();
    NEED_RUNTIME(e);
    ip::Interpreter in;
    auto r = in.run(e.rt, Json("console.log(fs.readText('in.txt').toUpperCase());\nfs.writeText('out.csv', 'a,b\\n');\n"
                               "fs.writeText('skip.bin', 'x');\n"),
                    Json::object({{"in.txt", "hello"}}), 20, 1024);
    CHECK(r["ok"].truthy());
    CHECK_EQ(r["stdout"].str(), "HELLO\n");
    REQUIRE(r["files"].size() == 1u);
    CHECK_EQ(r["files"][0]["name"].str(), "out.csv");
    CHECK_EQ(r["files"][0]["mime"].str(), "text/csv");
    auto [text, is_error] = ip::summary(r);
    CHECK(!is_error);
    CHECK_EQ(text, "[stdout]\nHELLO");
    const std::string wd = r["workdir"].str();
    CHECK(present(wd));
    CHECK(stdfs::path(wd).filename().string().starts_with("astrala-js-"));
    ip::cleanup(r);
    CHECK(!present(wd));
    CHECK_EQ(in.running(), 0u);

    // The last value is shown; an array of objects also becomes result_table.csv; an error exits 1 with its text.
    auto t = in.run(e.rt, Json("[{a: 1, b: 'x'}, {a: 2, b: 'y'}]"), Json(), 20, 1024);
    CHECK(t["ok"].truthy());
    CHECK(t["stdout"].str().find("\"a\": 1") != std::string::npos);
    REQUIRE(t["files"].size() == 1u);
    CHECK_EQ(t["files"][0]["name"].str(), "result_table.csv");
    ip::cleanup(t);
    auto x = in.run(e.rt, Json("throw new TypeError('bad value')"), Json(), 20, 1024);
    CHECK(!x["ok"].truthy());
    CHECK_EQ(x["exit_code"].int_or(0), std::int64_t{1});
    CHECK(x["stderr"].str().starts_with("TypeError: bad value"));
    ip::cleanup(x);
}

TEST(interp_sandbox_offers_no_network_process_or_outside_file_access) {
    auto e = runtime();
    NEED_RUNTIME(e);
    write(stdfs::path(e.rt.data_dir) / "astrala.db", "secret");
    const auto outside = fresh("interp-outside");
    // Nothing outside the job folder is reachable: no network or process API exists, and fs refuses every name that
    // is not a plain file name in the job folder.
    const std::string code = std::format(R"(
function attempt(name, f) {{
  try {{ f(); console.log(name, "ALLOWED"); }} catch (e) {{ console.log(name, "denied"); }}
}}
attempt("fetch", () => fetch("http://127.0.0.1:9/"));
attempt("xhr", () => new XMLHttpRequest());
attempt("require", () => require("child_process"));
attempt("import", () => {{ if (typeof importScripts === "undefined") throw 1; }});
attempt("timers", () => setTimeout(() => 0, 1));
attempt("data", () => fs.readText({0}));
attempt("dotdot", () => fs.readText("../x"));
attempt("write", () => fs.writeText({1}, "x"));
attempt("etc", () => fs.readText("/etc/master.passwd"));
attempt("local", () => fs.writeText("ok.txt", "x"));
)",
                                         Json((stdfs::path(e.rt.data_dir) / "astrala.db").string()).dump(),
                                         Json((outside / "pwned").string()).dump());
    ip::Interpreter in;
    auto r = in.run(e.rt, Json(code), Json(), 30, 1024);
    const std::string out = r["stdout"].str();
    for (const char* k : {"fetch", "xhr", "require", "import", "timers", "data", "dotdot", "write", "etc"}) {
        CHECK(out.find(std::string(k) + " denied") != std::string::npos);
        if (out.find(std::string(k) + " denied") == std::string::npos) std::fprintf(stderr, "%s: %s\n", k, out.c_str());
    }
    CHECK(out.find("local ALLOWED") != std::string::npos);
    CHECK(!present(outside / "pwned"));
    ip::cleanup(r);
}

TEST(interp_one_job_cannot_see_another) {
    auto e = runtime();
    NEED_RUNTIME(e);
    ip::Interpreter in;
    auto a = in.run(e.rt, Json("fs.writeText('mine.txt', 'account A secret');\n"), Json(), 20, 1024);
    REQUIRE(a["ok"].truthy());
    const std::string other = a["workdir"].str() + "/mine.txt";
    auto b = in.run(e.rt, Json(std::format("try {{ console.log(fs.readText({})); }} catch (e) {{ console.log('denied'); }}\n"
                                           "console.log(fs.exists('mine.txt') ? 'seen' : 'denied');\n",
                                           Json(other).dump())),
                    Json(), 20, 1024);
    CHECK_EQ(b["stdout"].str(), "denied\ndenied\n");
    CHECK(a["workdir"].str() != b["workdir"].str());
    ip::cleanup(a);
    ip::cleanup(b);
}

TEST(interp_timeout_memory_output_and_disk_limits) {
    auto e = runtime();
    NEED_RUNTIME(e);
    ip::Interpreter in;
    auto t0 = std::chrono::steady_clock::now();
    auto t = in.run(e.rt, Json("console.log('start');\nwhile (true) {}\n"), Json(), 1.5, 1024);
    CHECK(std::chrono::steady_clock::now() - t0 < 8s);
    CHECK(t["timed_out"].truthy());
    CHECK_EQ(t["error"].str(), "Stopped: the code ran longer than 1.5 s.");
    CHECK_EQ(t["stdout"].str(), "start\n");   // output is kept as data
    ip::cleanup(t);

    auto m = in.run(e.rt, Json("const keep = [];\nwhile (true) { const b = new Uint8Array(64 * 1024 * 1024); "
                               "for (let i = 0; i < b.length; i += 4096) b[i] = 1; keep.push(b); }\n"),
                    Json(), 30, 200);
    CHECK_EQ(m["killed"].str(), "memory");
    CHECK_EQ(m["error"].str(), "Stopped: the code used more than 200 MB of memory.");
    ip::cleanup(m);

    auto o = in.run(e.rt, Json("while (true) console.log('y'.repeat(1000));\n"), Json(), 30, 1024);
    CHECK_EQ(o["killed"].str(), "output");
    CHECK_EQ(o["error"].str(), "Stopped: the code printed more than 64000 characters.");
    CHECK(o["stdout"].str().size() <= ip::kMaxOutput);
    ip::cleanup(o);

    ip::Runtime small = e.rt;
    small.workdir_max_bytes = 4u * 1024 * 1024;
    auto d = in.run(small, Json("const chunk = 'z'.repeat(512 * 1024);\nfor (let i = 0; i < 40; i++) {\n"
                                "  fs.writeText('f' + i + '.txt', chunk);\n  const t = Date.now(); while (Date.now() - t < 50) {}\n}\n"
                                "const t = Date.now(); while (Date.now() - t < 5000) {}\n"),
                    Json(), 30, 1024);
    CHECK_EQ(d["killed"].str(), "disk");
    CHECK_EQ(d["error"].str(), "Stopped: the code wrote more than 4 MB of files.");
    ip::cleanup(d);

    // One file larger than 20 MiB is refused inside the job (the program's cap, RLIMIT_FSIZE behind it).
    auto f = in.run(e.rt, Json("try { fs.writeText('big.txt', 'x'.repeat(21 * 1024 * 1024)); console.log('wrote'); }\n"
                               "catch (e) { console.log('refused'); }\n"),
                    Json(), 30, 1024);
    CHECK(f["stdout"].str().find("refused") != std::string::npos);
    ip::cleanup(f);
    CHECK_EQ(in.running(), 0u);
}

TEST(interp_cancel_and_server_stop_kill_the_job) {
    auto e = runtime();
    NEED_RUNTIME(e);
    ip::Interpreter in;
    std::stop_source src;
    std::thread canceller([&] {
        std::this_thread::sleep_for(700ms);
        src.request_stop();
    });
    auto t0 = std::chrono::steady_clock::now();
    auto c = in.run(e.rt, Json("while (true) {}\n"), Json(), 60, 1024, src.get_token());
    canceller.join();
    CHECK(std::chrono::steady_clock::now() - t0 < 10s);
    CHECK_EQ(c["killed"].str(), "cancelled");
    CHECK(c["workdir"].is_null());

    std::thread stopper([&] {
        for (int i = 0; i < 100 && in.running() == 0; ++i) std::this_thread::sleep_for(50ms);
        std::this_thread::sleep_for(300ms);
        in.shutdown();
    });
    t0 = std::chrono::steady_clock::now();
    auto s = in.run(e.rt, Json("while (true) {}\n"), Json(), 60, 1024);
    stopper.join();
    CHECK(std::chrono::steady_clock::now() - t0 < 10s);
    CHECK(!s["ok"].truthy());
    ip::cleanup(s);
    auto after = in.run(e.rt, Json("console.log(1)\n"), Json(), 5, 1024);
    CHECK_EQ(after["error"].str(), "The code interpreter is shutting down.");
}

TEST(interp_refuses_bad_input) {
    auto e = runtime();
    NEED_RUNTIME(e);
    ip::Interpreter in;
    CHECK(!in.run(e.rt, Json(""), Json(), 5, 1024)["ok"].truthy());
    CHECK(!in.run(e.rt, Json(5), Json(), 5, 1024)["ok"].truthy());
    CHECK(!in.run(e.rt, Json(std::string(ip::kMaxCodeChars + 1, 'x')), Json(), 5, 1024)["ok"].truthy());
    CHECK(!in.run(e.rt, Json("console.log(1)"), Json::object({{"../x", "t"}}), 5, 1024)["ok"].truthy());
    ip::Runtime missing = e.rt;
    missing.program = "/nonexistent/interpreter";
    CHECK_EQ(in.run(missing, Json("1"), Json(), 5, 1024)["error"].str(), "The code interpreter's program is missing.");
    auto [text, err] = ip::summary(Json::object({{"ok", false}, {"error", "boom"}, {"stdout", ""}, {"stderr", "tb\n"}}));
    CHECK(err);
    CHECK_EQ(text, "boom\n\n[stderr]\ntb");
}
