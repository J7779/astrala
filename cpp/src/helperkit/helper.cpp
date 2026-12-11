// Helper side of protocol v1. Python matched: cpp/helpers/astrala_helper.py (Helper, Request, _dispatch, _finish,
// _ask, _on_answer, _read_lines, _heartbeats, _watch_parent, _wind_down), cpp/docs/HELPER_PROTOCOL.md.
#include "astrala/helperkit/helper.hpp"

#include <fcntl.h>
#if ASTRALA_WINDOWS
#include <io.h>
#include <windows.h>
// after windows.h:
#include <tlhelp32.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <deque>
#include <exception>
#include <format>
#include <print>
#include <thread>
#include <utility>
#include <vector>

#include "astrala/base/ids.hpp"

namespace astrala::helperkit {

namespace stdfs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

std::string cut_utf8(std::string_view s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) return std::string(s);
    std::size_t end = max_bytes;
    // Step back over continuation bytes (10xxxxxx) so a multi-byte sequence is not split.
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0U) == 0x80U) --end;
    return std::string(s.substr(0, end));
}

namespace {

bool valid_name(std::string_view n) noexcept { return !n.empty() && n.size() <= kMaxName; }

std::string clean_code(std::string_view code) {
    std::string c = cut_utf8(code, kMaxName);
    return c.empty() ? std::string("failed") : c;
}

// A request id as the protocol allows it: an integer (not a bool) in 1 .. 2^53-1.
std::optional<std::int64_t> valid_id(const Json* v) noexcept {
    if (v == nullptr || !v->is_int()) return std::nullopt;
    const auto id = v->int_or(0);
    if (id < 1 || id > kMaxId) return std::nullopt;
    return id;
}

Status write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        #if ASTRALA_WINDOWS
        const int n = ::_write(fd, data.data(), static_cast<unsigned>(std::min<std::size_t>(data.size(), 1u << 20)));
#else
        const ssize_t n = ::write(fd, data.data(), data.size());
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {   // a non-blocking stream (tests): wait until it drains
                std::this_thread::sleep_for(1ms);
                continue;
            }
            return fail("io", "The protocol stream is closed.");
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
}

std::size_t env_max_line() {
    const char* v = std::getenv("ASTRALA_HELPER_MAX_LINE");
    if (v == nullptr || *v == '\0') return kDefaultMaxLine;
    std::size_t n = 0;
    const std::string_view s(v);
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc() || p != s.data() + s.size()) return kDefaultMaxLine;
    return std::clamp(n, kMinMaxLine, kMaxMaxLine);
}

std::chrono::milliseconds env_heartbeat() {
    const char* v = std::getenv("ASTRALA_HELPER_HEARTBEAT");
    if (v == nullptr || *v == '\0') return kDefaultHeartbeat;
    double sec = 0;
    const std::string_view s(v);
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), sec);
    if (ec != std::errc() || p != s.data() + s.size() || !(sec > 0) || sec > 3600) return kDefaultHeartbeat;
    const auto ms = std::chrono::milliseconds(static_cast<std::int64_t>(sec * 1000.0));
    return std::clamp(ms, kMinHeartbeat, kMaxHeartbeat);
}

stdfs::path env_tmpdir() {
    if (const char* v = std::getenv("ASTRALA_HELPER_TMP"); v != nullptr && *v != '\0') return stdfs::path(v);
    if (const char* v = std::getenv("TMPDIR"); v != nullptr && *v != '\0') return stdfs::path(v);
#if ASTRALA_WINDOWS
    std::error_code ec;
    if (auto t = stdfs::temp_directory_path(ec); !ec) return t;
#endif
    return stdfs::path("/tmp");
}

long long self_pid() {
#if ASTRALA_WINDOWS
    return static_cast<long long>(::GetCurrentProcessId());
#else
    return static_cast<long long>(::getpid());
#endif
}

