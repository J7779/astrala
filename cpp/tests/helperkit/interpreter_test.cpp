// The `interpreter` helper program (JavaScript through JavaScriptCore), run as the code interpreter runs it: job JSON
// on stdin, a fresh job folder as working directory, stdout and stderr captured, the process group killed on the
// host's timeout. Also under a deny-by-default Seatbelt profile built like feat_devtools' interpreter profile.
#include <signal.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <string>

#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"
#include "astrala/proc/process.hpp"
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

namespace {

std::filesystem::path job_dir(const std::string& name) {
    std::filesystem::path p = std::filesystem::weakly_canonical(ASTRALA_NP02_SCRATCH) / "interp" / name;
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    (void)fs::create_directories(p, 0700);
    return std::filesystem::canonical(p);
}

// The essentials of feat_devtools interpreter::profile() for a C++ program: deny by default, the system libraries
// and frameworks, the program's own folder (instead of Python's roots), the job folder; no network, no fork, no
// Mach lookups, nothing under /Users but those two folders.
// Sanitizer test builds only: the program loads the toolchain's sanitizer runtime (@rpath into Xcode or the Command Line
// Tools); a shipped helper never does, so the profile above stays as feat_devtools would write it.
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#define NP02_SANITIZED 1
#endif
#endif
constexpr std::string_view kSanitizerRuntime =
#ifdef NP02_SANITIZED
    "(allow file-read* (subpath \"/Applications/Xcode.app/Contents/Developer/Toolchains\") "
    "(subpath \"/Library/Developer/CommandLineTools/usr/lib/clang\"))\n(allow file-read-metadata)\n";
#else
    "";
#endif

std::string deny_default_profile(const std::filesystem::path& work) {
    const auto exe = std::filesystem::canonical(ASTRALA_INTERPRETER);
    std::string meta;
    for (auto p = exe.parent_path(); p != p.parent_path(); p = p.parent_path()) meta += std::format(" (literal \"{}\")", p.string());
    for (auto p = work; p != p.parent_path(); p = p.parent_path()) meta += std::format(" (literal \"{}\")", p.string());
    return std::format(
        "(version 1)\n(deny default)\n(allow process-exec (literal \"{0}\"))\n(allow signal (target self))\n"
        "(allow process-info* (target self))\n"
        "(allow sysctl-read (sysctl-name-prefix \"hw.\") (sysctl-name-prefix \"machdep.cpu.\") (sysctl-name-prefix \"kern.os\") "
        "(sysctl-name \"kern.version\") (sysctl-name \"kern.argmax\") (sysctl-name \"kern.maxfilesperproc\") "
        "(sysctl-name \"kern.usrstack64\") (sysctl-name \"kern.secure_kernel\") (sysctl-name \"kern.iossupportversion\") "
        "(sysctl-name \"sysctl.proc_native\") (sysctl-name \"sysctl.proc_translated\") (sysctl-name \"vm.pagesize\") "
        "(sysctl-name \"kern.ngroups\") (sysctl-name \"kern.clockrate\") (sysctl-name \"kern.boottime\") (sysctl-name \"kern.hostname\"))\n"
        "(allow file-ioctl (literal \"/dev/null\"))\n"
        "(allow file-read* (subpath \"/usr/lib\") (subpath \"/usr/share/zoneinfo\") (subpath \"/usr/share/icu\") "
        "(subpath \"/System/Library\") (subpath \"/System/Cryptexes\") (subpath \"/System/Volumes/Preboot/Cryptexes\") "
        "(subpath \"/private/var/db/dyld\") (subpath \"/private/var/db/timezone\") (subpath \"/Library/Apple/System/Library\") "
        "(literal \"/dev/null\") (literal \"/dev/zero\") (literal \"/dev/random\") (literal \"/dev/urandom\") "
        "(literal \"/private/etc/localtime\") (literal \"/etc/localtime\"))\n"
        "(allow file-read-metadata (literal \"/\") (literal \"/private\") (literal \"/private/etc\") (literal \"/private/var\") "
        "(literal \"/var\") (literal \"/etc\") (literal \"/tmp\") (literal \"/usr\") (literal \"/System\") (literal \"/Library\") (literal \"/dev\"))\n"
        "(allow file-read* (literal \"/\") (literal \"/dev/dtracehelper\"))\n"
        "(deny file-read* file-write* (subpath \"/Users\") (subpath \"/Volumes\") (subpath \"/private/tmp\") (subpath \"/opt\"))\n"
        "(allow file-read* (literal \"{0}\") (subpath \"{1}\"))\n"
        "(allow file-read-metadata{2})\n"
        "(allow file-write* (subpath \"{1}\") (literal \"/dev/null\"))\n"
        "(deny network*)\n(deny process-fork)\n(deny signal (target others))\n(deny process-info* (target others))\n"
        "(deny appleevent-send)\n(deny mach-lookup)\n{3}",
        exe.string(), work.string(), meta, kSanitizerRuntime);
}

struct Run {
    proc::CaptureResult r;
    std::string out;
};

Run run_job(const std::string& name, const Json& job, std::chrono::milliseconds timeout = 20'000ms, bool sandbox = false) {
    const auto work = job_dir(name);
    proc::SpawnOptions so;
    so.argv = {ASTRALA_INTERPRETER};
    so.cwd = work;
    so.env = proc::Environment::engine();
    if (sandbox) {
        std::filesystem::remove(work.parent_path() / (name + ".sb"));
        auto wrapped = proc::wrap_in_sandbox(so, deny_default_profile(work), work.parent_path() / (name + ".sb"));
        REQUIRE(wrapped.has_value());
        so = std::move(*wrapped);
    }
    auto r = proc::run_capture(so, {.timeout = timeout, .head_bytes = 200'000, .tail_bytes = 10'000, .stdin_data = job.dump()});
    REQUIRE(r.has_value());
    Run out{std::move(*r), {}};
    out.out = out.r.head + out.r.tail;
    return out;
}

}   // namespace

