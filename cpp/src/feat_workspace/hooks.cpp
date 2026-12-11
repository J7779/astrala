// Hooks: validation, the hook runner and the audit row. Python reference: astrala/workspace.py (HOOK_EVENTS,
// clean_hooks, get_hooks, set_hooks, matching_hooks, HOOK_ENV_KEEP, run_hook, audit_hook, run_event) and
// astrala/rules.py (redact, summarize_args, SCHEMA).
#include <signal.h>
#if !ASTRALA_WINDOWS
#include <poll.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <optional>
#include <thread>
#include <cmath>
#include <cstdlib>
#include <format>
#include <system_error>

#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/textlib/glob.hpp"
#include "astrala/textlib/shlex.hpp"
#include "internal.hpp"

namespace astrala::feat_workspace {

namespace fs = std::filesystem;
using detail::invalid;
using Clock = std::chrono::steady_clock;

const std::vector<std::string_view>& hook_events() {
    static const std::vector<std::string_view> events = {"pre_tool", "post_tool", "session_start", "session_stop"};
    return events;
}

std::string_view rules_schema() noexcept {
    return R"(
CREATE TABLE IF NOT EXISTS permission_rules (
    id INTEGER PRIMARY KEY AUTOINCREMENT, user_id TEXT NOT NULL, effect TEXT NOT NULL, tool TEXT NOT NULL,
    pattern TEXT NOT NULL, created REAL NOT NULL);
CREATE INDEX IF NOT EXISTS permission_rules_user ON permission_rules(user_id);
CREATE TABLE IF NOT EXISTS audit_log (
    id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL, user_id TEXT, session_id TEXT, agent_id TEXT, tool TEXT,
    source TEXT, arguments TEXT, decision TEXT, how TEXT, ok INTEGER, duration REAL, result_size INTEGER, cwd TEXT);
CREATE INDEX IF NOT EXISTS audit_log_user_ts ON audit_log(user_id, ts);
)";
}

namespace {
// float(v) as Python: numbers, bools, numeric strings (with surrounding whitespace, "inf", "nan", underscores).
std::optional<double> py_float(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1.0 : 0.0;
    if (v.is_number()) return v.double_or(0.0);
    if (!v.is_string()) return std::nullopt;
    std::string s(detail::py_strip(v.str()));
    if (s.empty() || s.size() > 400) return std::nullopt;
    std::string low = to_lower_ascii(s);
    std::string_view body = low;
    double sign = 1.0;
    if (body.starts_with("+") || body.starts_with("-")) {
        if (body[0] == '-') sign = -1.0;
        body.remove_prefix(1);
    }
    if (body == "inf" || body == "infinity") return sign * HUGE_VAL;
    if (body == "nan") return std::nan("");
    // digits, one '.', exponent; '_' only between digits
    std::string clean;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '_') {
            if (i == 0 || i + 1 >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i - 1])) ||
                !std::isdigit(static_cast<unsigned char>(s[i + 1])))
                return std::nullopt;
            continue;
        }
        if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-')) return std::nullopt;
        clean += c;
    }
    char* end = nullptr;
    errno = 0;
    const double d = std::strtod(clean.c_str(), &end);
    if (end == nullptr || *end != '\0' || clean.empty()) return std::nullopt;
    return d;
}

bool executable_file(const fs::path& p) {
    std::error_code ec;
#if ASTRALA_WINDOWS
    // proc's rules: a regular .exe/.com file (a .bat/.cmd script would go through cmd.exe and is refused).
    return fs::is_regular_file(p, ec) && proc::resolve_executable(p.string(), proc::Lookup::path_lookup, "").has_value();
#else
    return fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0;
#endif
}
}   // namespace