// The process that started this helper, and whether it is gone (POSIX: re-parenting changes getppid()).
#if ASTRALA_WINDOWS
pid_t parent_pid() {
    const DWORD me = ::GetCurrentProcessId();
    DWORD parent = 0;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL ok = ::Process32FirstW(snap, &e); ok != 0; ok = ::Process32NextW(snap, &e)) {
        if (e.th32ProcessID == me) parent = e.th32ParentProcessID;
    }
    ::CloseHandle(snap);
    return static_cast<pid_t>(parent);
}
bool parent_gone(pid_t parent) {
    // A handle opened once keeps the answer right even if the pid is reused; opened lazily on the first check.
    static HANDLE h = parent > 0 ? ::OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(parent)) : nullptr;
    if (h == nullptr) return parent > 0 && ::GetLastError() != ERROR_ACCESS_DENIED;
    return ::WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
}
#else
pid_t parent_pid() { return ::getppid(); }
bool parent_gone(pid_t parent) { return ::getppid() != parent; }
#endif

}   // namespace

// ------------------------------------------------------------------------------------------------ state

struct AskSlot {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;     // guarded by mu
    Json answer;           // guarded by mu
};

struct Helper::State {
    int out_fd = -1;
    bool own_out = false;
    std::mutex out_mu;                                   // one line at a time on the protocol stream

    std::mutex active_mu;                                // guards active
    std::map<std::int64_t, std::shared_ptr<Request>> active;

    std::mutex queue_mu;                                 // guards queue and quit
    std::condition_variable queue_cv;
    std::deque<std::pair<std::shared_ptr<Request>, const Helper::MethodSlot*>> queue;
    bool quit = false;
    std::vector<std::jthread> workers;

    std::mutex asks_mu;                                  // guards asks
    std::map<std::int64_t, std::shared_ptr<AskSlot>> asks;
    std::atomic<std::int64_t> next_ask{0};
    std::atomic<std::size_t> pending_asks{0};

    std::atomic<bool> accepting{true};
    std::atomic<bool> winding{false};
    bool exit_process = true;

    std::mutex beat_mu;                                  // with beat_cv: wakes the side threads on stop
    std::condition_variable_any beat_cv;
    std::stop_source side_stop;                          // heartbeats and parent watch
    std::vector<std::jthread> side;
};

// ------------------------------------------------------------------------------------------------ Request

Request::Request(Helper& helper, std::int64_t id, std::string method, Json params)
    : helper_(&helper), id_(id), method_(std::move(method)), params_(std::move(params)) {}

Status Request::emit(std::string_view event, const Json& data) {
    if (!valid_name(event)) return fail("invalid", "invalid event name");
    return helper_->send(Json::object({{"id", id_}, {"event", event}, {"data", data}}));
}

Result<Json> Request::ask(std::string_view question, const Json& data, std::chrono::milliseconds timeout) {
    if (!valid_name(question)) return fail("invalid", "invalid question name");
    return helper_->ask(*this, question, data, timeout);
}

Status Request::check_cancelled() const {
    if (cancelled()) return fail("cancelled", "cancelled");
    return {};
}

Status Request::sleep(std::chrono::milliseconds d) const {
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock lk(m);
    cv.wait_for(lk, stop_.get_token(), d, [] { return false; });
    return check_cancelled();
}

const stdfs::path& Request::tmpdir() const noexcept { return helper_->tmpdir(); }

Result<stdfs::path> Request::temp_path(std::string_view suffix) const {
    if (suffix.find('/') != std::string_view::npos || suffix.find('\0') != std::string_view::npos)
        return fail("invalid", "invalid suffix");
    return helper_->tmpdir() / std::format("{}-{}{}", cut_utf8(method_, 20), ids::uuid4_hex(), suffix);
}