TEST(interpreter_runs_javascript_and_shows_the_last_value) {
    if (skip_without_js("interpreter_runs_javascript_and_shows_the_last_value")) return;
    auto r = run_job("basic", Json::object({{"code", "console.log('hello', 1+1, {a: [1, 2]});\nprint('again');\n"
                                                     "const xs = [3, 1, 2].sort(); xs.map(x => x * 10)"}}));
    CHECK(r.r.status.success());
    CHECK(r.out.find("hello 2 {\"a\":[1,2]}\nagain\n") != std::string::npos);
    CHECK(r.out.find("[\n  10,\n  20,\n  30\n]") != std::string::npos);
    auto s = run_job("string", Json::object({{"code", "'a' + \"b\""}}));
    CHECK_EQ(s.out, std::string("\"ab\"\n"));
    auto u = run_job("undefined", Json::object({{"code", "let x = 1"}}));
    CHECK_EQ(u.out, std::string(""));
    auto p = run_job("promise", Json::object({{"code", "let v; Promise.resolve(41).then(x => { v = x + 1 }); 0"}}));
    CHECK(p.r.status.success());
}

TEST(interpreter_uncaught_error_has_a_stack_and_exit_1) {
    if (skip_without_js("interpreter_uncaught_error_has_a_stack_and_exit_1")) return;
    auto r = run_job("error", Json::object({{"code", "function f(n) {\n  if (n > 1) return f(n - 1);\n  throw new TypeError('bad x');\n}\nf(3)"}}));
    CHECK(!r.r.status.success());
    CHECK_EQ(r.r.status.returncode(), 1);
    CHECK(r.out.find("TypeError: bad x") != std::string::npos);
    CHECK(r.out.find("at f (line 3, column") != std::string::npos);
    CHECK(r.out.find("at line 5, column") != std::string::npos);
    auto syn = run_job("syntax", Json::object({{"code", "let = = 3"}}));
    CHECK_EQ(syn.r.status.returncode(), 1);
    CHECK(syn.out.find("SyntaxError") != std::string::npos);
    auto bad = run_job("badjob", Json::object({{"nocode", 1}}));
    CHECK_EQ(bad.r.status.returncode(), 2);
}