Result<Json> clean_hooks(const Json& items) {
    if (!items.is_array() || items.size() > kMaxHooks)
        return std::unexpected(invalid(std::format("hooks must be a list of at most {}.", kMaxHooks)));
    Json out = Json::array();
    std::size_t i = 0;
    for (const auto& h : items.items()) {
        ++i;
        if (!h.is_object()) return std::unexpected(invalid("Each hook is an object."));
        const Json& ev = h["event"];
        if (!ev.is_string() || std::ranges::find(hook_events(), std::string_view(ev.str())) == hook_events().end())
            return std::unexpected(invalid(std::format("Hook {}: event must be one of pre_tool, post_tool, session_start, session_stop.", i)));
        const bool shell = h["shell"].is_bool() && h["shell"].bool_or(false);
        const Json& cmd = h["command"];
        Json command;
        if (shell) {
            if (!cmd.is_string() || detail::py_strip(cmd.str()).empty() || length(cmd.str()) > kShellHookChars ||
                cmd.str().find('\0') != std::string::npos)
                return std::unexpected(invalid(std::format("Hook {}: a shell hook needs a command string.", i)));
            command = std::string(detail::py_strip(cmd.str()));
        } else {
            if (cmd.is_string())
                return std::unexpected(invalid(std::format("Hook {}: give the command as a list of arguments (or choose shell explicitly).", i)));
            bool ok = cmd.is_array() && cmd.size() > 0 && cmd.size() <= kHookArgMax;
            for (const auto& a : cmd.items())
                if (!a.is_string() || length(a.str()) > kHookArgChars || a.str().find('\0') != std::string::npos) ok = false;
            if (!ok) return std::unexpected(invalid(std::format("Hook {}: command must be a non-empty list of strings.", i)));
            const fs::path exe(feat_agent::expand_user(cmd[0].str()));
            if (!exe.is_absolute() || !executable_file(exe))
                return std::unexpected(invalid(std::format(
                    "Hook {}: the program must be an absolute path to an executable file ({}).", i, cmd[0].str())));
            command = Json::array();
            command.push_back(exe.string());
            for (std::size_t k = 1; k < cmd.size(); ++k) command.push_back(cmd[k]);
        }
        const Json& traw = h["timeout"];
        double timeout = 10.0;
        if (traw.truthy()) {
            auto t = py_float(traw);
            if (!t) return std::unexpected(invalid(std::format("Hook {}: timeout must be a number of seconds.", i)));
            timeout = *t;
        }
        // max(0.1, min(HOOK_TIMEOUT_MAX, timeout)) with Python's NaN behaviour (min keeps its first argument).
        double clamped = (timeout < kHookTimeoutMax) ? timeout : kHookTimeoutMax;
        if (std::isnan(timeout)) clamped = kHookTimeoutMax;
        clamped = (kHookTimeoutMin < clamped) ? clamped : kHookTimeoutMin;
        auto matcher = clean_text(h["matcher"].truthy() ? h["matcher"] : Json("*"), "Matcher", 200);
        if (!matcher) return std::unexpected(matcher.error());
        auto desc = clean_text(h["description"], "Description", 200);
        if (!desc) return std::unexpected(desc.error());
        const Json& id = h["id"];
        out.push_back(Json::object({{"id", id.is_string() && valid_id(id.str()) ? id.str() : new_id()},
                                    {"event", ev.str()},
                                    {"matcher", matcher->empty() ? std::string("*") : *matcher},
                                    {"command", std::move(command)},
                                    {"shell", shell},
                                    {"timeout", clamped},
                                    {"enabled", !(h["enabled"].is_bool() && !h["enabled"].bool_or(true))},
                                    {"description", *desc}}));
    }
    return out;
}

Json get_hooks(db::Database& db) {
    Json v = detail::kv_get(db, "ws_hooks");
    return v.is_array() ? v : Json::array();
}

Result<Json> set_hooks(db::Database& db, const Json& items) {
    auto hooks = clean_hooks(items);
    if (!hooks) return hooks;
    if (auto st = detail::kv_set(db, "ws_hooks", *hooks); !st) return std::unexpected(st.error());
    return hooks;
}

Json matching_hooks(const Json& hooks, std::string_view event, std::string_view tool) {
    Json out = Json::array();
    for (const auto& h : hooks.items()) {
        if (!h.is_object() || !h["enabled"].truthy() || h["event"].str() != event) continue;
        if (event == "pre_tool" || event == "post_tool") {
            const std::string matcher = h["matcher"].truthy() ? detail::py_str(h["matcher"]) : "*";
            if (!textlib::fnmatchcase(tool, matcher)) continue;
        }
        out.push_back(h);
    }
    return out;
}

