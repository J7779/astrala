// Port of the assertions of tests/unit/test_interpreter.py that interpreter_test.cpp does not make, builder port-u3,
// see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3). The interpreter is JavaScript now (JavaScriptCore under the deny-default profile),
// so "import subprocess" / "os.environ" become the JavaScript ways a script would try the same thing: the job must not
// see the server's secrets in any global, must not read ~/.ssh or this project's files, must not write to /tmp or
// beside the job folder, and a busy loop or a big print is stopped.
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <format>

#include "http/testenv.hpp"
#include "astrala/feat_devtools/interpreter.hpp"
#include "rig.hpp"
#include "test.hpp"

namespace ip = astrala::feat_devtools::interpreter;
using astrala::Json;
using namespace wp16;
using namespace std::chrono_literals;

namespace {

std::optional<ip::Runtime> runtime(std::string_view name) {
    auto [ok, why] = ip::Interpreter::available();
    const std::string prog = ASTRALA_INTERPRETER_PROGRAM;
    if (!ok || prog.empty() || ::access(prog.c_str(), X_OK) != 0) {
        std::fprintf(stderr, "SKIP (interpreter unavailable here): %s\n", ok ? "program not built" : why.c_str());
        return std::nullopt;
    }
    ip::Runtime rt;
    rt.program = prog;
    const auto base = fresh(name);
    rt.data_dir = (base / "data").string();
    stdfs::create_directories(rt.data_dir);
    rt.temp_root = base / "tmp";
    rt.profile_dir = base / "profiles";
    stdfs::create_directories(rt.temp_root);
    stdfs::create_directories(rt.profile_dir);
    return rt;
}

std::string q(const std::string& s) { return Json(s).dump(); }

}   // namespace

// test_environment_carries_no_secrets: a secret in the server's environment is not visible to the job.
TEST(interp_ported_environment_carries_no_secrets) {
    auto rt = runtime("interp-p-env");
    if (!rt) return;
    ::setenv("OPENAI_API_KEY", "sk-should-not-leak", 1);
    ip::Interpreter in;
    auto r = in.run(*rt, Json(R"(
const seen = [];
for (const k of ["process", "Deno", "Bun", "std", "os", "environment", "env", "require", "importScripts"])
  if (typeof globalThis[k] !== "undefined") seen.push(k);
console.log("globals:" + seen.join(","));
console.log(JSON.stringify(Object.getOwnPropertyNames(globalThis)));
)"),
                    Json(), 20, 1024);
    ::unsetenv("OPENAI_API_KEY");
    CHECK(r["ok"].truthy());
    CHECK(r["stdout"].str().find("globals:\n") == 0);
    CHECK(r["stdout"].str().find("sk-should-not-leak") == std::string::npos);
    CHECK(r["stderr"].str().find("sk-should-not-leak") == std::string::npos);
    ip::cleanup(r);
}

// test_home_and_data_folder_are_not_readable + test_writes_outside_workdir_are_blocked: ~/.ssh, the data folder,
// this project's own files; a file beside the job and one in /tmp.
TEST(interp_ported_home_project_and_outside_writes_blocked) {
    auto rt = runtime("interp-p-files");
    if (!rt) return;
    const char* home = std::getenv("HOME");
    const std::string ssh = std::string(home ? home : "/Users/nobody") + "/.ssh";
    const std::string probe = rt->data_dir + "/mcpx-sandbox-probe.txt";
    write(probe, "private");
    const std::string own = std::string(ASTRALA_REPO_ROOT) + "/cpp/tests/feat_devtools/interpreter_ported_test.cpp";
    const auto outside = fresh("interp-p-outside") / "escape.txt";
    const std::string tmp_probe = "/tmp/astrala-escape-probe-port-u3.txt";
    std::error_code ec;
    stdfs::remove(tmp_probe, ec);
    const std::string code = std::format(R"(
function attempt(name, f) {{
  try {{ const v = f(); console.log(name, "ALLOWED", String(v).slice(0, 20)); }} catch (e) {{ console.log(name, "denied"); }}
}}
attempt("ssh", () => fs.list({0}));
attempt("sshkey", () => fs.readText({0} + "/id_ed25519"));
attempt("data", () => fs.readText({1}));
attempt("project", () => fs.readText({2}));
attempt("outside", () => fs.writeText({3}, "x"));
attempt("tmp", () => fs.writeText({4}, "x"));
)",
                                         q(ssh), q(probe), q(own), q(outside.string()), q(tmp_probe));
    ip::Interpreter in;
    auto r = in.run(*rt, Json(code), Json(), 20, 1024);
    const std::string out = r["stdout"].str();
    for (const char* k : {"ssh", "sshkey", "data", "project", "outside", "tmp"}) {
        CHECK(out.find(std::string(k) + " denied") != std::string::npos);
        if (out.find(std::string(k) + " denied") == std::string::npos) std::fprintf(stderr, "%s: %s\n", k, out.c_str());
    }
    CHECK(out.find("private") == std::string::npos);
    CHECK(!present(outside));
    CHECK(!present(tmp_probe));
    ip::cleanup(r);
}

// test_no_subprocess_no_fork_bomb + test_timeout_memory_and_output_caps: no way to start a program, a busy loop is
// stopped well inside the Python bounds, and one huge print is cut to MAX_OUTPUT and fails the job.
TEST(interp_ported_no_subprocess_timeout_and_one_huge_print) {
    auto rt = runtime("interp-p-caps");
    if (!rt) return;
    ip::Interpreter in;
    auto s = in.run(*rt, Json("let r;\ntry { r = require('child_process').execSync('/bin/echo hi'); } catch (e) { r = 'no'; }\n"
                              "console.log(String(r));\n"),
                    Json(), 10, 1024);
    CHECK(s["stdout"].str().find("hi") == std::string::npos);
    ip::cleanup(s);
    const auto t0 = std::chrono::steady_clock::now();
    auto t = in.run(*rt, Json("while (true) {}\n"), Json(), 2, 1024);
    CHECK(std::chrono::steady_clock::now() - t0 < 6s);
    CHECK(!t["ok"].truthy());
    CHECK(t["error"].str().find("Stopped") != std::string::npos);
    ip::cleanup(t);
    auto o = in.run(*rt, Json("console.log('x'.repeat(10000000));\n"), Json(), 20, 1024);
    CHECK(o["stdout"].str().size() <= ip::kMaxOutput);
    CHECK(!o["ok"].truthy());
    if (o["ok"].truthy()) std::fprintf(stderr, "  huge print: stdout %zu bytes, killed=%s exit=%lld stderr=%s\n", o["stdout"].str().size(), o["killed"].dump().c_str(), static_cast<long long>(o["exit_code"].int_or(-1)), o["stderr"].str().substr(0, 200).c_str());
    ip::cleanup(o);
}