Result<stdfs::path> Request::resolve_path(const Json& value) const {
    if (!value.is_string() || value.str().empty() || value.str().find('\0') != std::string::npos)
        return fail("bad_request", "expected a file path");
    std::error_code ec;
    stdfs::path p = stdfs::weakly_canonical(stdfs::absolute(stdfs::path(value.str()), ec), ec);
    if (ec) return fail("bad_request", "the path is outside the helper's temp directory");
    stdfs::path root = stdfs::weakly_canonical(helper_->tmpdir(), ec);
    if (ec) return fail("bad_request", "the path is outside the helper's temp directory");
    // Component-wise prefix: "/a/bc" is not inside "/a/b".
    auto [r_end, p_it] = std::ranges::mismatch(root, p);
    if (r_end != root.end()) return fail("bad_request", "the path is outside the helper's temp directory");
    for (auto it = p_it; it != p.end(); ++it)
        if (*it == "..") return fail("bad_request", "the path is outside the helper's temp directory");
    return p;
}

// ------------------------------------------------------------------------------------------------ Helper

Helper::Helper(HelperOptions options) : options_(std::move(options)), state_(std::make_unique<State>()) {
    options_.max_workers = std::clamp<std::size_t>(options_.max_workers, 1, kMaxWorkers);
    if (!options_.capabilities.is_object()) options_.capabilities = Json::object();
    tmpdir_ = env_tmpdir();
    max_line_ = env_max_line();
}

Helper::~Helper() {
    {
        std::lock_guard lk(state_->queue_mu);
        state_->quit = true;
    }
    state_->queue_cv.notify_all();
    state_->side_stop.request_stop();
    state_->beat_cv.notify_all();
    state_->workers.clear();
    state_->side.clear();
    if (state_->own_out && state_->out_fd >= 0) ::close(state_->out_fd);
}

Status Helper::method(std::string_view name, Method fn) {
    if (!valid_name(name) || !fn) return fail("invalid", "invalid method name");
    methods_.insert_or_assign(std::string(name), MethodSlot{std::move(fn)});
    return {};
}

Status Helper::send(const Json& message) {
    std::string text = message.dump();
    if (text.size() > max_line_)
        return fail("too_large", "the message is larger than one protocol line; write it to a temp file");
    text.push_back('\n');
    std::lock_guard lk(state_->out_mu);
    if (state_->out_fd < 0) return fail("io", "The protocol stream is closed.");
    return write_all(state_->out_fd, text);
}

Result<Json> Helper::ask(Request& req, std::string_view question, const Json& data, std::chrono::milliseconds timeout) {
    State& s = *state_;
    if (s.pending_asks.fetch_add(1) >= kMaxPendingAsks) {
        s.pending_asks.fetch_sub(1);
        return fail("too_many_asks", "too many questions are waiting for the core");
    }
    auto slot = std::make_shared<AskSlot>();
    const std::int64_t aid = ++s.next_ask;
    {
        std::lock_guard lk(s.asks_mu);
        s.asks[aid] = slot;
    }
    struct Release {
        State& s;
        std::int64_t aid;
        ~Release() {
            std::lock_guard lk(s.asks_mu);
            s.asks.erase(aid);
            s.pending_asks.fetch_sub(1);
        }
    } release{s, aid};
    if (auto st = send(Json::object({{"id", req.id()}, {"ask", aid}, {"question", question}, {"data", data}})); !st)
        return std::unexpected(st.error());
    const auto end = Clock::now() + std::max(timeout, 0ms);
    Json answer;
    {
        std::unique_lock lk(slot->mu);
        while (!slot->done) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now());
            slot->cv.wait_for(lk, std::clamp(left, 0ms, 50ms));
            if (slot->done) break;
            if (req.cancelled()) return fail("cancelled", "cancelled");
            if (Clock::now() >= end) return fail("denied", "no answer from the core in time");
        }
        answer = std::move(slot->answer);
    }
    if (const Json* err = answer.find("error")) {
        std::string code = (*err)["code"].is_string() && !(*err)["code"].str().empty() ? (*err)["code"].str() : "denied";
        std::string msg = (*err)["message"].is_string() && !(*err)["message"].str().empty() ? (*err)["message"].str()
                                                                                         : std::string("denied");
        return fail(cut_utf8(code, kMaxName), cut_utf8(msg, kMaxErrorMessage));
    }
    const Json* r = answer.find("result");
    return r ? *r : Json();
}