Json HookResult::to_json() const {
    return Json::object({{"code", code ? Json(*code) : Json()}, {"stdout", out}, {"stderr", err}, {"timed_out", timed_out},
                         {"duration", duration}});
}

namespace {
#if ASTRALA_WINDOWS
// Reads what is available from `fd` into `buf` (kept up to `cap` bytes); false at EOF or error.
bool drain(int fd, std::string& buf, std::size_t cap) {
    std::array<char, 16384> chunk{};
    for (;;) {
        auto r = proc::read_some(fd, chunk);
        if (!r) return false;
        if (!*r) return true;   // nothing more for now
        if (**r == 0) return false;
        if (buf.size() < cap) buf.append(chunk.data(), std::min(**r, cap - buf.size()));
    }
}
#else
// Reads what is available from `fd` into `buf` (kept up to `cap` bytes); false at EOF or error.
bool drain(int fd, std::string& buf, std::size_t cap) {
    std::array<char, 16384> chunk{};
    for (;;) {
        const ssize_t n = ::read(fd, chunk.data(), chunk.size());
        if (n > 0) {
            const auto got = static_cast<std::size_t>(n);
            if (buf.size() < cap) buf.append(chunk.data(), std::min(got, cap - buf.size()));
            continue;
        }
        if (n == 0) return false;
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK;
    }
}
#endif
}   // namespace

HookResult run_hook(const Json& hook, const Json& payload, std::string_view cwd, const fs::path& data_dir, std::stop_token stop) {
    HookResult res;
    const auto t0 = Clock::now();
    proc::SpawnOptions o;
    if (hook["shell"].truthy()) {
#if ASTRALA_WINDOWS
        // No cmd.exe: a POSIX shell named by SHELL (Git for Windows' sh.exe) runs shell hooks, as /bin/sh does elsewhere.
        const char* sh = std::getenv("SHELL");   // NOLINT(concurrency-mt-unsafe): read-only
        std::optional<fs::path> shell;
        if (sh != nullptr && *sh != '\0' && fs::path(sh).is_absolute())
            if (auto r = proc::resolve_executable(sh, proc::Lookup::path_lookup, "")) shell = *r;
        if (!shell) {
            res.err = "could not start: shell hooks need a POSIX shell on Windows (set SHELL to the full path of sh.exe)";
            return res;
        }
        o.argv = {shell->string(), "-c", detail::py_str(hook["command"])};
#else
        o.argv = {"/bin/sh", "-c", detail::py_str(hook["command"])};
#endif
    } else {
        for (const auto& a : hook["command"].items()) o.argv.push_back(detail::py_str(a));
    }
#if ASTRALA_WINDOWS
    o.env = proc::Environment::from_parent({"PATH", "HOME", "USERPROFILE", "LANG", "LC_ALL", "TEMP", "TMP", "USERNAME", "SHELL"});
#else
    o.env = proc::Environment::from_parent({"PATH", "HOME", "LANG", "LC_ALL", "TMPDIR", "USER", "SHELL"});
#endif
    o.env.set("ASTRALA_HOOK_EVENT", hook["event"].str());
    std::error_code ec;
    // Python: cwd only when it is an existing folder. C++ also applies the working-folder rules (deny list, root,
    // data folder by identity); a refused folder is treated like a missing one.
    if (!cwd.empty() && fs::is_directory(cwd, ec) && !feat_agent::folder_refusal(cwd, data_dir)) o.cwd = fs::path(cwd);
    o.in = proc::Stdio::pipe();
    o.out = proc::Stdio::pipe();
    o.err = proc::Stdio::pipe();
    o.group = proc::Group::new_session;
    if (o.argv.empty()) {
        res.err = "could not start: empty command";
        return res;
    }
    auto child = proc::Process::spawn(o);
    if (!child) {
        res.err = cut("could not start: " + child.error().message, kHookOutput);
        return res;
    }
    proc::UniqueFd in = child->take_stdin(), out = child->take_stdout(), err = child->take_stderr();
    const std::string data = python_json_dumps(payload, PythonDumpOptions{.ensure_ascii = false});
    [[maybe_unused]] std::size_t written = 0;   // POSIX loop (Windows writes on a thread)
    double secs = hook["timeout"].truthy() ? hook["timeout"].double_or(10.0) : 10.0;
    if (!(secs > 0.0)) secs = 10.0;
    secs = std::min(secs, kHookTimeoutMax);
    const auto deadline = t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(secs));
    std::string obuf, ebuf;
    bool killed = false;
    auto kill_now = [&] {
        if (!killed) {
            (void)child->signal_group(SIGKILL);
            child->kill_tree();
            killed = true;
        }
    };
    if (data.empty()) in.reset();
    Clock::time_point drain_until{};