TEST(interpreter_files_only_in_the_job_folder) {
    if (skip_without_js("interpreter_files_only_in_the_job_folder")) return;
    for (const char* left : {"x", "escape"}) {   // a mutation run may have left them
        std::error_code ec;
        std::filesystem::remove(std::filesystem::weakly_canonical(ASTRALA_NP02_SCRATCH) / "interp" / left, ec);
    }
    auto r = run_job("files", Json::object({{"code", "const t = fs.readText('in.csv');\nfs.writeText('out.txt', t.toUpperCase());\n"
                                                     "console.log(fs.exists('out.txt'), fs.list().sort().join(','));\n"
                                                     "let refused = 0;\nfor (const n of ['../x', '/etc/hosts', '.', '', 'a/b']) {\n"
                                                     "  try { fs.readText(n) } catch (e) { refused++ }\n"
                                                     "  try { fs.writeText(n, 'x') } catch (e) { refused++ }\n}\nrefused"},
                                            {"files", Json::object({{"in.csv", "a,b\n1,2\n"}})}}));
    CHECK(r.r.status.success());
    CHECK(r.out.find("true in.csv,out.txt") != std::string::npos);
    CHECK(r.out.find("\n10\n") != std::string::npos);
    const auto work = std::filesystem::weakly_canonical(ASTRALA_NP02_SCRATCH) / "interp" / "files";
    std::ifstream f(work / "out.txt");
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK_EQ(text, std::string("A,B\n1,2\n"));
    CHECK(!std::filesystem::exists(work.parent_path() / "x"));
    // a bad input file name is refused before anything runs
    auto bad = run_job("badfile", Json::object({{"code", "1"}, {"files", Json::object({{"../escape", "x"}})}}));
    CHECK_EQ(bad.r.status.returncode(), 2);
    CHECK(!std::filesystem::exists(work.parent_path() / "escape"));
    // an array of objects becomes result_table.csv
    auto t = run_job("table", Json::object({{"code", "[{name: 'a', n: 1}, {name: 'b,c', n: 2, extra: true}]"}}));
    std::ifstream tf(std::filesystem::weakly_canonical(ASTRALA_NP02_SCRATCH) / "interp" / "table" / "result_table.csv");
    std::string csv((std::istreambuf_iterator<char>(tf)), std::istreambuf_iterator<char>());
    CHECK_EQ(csv, std::string("name,n,extra\na,1,\n\"b,c\",2,true\n"));
}

TEST(interpreter_has_no_network_or_process_apis) {
    if (skip_without_js("interpreter_has_no_network_or_process_apis")) return;
    auto r = run_job("apis", Json::object({{"code", "[typeof fetch, typeof XMLHttpRequest, typeof WebSocket, typeof require, "
                                                    "typeof process, typeof setTimeout, typeof importScripts].join(' ')"}}));
    CHECK_EQ(r.out, std::string("\"undefined undefined undefined undefined undefined undefined undefined\"\n"));
    auto imp = run_job("import", Json::object({{"code", "import('fs').then(() => 1)"}}));
    CHECK(imp.r.status.success() || imp.r.status.returncode() == 1);   // no module loader: nothing is loaded
}

// The time limit holds against `while(true){}`: the host kills the process group at its deadline.
TEST(interpreter_endless_loop_is_killed_by_the_host) {
    if (skip_without_js("interpreter_endless_loop_is_killed_by_the_host")) return;
    const auto t0 = std::chrono::steady_clock::now();
    auto r = run_job("loop", Json::object({{"code", "while (true) {}"}}), 1'500ms);
    CHECK(r.r.timed_out);
    CHECK(!r.r.status.success());
    CHECK(std::chrono::steady_clock::now() - t0 < 8s);
    // and by itself when the job names its timeout (the host's watchdog late or missing)
    const auto t1 = std::chrono::steady_clock::now();
    auto s = run_job("loop-self", Json::object({{"code", "for (;;) {}"}, {"timeout", 1}}), 60'000ms);
    CHECK(!s.r.timed_out);
#if ASTRALA_WINDOWS   // no SIGALRM (and no JavaScript helper: skip_without_js returned above)
    CHECK(s.r.status.signal != 0);
#else
    CHECK_EQ(s.r.status.signal, SIGALRM);
#endif
    CHECK(std::chrono::steady_clock::now() - t1 < 10s);
}

TEST(interpreter_output_is_capped) {
    if (skip_without_js("interpreter_output_is_capped")) return;
    auto r = run_job("flood", Json::object({{"code", "const s = 'x'.repeat(1000); for (let i = 0; i < 20000; i++) console.log(s)"}}), 60'000ms);
    CHECK(r.r.status.success());
    CHECK(r.r.total_bytes <= 4u * 1024 * 1024 + 100);
    CHECK(r.out.find("[output truncated") != std::string::npos);
}

TEST(interpreter_works_inside_a_deny_default_profile) {
    if (skip_without_js("interpreter_works_inside_a_deny_default_profile")) return;
    auto r = run_job("sandboxed", Json::object({{"code", "let s = 0; for (let i = 0; i < 1e6; i++) s += i;\nfs.writeText('r.txt', String(s)); s"},
                                                {"files", Json::object({{"in.txt", "x"}})}}),
                     30'000ms, true);
    CHECK(r.r.status.success());
    CHECK(r.out.find("499999500000") != std::string::npos);
    CHECK(std::filesystem::exists(std::filesystem::weakly_canonical(ASTRALA_NP02_SCRATCH) / "interp" / "sandboxed" / "r.txt"));
    auto loop = run_job("sandboxed-loop", Json::object({{"code", "while(true){}"}}), 1'500ms, true);
    CHECK(loop.r.timed_out);
}