int Helper::run(const RunOptions& ro) {
    State& s = *state_;
#if ASTRALA_WINDOWS
    // Windows has no SIGPIPE (a write to a closed pipe fails). The protocol is bytes: no CRLF translation.
    (void)::_setmode(ro.in_fd, _O_BINARY);
    (void)::_setmode(ro.out_fd, _O_BINARY);
#else
    std::signal(SIGPIPE, SIG_IGN);   // a closed protocol stream is an error value, not a signal
#endif
    if (ro.max_line) max_line_ = std::clamp(ro.max_line, kMinMaxLine, kMaxMaxLine);
    if (!ro.tmpdir.empty()) tmpdir_ = ro.tmpdir;
    const auto heartbeat = ro.heartbeat.count() > 0 ? std::clamp(ro.heartbeat, kMinHeartbeat, kMaxHeartbeat)
                                                    : env_heartbeat();
    s.exit_process = ro.exit_process;
    if (ro.redirect_stdout) {
#if ASTRALA_WINDOWS
        const int dup_out = ::_dup(ro.out_fd);   // C runtime descriptors are not inherited by CreateProcess children
        if (dup_out >= 0) (void)::_setmode(dup_out, _O_BINARY);
#else
        const int dup_out = ::fcntl(ro.out_fd, F_DUPFD_CLOEXEC, 3);
#endif
        if (dup_out < 0) return 2;
        s.out_fd = dup_out;
        s.own_out = true;
        std::fflush(stdout);
        if (::dup2(2, 1) < 0) return 2;   // stray writes to fd 1 go to the log
    } else {
        s.out_fd = ro.out_fd;
    }
    const pid_t parent = parent_pid();

    auto log = [this](std::string_view text) {
        std::println(stderr, "[{}] {}", options_.name, text);
        std::fflush(stderr);
    };
    // An error always reaches the core: a message too long for the line limit is cut further (Python dropped the
    // whole frame, leaving the core to wait for its timeout).
    auto send_error = [this](std::int64_t id, std::string_view code, std::string_view message) {
        auto frame = [&](std::size_t max_msg) {
            return Json::object({{"id", id}, {"error", Json::object({{"code", clean_code(code)},
                                                                    {"message", cut_utf8(message, max_msg)}})}});
        };
        auto st = send(frame(kMaxErrorMessage));
        if (!st && st.error().code == "too_large") (void)send(frame(max_line_ / 8));
    };

    // ---- hello
    Json methods = Json::array();
    for (const auto& [n, fn] : methods_) methods.push_back(n);   // std::map: sorted, as Python's sorted()
    if (auto st = send(Json::object({{"hello", Json::object({{"protocol", kProtocol}, {"helper", options_.name},
                                                             {"pid", self_pid()},
                                                             {"methods", std::move(methods)},
                                                             {"capabilities", options_.capabilities},
                                                             {"model_guard", options_.model_guard}})}}));
        !st)
        return 2;

    // ---- workers
    auto finish = [&, this](const std::shared_ptr<Request>& req, const Method& fn) {
        Result<Json> r = fail("cancelled", "cancelled");
        if (!req->cancelled()) {
            try {
                r = fn(*req);
            } catch (const std::exception& e) {
                r = fail("failed", std::format("Exception: {}", e.what()));
            } catch (...) {
                r = fail("failed", "Exception: an unknown exception");
            }
            if (req->cancelled()) r = fail("cancelled", "cancelled");
        }
        if (r) {
            auto st = send(Json::object({{"id", req->id()}, {"result", std::move(*r)}}));
            if (!st && st.error().code == "too_large") send_error(req->id(), "too_large", st.error().message);
        } else {
            send_error(req->id(), r.error().code, r.error().message);
        }
        std::lock_guard lk(s.active_mu);
        s.active.erase(req->id());
    };
    for (std::size_t i = 0; i < options_.max_workers; ++i) {
        s.workers.emplace_back([&s, finish]() {
            while (true) {
                std::pair<std::shared_ptr<Request>, const Helper::MethodSlot*> job;
                {
                    std::unique_lock lk(s.queue_mu);
                    s.queue_cv.wait(lk, [&] { return s.quit || !s.queue.empty(); });
                    if (s.queue.empty()) return;   // quit and nothing left
                    job = std::move(s.queue.front());
                    s.queue.pop_front();
                }
                finish(job.first, job.second->fn);
            }
        });
    }

    auto cancel_all = [&s] {
        std::lock_guard lk(s.active_mu);
        for (auto& [id, r] : s.active) r->cancel();
    };
    auto wait_idle = [&s](std::chrono::milliseconds d) {
        const auto end = Clock::now() + d;
        while (Clock::now() < end) {
            {
                std::lock_guard lk(s.active_mu);
                if (s.active.empty()) return true;
            }
            std::this_thread::sleep_for(20ms);
        }
        std::lock_guard lk(s.active_mu);
        return s.active.empty();
    };
    // _wind_down: accept nothing more, give running requests the grace, then leave.
    auto wind_down = [&](std::string_view why, bool host_gone) {
        if (s.winding.exchange(true)) return false;   // another thread is already ending the process
        s.accepting = false;
        log(std::format("stopping: {}", why));
        if (host_gone) cancel_all();
        if (!wait_idle(kHostGoneGrace) && !host_gone) {
            cancel_all();
            (void)wait_idle(500ms);
        }
        s.side_stop.request_stop();
        s.beat_cv.notify_all();
        std::size_t left = 0;
        {
            std::lock_guard lk(s.active_mu);
            left = s.active.size();
        }
        if (left) log(std::format("{} request(s) still running after the grace period: exiting anyway", left));
        if (s.exit_process) {
            // Never joined (a worker may ignore cancel); detached so the exit is not reported as a thread leak
            // (ThreadSanitizer). The vectors are filled before the reader starts and never change afterwards.
            for (auto& t : s.side)
                if (t.joinable()) t.detach();
            for (auto& t : s.workers)
                if (t.joinable()) t.detach();
            std::fflush(stderr);
            ::_exit(0);
        }
        return true;
    };

    // ---- heartbeats and parent watch
    s.side.emplace_back([this, &s, heartbeat](std::stop_token) {
        const auto st = s.side_stop.get_token();
        for (std::int64_t seq = 1;; ++seq) {
            {
                std::unique_lock lk(s.beat_mu);
                if (s.beat_cv.wait_for(lk, st, heartbeat, [&] { return st.stop_requested(); })) return;
            }
            if (!send(Json::object({{"heartbeat", seq}}))) return;
        }
    });
    if (ro.watch_parent && ro.exit_process) {
        s.side.emplace_back([&s, parent, wind_down](std::stop_token) {
            const auto st = s.side_stop.get_token();
            while (true) {
                {
                    std::unique_lock lk(s.beat_mu);
                    if (s.beat_cv.wait_for(lk, st, kParentPoll, [&] { return st.stop_requested(); })) return;
                }
                if (parent_gone(parent)) {
                    (void)wind_down(std::format("the parent process {} is gone", parent), true);
                    return;
                }
            }
        });
    }

    // ---- reading (_read_lines + _dispatch)
    auto dispatch = [&, this](const Json& msg) -> bool {
        if (!msg.is_object()) {
            log("ignored a message that is not an object");
            return true;
        }
        if (const Json* sd = msg.find("shutdown"); sd != nullptr && sd->is_bool() && sd->bool_or(false)) return false;
        if (const Json* a = msg.find("answer")) {
            std::shared_ptr<AskSlot> slot;
            if (auto aid = valid_id(a)) {
                std::lock_guard lk(s.asks_mu);
                if (auto it = s.asks.find(*aid); it != s.asks.end()) slot = it->second;
            }
            if (!slot) {
                log("ignored an answer nobody waits for");
                return true;
            }
            {
                std::lock_guard lk(slot->mu);
                slot->answer = msg;
                slot->done = true;
            }
            slot->cv.notify_all();
            return true;
        }
        if (const Json* c = msg.find("cancel")) {
            if (auto cid = valid_id(c)) {
                std::lock_guard lk(s.active_mu);
                if (auto it = s.active.find(*cid); it != s.active.end()) it->second->cancel();
            }
            return true;
        }
        auto rid = valid_id(msg.find("id"));
        if (!rid) {
            log("ignored a request without a valid id");
            return true;
        }
        const Json* method = msg.find("method");
        Json params = Json::object();
        if (const Json* p = msg.find("params"); p != nullptr && !p->is_null()) params = *p;
        if (method == nullptr || !method->is_string() || !params.is_object()) {
            send_error(*rid, "bad_request", "a request needs a method name and params as an object");
            return true;
        }
        auto fn = methods_.find(method->str());
        if (fn == methods_.end()) {
            send_error(*rid, "unknown_method",
                       std::format("{} has no method '{}'", options_.name, cut_utf8(method->str(), kMaxName)));
            return true;
        }
        if (!s.accepting) {
            send_error(*rid, "unavailable", std::format("{} is shutting down", options_.name));
            return true;
        }
        auto req = std::make_shared<Request>(*this, *rid, method->str(), std::move(params));
        {
            std::lock_guard lk(s.active_mu);
            if (s.active.contains(*rid)) {
                send_error(*rid, "bad_request", "this id is already in use");
                return true;
            }
            std::lock_guard qk(s.queue_mu);
            if (s.queue.size() >= kMaxQueuedRequests) {
                send_error(*rid, "busy", std::format("{} has too many requests waiting", options_.name));
                return true;
            }
            s.active[*rid] = req;
            s.queue.emplace_back(req, &fn->second);
        }
        s.queue_cv.notify_one();
        return true;
    };

    bool shutdown = false;
    {
        std::string line;
        bool skipping = false;   // inside an over-long line: discard up to its end
        std::vector<char> buf(64 * 1024);
        Json::ParseOptions po;
        po.max_bytes = max_line_;
        bool stop_reading = false;
        while (!stop_reading) {
            #if ASTRALA_WINDOWS
            const int n = ::_read(ro.in_fd, buf.data(), static_cast<unsigned>(buf.size()));
#else
            const ssize_t n = ::read(ro.in_fd, buf.data(), buf.size());
#endif
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN) {
                    std::this_thread::sleep_for(1ms);
                    continue;
                }
                break;
            }
            if (n == 0) break;
            std::string_view chunk(buf.data(), static_cast<std::size_t>(n));
            while (!chunk.empty() && !stop_reading) {
                const auto nl = chunk.find('\n');
                const std::string_view part = chunk.substr(0, nl);
                if (!skipping) {
                    if (line.size() + part.size() > max_line_) {
                        line.clear();
                        skipping = true;
                    } else {
                        line.append(part);
                    }
                }
                if (nl == std::string_view::npos) break;
                chunk.remove_prefix(nl + 1);
                if (skipping) {
                    skipping = false;
                    log("skipped an over-long input line");
                    continue;
                }
                const bool blank = std::ranges::all_of(line, [](char c) { return c == ' ' || c == '\t' || c == '\r'; });
                if (!blank) {
                    auto msg = Json::parse(line, po);
                    if (!msg) {
                        log("ignored a line that is not JSON");
                    } else if (!dispatch(*msg)) {
                        shutdown = true;
                        stop_reading = true;
                    }
                }
                line.clear();
            }
        }
    }
    s.accepting = false;
    const bool ended_here = shutdown ? wind_down("shutdown requested", false) : wind_down("the host closed stdin", true);
    if (!ended_here) {
        // The parent watch is ending the process (it calls _exit); never return into the caller meanwhile.
        while (true) std::this_thread::sleep_for(1s);
    }
    {
        std::lock_guard lk(s.queue_mu);
        s.quit = true;
    }
    s.queue_cv.notify_all();
    s.workers.clear();   // joins (tests: methods honour cancellation)
    s.side.clear();
    {
        std::lock_guard lk(s.out_mu);
        if (s.own_out && s.out_fd >= 0) ::close(s.out_fd);
        s.out_fd = -1;
        s.own_out = false;
    }
    return 0;
}

}   // namespace astrala::helperkit