#if ASTRALA_WINDOWS
    // The payload goes in on its own thread (a Windows pipe has no POLLOUT); the stdin handle is closed when it is
    // written, or abandoned (stop) when the hook is killed.
    std::stop_source writer_stop;
    std::jthread writer;
    if (in.valid()) {
        writer = std::jthread([&in, &data, st = writer_stop.get_token(), deadline] {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            (void)proc::write_all(in.get(), data, std::max(left, std::chrono::milliseconds(1)), st);
            in.reset();
        });
    }
    while (out.valid() || err.valid()) {
        if (!killed && (Clock::now() >= deadline || stop.stop_requested())) {
            res.timed_out = !stop.stop_requested();
            kill_now();
            writer_stop.request_stop();
            drain_until = Clock::now() + std::chrono::seconds(2);   // communicate() after the kill, bounded
        }
        if (killed && Clock::now() >= drain_until) break;
        const std::array<int, 2> fds{out.valid() ? out.get() : -1, err.valid() ? err.get() : -1};
        auto ready = proc::wait_any_readable(fds, std::chrono::milliseconds(50));
        if (!ready) break;
        if (!*ready) continue;
        if (out.valid() && !drain(out.get(), obuf, kHookCaptureBytes)) out.reset();
        if (err.valid() && !drain(err.get(), ebuf, kHookCaptureBytes)) err.reset();
    }
    writer_stop.request_stop();
    if (writer.joinable()) writer.join();
#else
    while (out.valid() || err.valid()) {
        if (!killed && (Clock::now() >= deadline || stop.stop_requested())) {
            res.timed_out = !stop.stop_requested();
            kill_now();
            in.reset();
            drain_until = Clock::now() + std::chrono::seconds(2);   // communicate() after the kill, bounded
        }
        if (killed && Clock::now() >= drain_until) break;
        std::array<pollfd, 3> fds{};
        nfds_t n = 0;
        int idx_in = -1, idx_out = -1, idx_err = -1;
        if (in.valid()) {
            fds[n] = {in.get(), POLLOUT, 0};
            idx_in = static_cast<int>(n++);
        }
        if (out.valid()) {
            fds[n] = {out.get(), POLLIN, 0};
            idx_out = static_cast<int>(n++);
        }
        if (err.valid()) {
            fds[n] = {err.get(), POLLIN, 0};
            idx_err = static_cast<int>(n++);
        }
        const int pr = ::poll(fds.data(), n, 50);
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) continue;
        if (idx_in >= 0 && (fds[static_cast<std::size_t>(idx_in)].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            const ssize_t w = ::write(in.get(), data.data() + written, data.size() - written);
            if (w > 0) written += static_cast<std::size_t>(w);
            else if (w < 0 && errno != EAGAIN && errno != EINTR) in.reset();
            if (written >= data.size()) in.reset();
        }
        if (idx_out >= 0 && (fds[static_cast<std::size_t>(idx_out)].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
            if (!drain(out.get(), obuf, kHookCaptureBytes)) out.reset();
        if (idx_err >= 0 && (fds[static_cast<std::size_t>(idx_err)].revents & (POLLIN | POLLHUP | POLLERR)) != 0)
            if (!drain(err.get(), ebuf, kHookCaptureBytes)) err.reset();
    }
#endif
    in.reset();
    if (!killed) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        auto st = child->wait_for(std::max(left, std::chrono::milliseconds(0)));
        if (st) {
            res.code = st->returncode();
        } else {
            res.timed_out = true;
            kill_now();
        }
    }
    if (!res.code) res.code = child->wait().returncode();
    res.out = cut(detail::decode_replace(obuf), kHookOutput);
    res.err = cut(detail::decode_replace(ebuf), kHookOutput);
    res.duration = std::chrono::duration<double>(Clock::now() - t0).count();
    return res;
}

