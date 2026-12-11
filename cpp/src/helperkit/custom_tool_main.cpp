// `custom_tool` helper program (protocol v1, one tool call per process): runs a customer-written JavaScript tool.
// Port of cpp/helpers/custom_tool.py (astrala/tool_runner.py): same methods and result shape; the code language is
// JavaScript (astrala/helperkit/customtool.hpp has the contract). Like the Python runner this is one short-lived
// process per call; unlike it, the process runs with no network and no fork (host sandbox) and reaches the network
// only through ask("http"), which the core answers with its guarded client.
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <csignal>
#include <format>
#include <mutex>
#include <string>
#include <vector>

#include "astrala/helperkit/customtool.hpp"
#include "astrala/helperkit/helper.hpp"
#include "js_engine.hpp"

using astrala::Json;
using astrala::Result;
namespace ct = astrala::helperkit::customtool;
using astrala::helperkit::Request;

namespace {

constexpr std::string_view kHttpPrelude = R"JS((function () {
  const req = http.request;
  http.get = (url, headers) => req({ method: 'GET', url, headers });
  http.post = (url, body, headers) => req({ method: 'POST', url, body, headers });
  Object.freeze(http);
})())JS";

// The tool's console output, capped, in one file of the helper's temp folder.
class Log {
public:
    explicit Log(const std::string& path) : fd_(::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600)) {}
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;
    ~Log() {
        if (fd_ >= 0) ::close(fd_);
    }
    void line(std::string_view text) {
        std::lock_guard lk(mu_);
        if (fd_ < 0 || cut_) return;
        std::string s(text);
        s.push_back('\n');
        if (written_ + s.size() > ct::kMaxLogBytes) {
            s = "[output truncated: more than 1 MiB]\n";
            cut_ = true;
        }
        written_ += s.size();
        (void)::write(fd_, s.data(), s.size());
    }

private:
    int fd_;
    std::mutex mu_;
    std::size_t written_ = 0;   // guarded by mu_
    bool cut_ = false;          // guarded by mu_
};

Json fail_result(std::string error, std::string traceback, const std::string& log_path) {
    return Json::object({{"ok", false}, {"error", std::move(error)}, {"traceback", std::move(traceback)}, {"log_path", log_path}});
}

}   // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    astrala::helperkit::Helper helper({.name = "custom_tool", .max_workers = 1, .capabilities = Json::object({{"language", "javascript"}}),
                                       .model_guard = false});
    static std::atomic<bool> used{false};

    (void)helper.method("run", [](Request& req) -> Result<Json> {
        if (used.exchange(true)) return astrala::fail("bad_request", std::string(ct::kOnePerProcess));
        // A cancelled call (timeout or stop) ends this one-job process at once: JavaScript cannot be interrupted.
        std::stop_callback on_cancel(req.stop_token(), [] { ::_exit(0); });
        auto log_path = req.temp_path(".log");
        if (!log_path) return std::unexpected(log_path.error());
        const std::string lp = log_path->string();
        Log log(lp);
        const Json& code = req.params()["code"];
        if (!code.is_string()) return fail_result("Error: The tool code is missing.", "", lp);
        Json args = req.params()["args"].is_null() ? Json::object() : req.params()["args"];
        if (!args.is_object()) return fail_result("Error: The tool arguments must be an object.", "", lp);
        if (ct::looks_like_python(code.str())) return fail_result(std::string(ct::kPythonToolMessage), "", lp);

        astrala::helperkit::js::Engine engine([&](std::string_view s) { log.line(s); }, [&](std::string_view s) { log.line(s); });
        std::size_t requests = 0;
        engine.define("http", "request", [&](const std::vector<Json>& a) -> Result<Json> {
            if (++requests > ct::kMaxHttpRequests)
                return astrala::fail("limit", std::format("A tool call may make at most {} requests.", ct::kMaxHttpRequests));
            auto q = ct::validate_http_request(a.empty() ? Json() : a[0]);
            if (!q) return std::unexpected(q.error());
            const auto wait = std::chrono::milliseconds((*q)["timeout_ms"].int_or(15'000)) + std::chrono::seconds(5);
            auto answer = req.ask(ct::kHttpQuestion, a[0], wait);   // as written: the core validates it again
            if (!answer) return astrala::fail("denied", std::format("The request was refused: {}", answer.error().message));
            return *answer;
        });
        (void)engine.eval(kHttpPrelude, "astrala");

        auto loaded = engine.eval(code.str(), "tool");
        if (!loaded.ok) return fail_result(loaded.error, loaded.stack, lp);
        if (!engine.has_function("run")) return fail_result("Error: The tool code must define a function named run(args).", "", lp);
        auto r = engine.call("run", args);
        if (!r.ok) return fail_result(r.error, r.stack, lp);
        // Python: a value json.dumps refuses becomes repr(value); here: a value JSON.stringify refuses becomes its
        // display text; undefined becomes null.
        Json value = r.undefined ? Json() : (r.json_ok ? std::move(r.value) : Json(r.display));
        if (value.dump().size() > ct::kMaxResultBytes)
            return fail_result("Error: The tool's result is larger than 512 KiB.", "", lp);
        return Json::object({{"ok", true}, {"result", std::move(value)}, {"log_path", lp}});
    });

    // Save-time check (customtools.validate): never runs the code.
    (void)helper.method("check", [](Request& req) -> Result<Json> {
        const Json& code = req.params()["code"];
        if (!code.is_string()) return astrala::fail("bad_request", "check needs {code}.");
        if (ct::looks_like_python(code.str()))
            return Json::object({{"python", true}, {"problem", Json()}, {"has_run", false}});
        astrala::helperkit::js::Engine engine({}, {});
        Json problem;
        if (auto p = engine.check_syntax(code.str(), "tool"))
            problem = Json::object({{"lineno", p->line > 0 ? Json(p->line) : Json()}, {"msg", p->message}});
        return Json::object({{"python", false}, {"problem", std::move(problem)}, {"has_run", ct::defines_run(code.str())}});
    });
    return helper.run();
}