Json redact(const Json& value, int depth) {
    if (depth > 6) return "…";
    if (value.is_object()) {
        Json out = Json::object();
        for (const auto& [k, v] : value.members())
            out.set(k, detail::re_search("key|token|secret|password|passwd|authorization", k, 2) ? Json("[redacted]") : redact(v, depth + 1));
        return out;
    }
    if (value.is_array()) {
        Json out = Json::array();
        for (const auto& v : value.items()) out.push_back(redact(v, depth + 1));
        return out;
    }
    return value;
}

std::string summarize_args(const Json& args, std::size_t limit) {
    const std::string text = python_json_dumps(redact(args), PythonDumpOptions{.ensure_ascii = false});
    return length(text) <= limit ? text : cut(text, limit - 1) + "…";
}

Json hook_audit_row(const Json& hook, const HookResult& res, const HookRun& run, bool blocked, double now) {
    std::string cmd;
    if (hook["shell"].truthy()) {
        cmd = detail::py_str(hook["command"]);
    } else {
        std::vector<std::string> parts;
        for (const auto& a : hook["command"].items()) parts.push_back(textlib::shlex_quote(detail::py_str(a)));
        cmd = join(parts, " ");
    }
    auto opt = [](const std::string& s) { return s.empty() ? Json() : Json(s); };
    const Json args = Json::object({{"hook", hook["id"]}, {"command", cmd}, {"tool", opt(run.tool)}});
    return Json::object({{"ts", now},
                         {"user_id", run.user.empty() ? std::string("owner") : run.user},
                         {"session_id", opt(run.session_id)},
                         {"agent_id", opt(run.agent_id)},
                         {"tool", "hook:" + hook["event"].str()},
                         {"source", "hook"},
                         {"arguments", summarize_args(args)},
                         {"decision", blocked ? "deny" : "allow"},
                         {"how", res.timed_out ? "hook_timeout" : "hook"},
                         {"ok", (res.code && *res.code == 0 && !res.timed_out) ? 1 : 0},
                         {"duration", std::round(res.duration * 1000.0) / 1000.0},
                         {"result_size", static_cast<std::int64_t>(length(res.out) + length(res.err))},
                         {"cwd", opt(run.cwd)}});
}

std::optional<std::string> run_event(const Json& hooks, std::string_view event, const HookRun& run, const Json& extra,
                                     const fs::path& data_dir, const std::function<void(const Json& row)>& audit,
                                     std::stop_token stop) {
    auto opt = [](const std::string& s) { return s.empty() ? Json() : Json(s); };
    Json payload = Json::object({{"event", event}, {"session_id", opt(run.session_id)}, {"user", opt(run.user)},
                                 {"agent_id", opt(run.agent_id)}, {"cwd", opt(run.cwd)}, {"tool", opt(run.tool)}});
    for (const auto& [k, v] : extra.members()) payload.set(k, v);
    for (const auto& hook : matching_hooks(hooks, event, run.tool).items()) {
        const HookResult res = run_hook(hook, payload, run.cwd, data_dir, stop);
        const bool failed = res.timed_out || !res.code || *res.code != 0;
        const bool blocked = event == "pre_tool" && failed;
        if (audit) audit(hook_audit_row(hook, res, run, blocked, detail::now()));
        if (blocked) {
            if (res.timed_out) {
                const double t = hook["timeout"].double_or(10.0);
                std::string g = python_float_repr(t, false);   // f"{t:g}" for the values clean_hooks keeps
                if (g.ends_with(".0")) g.resize(g.size() - 2);
                return std::format("the hook timed out after {} s", g);
            }
            std::string why(detail::py_strip(res.err));
            if (why.empty()) why = std::string(detail::py_strip(res.out));
            if (why.empty()) why = std::format("exit code {}", res.code ? detail::py_str(Json(*res.code)) : std::string("None"));
            return cut(why, 500);
        }
        if (stop.stop_requested()) break;
    }
    return std::nullopt;
}

}   // namespace astrala::feat_workspace
