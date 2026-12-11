// Helper-process protocol client (cpp/docs/HELPER_PROTOCOL.md).
// Matches: astrala/audiogen.py (_run_worker: JSON lines from a worker on stdout, stderr kept as a log tail, the
// group killed on cancel), astrala/providers/llamacpp.py (log rotated to .1 at each start; guardian beside the
// child), astrala/modelsafety.py (harden_env: the caller applies Environment::harden_for_models()).
#if ASTRALA_WINDOWS
#include "win_util.hpp"

#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <thread>

#include "astrala/proc/guardian.hpp"
#include "astrala/proc/helper.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/sysinfo.hpp"

namespace astrala::proc {

using clock = std::chrono::steady_clock;

namespace {

constexpr std::size_t kMaxNameBytes = 64;            // event names and error codes
constexpr std::size_t kMaxErrorMessage = 16 * 1024;
constexpr std::size_t kMaxJsonDepth = 64;
constexpr std::size_t kStderrMaxLine = 64 * 1024;
constexpr std::chrono::milliseconds kWaitSlice{50};
constexpr std::chrono::milliseconds kControlWriteTimeout{1000};

bool valid_name(const Json& v) {
    return v.is_string() && !v.str().empty() && v.str().size() <= kMaxNameBytes;
}

bool only_keys(const Json& obj, std::initializer_list<std::string_view> keys) {
    return std::ranges::all_of(obj.members(), [&](const Json::Member& m) {
        return std::ranges::find(keys, std::string_view(m.first)) != keys.end();
    });
}

Error protocol_error(std::string message) { return Error{"protocol", std::move(message), 0}; }

clock::time_point add_deadline(std::chrono::milliseconds timeout) {
    if (timeout > std::chrono::hours(24 * 365)) return clock::time_point::max();
    return clock::now() + timeout;
}

std::chrono::milliseconds left_until(clock::time_point deadline) {
    if (deadline == clock::time_point::max()) return std::chrono::hours(24 * 365);
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now());
    return std::max(left, std::chrono::milliseconds(0));
}

void rotate(const std::filesystem::path& path) {
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        std::filesystem::rename(path, std::filesystem::path(path.string() + ".1"), ec);
    }
}

UniqueFd open_log(const std::filesystem::path& path) {
#if ASTRALA_WINDOWS
    auto h = win::open_file(path, FILE_APPEND_DATA | SYNCHRONIZE | FILE_READ_ATTRIBUTES, OPEN_ALWAYS, true);
    if (!h) return {};
    const int fd = win::to_fd(h->get());
    if (fd >= 0) (void)h->release();
    return UniqueFd(fd);
#else
    return UniqueFd(::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600));
#endif
}

}   // namespace

Result<HelperMessage> parse_helper_line(std::string_view line) {
    if (line.size() > kHelperMaxLine) return std::unexpected(protocol_error("line too long"));
    Json::ParseOptions po;
    po.max_depth = kMaxJsonDepth;
    po.max_bytes = kHelperMaxLine;
    auto parsed = Json::parse(line, po);
    if (!parsed) return std::unexpected(protocol_error("invalid JSON from the helper"));
    const Json& j = *parsed;
    if (!j.is_object()) return std::unexpected(protocol_error("a message must be a JSON object"));
    HelperMessage m;
    if (const Json* hello = j.find("hello")) {
        if (!only_keys(j, {"hello"}) || !hello->is_object()) return std::unexpected(protocol_error("invalid hello"));
        const Json& version = (*hello)["protocol"];
        if (!version.is_int() || version.int_or(0) != kHelperProtocol) {
            return std::unexpected(protocol_error("unsupported helper protocol version"));
        }
        m.kind = HelperMessage::Kind::hello;
        m.data = *hello;
        return m;
    }
    if (const Json* hb = j.find("heartbeat")) {
        if (!only_keys(j, {"heartbeat"}) || !hb->is_int()) return std::unexpected(protocol_error("invalid heartbeat"));
        m.kind = HelperMessage::Kind::heartbeat;
        m.id = hb->int_or(0);
        return m;
    }
    const Json& id = j["id"];
    if (!id.is_int() || id.int_or(0) < 1 || id.int_or(0) > kHelperMaxId) {
        return std::unexpected(protocol_error("missing or invalid id"));
    }
    m.id = id.int_or(0);
    const int shapes = static_cast<int>(j.contains("event")) + static_cast<int>(j.contains("result")) +
                       static_cast<int>(j.contains("error")) + static_cast<int>(j.contains("ask"));
    if (shapes != 1) return std::unexpected(protocol_error("a message needs exactly one of event, result, error, ask"));
    if (j.contains("ask")) {
        const Json& ask = j["ask"];
        if (!only_keys(j, {"id", "ask", "question", "data"}) || !ask.is_int() || ask.int_or(0) < 1 ||
            ask.int_or(0) > kHelperMaxId || !valid_name(j["question"])) {
            return std::unexpected(protocol_error("invalid ask"));
        }
        m.kind = HelperMessage::Kind::ask;
        m.ask = ask.int_or(0);
        m.name = j["question"].str();
        m.data = j["data"];
        return m;
    }
    if (j.contains("event")) {
        if (!only_keys(j, {"id", "event", "data"}) || !valid_name(j["event"])) {
            return std::unexpected(protocol_error("invalid event"));
        }
        m.kind = HelperMessage::Kind::event;
        m.name = j["event"].str();
        m.data = j["data"];
        return m;
    }
    if (j.contains("result")) {
        if (!only_keys(j, {"id", "result"})) return std::unexpected(protocol_error("invalid result"));
        m.kind = HelperMessage::Kind::result;
        m.data = j["result"];
        return m;
    }
    const Json& err = j["error"];
    if (!only_keys(j, {"id", "error"}) || !err.is_object() || !only_keys(err, {"code", "message"}) ||
        !valid_name(err["code"]) || !err["message"].is_string() || err["message"].str().size() > kMaxErrorMessage) {
        return std::unexpected(protocol_error("invalid error"));
    }
    m.kind = HelperMessage::Kind::error;
    m.name = err["code"].str();
    m.message = err["message"].str();
    return m;
}

// ------------------------------------------------------------------------------------------------- internals

struct Helper::Pending {
    std::uint64_t generation = 0;
    std::condition_variable cv;
    std::deque<std::pair<std::string, Json>> events;   // guarded by Helper::mu_
    struct Ask {
        std::int64_t id = 0;
        std::string question;
        Json data;
    };
    std::deque<Ask> asks;                               // guarded by Helper::mu_
    std::optional<Result<Json>> done;                   // guarded by Helper::mu_
};

// One running helper process. Destroyed only while Helper::mu_ is NOT held (its threads take that lock).
struct Helper::Instance {
    std::uint64_t generation = 0;
    std::optional<Process> proc;
    std::optional<Process> guardian;
    std::mutex write_mu;            // guards `in`; one line is written at a time
    UniqueFd in;
    bool hello = false;             // guarded by Helper::mu_
    bool dead = false;              // guarded by Helper::mu_
    Json hello_data;                // guarded by Helper::mu_
    std::atomic<std::uint64_t> resident{0};
    std::atomic<std::uint64_t> peak_resident{0};
    std::jthread reader;
    std::jthread errlog;
    std::jthread memwatch;

    Instance() = default;
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;
    ~Instance() {
        if (proc) proc->kill_tree();
        reader.request_stop();
        errlog.request_stop();
        memwatch.request_stop();
        // members are destroyed in reverse order: the threads are joined before the process is reaped
    }

    // Writes one line (with its '\n'); error if stdin is closed or the helper does not read.
    Status write_line(std::string_view line, std::chrono::milliseconds timeout) {
        std::lock_guard lock(write_mu);
        if (!in.valid()) return fail("unavailable", "the helper's input is closed");
        return write_all(in.get(), line, timeout);
    }

    // Sends the answer to one question of the helper.
    void answer(std::int64_t ask, const Result<Json>& value) {
        Json a = Json::object();
        a.set("answer", Json(static_cast<long long>(ask)));
        if (value) {
            a.set("result", *value);
        } else {
            a.set("error", Json::object({{"code", Json(value.error().code)}, {"message", Json(value.error().message)}}));
        }
        std::string line = a.dump();
        if (line.size() > kHelperMaxLine) {
            line = std::format(R"({{"answer":{},"error":{{"code":"too_large","message":"the answer is too large"}}}})", ask);
        }
        (void)write_line(line + "\n", kControlWriteTimeout);
    }
};

namespace {
Result<Json> denied(std::string message) { return std::unexpected(Error{"denied", std::move(message), 0}); }
}   // namespace

void Helper::fail_pending_locked(std::uint64_t generation, const Error& error) {
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (generation == 0 || it->second->generation == generation) {
            it->second->done = std::unexpected(error);
            it->second->cv.notify_all();
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }
}

std::optional<std::int64_t> Helper::on_message(std::uint64_t generation, HelperMessage&& message) {
    std::lock_guard lock(mu_);
    const bool is_ask = message.kind == HelperMessage::Kind::ask;
    if (!instance_ || instance_->generation != generation) return std::nullopt;
    switch (message.kind) {
    case HelperMessage::Kind::hello:
        instance_->hello = true;
        instance_->hello_data = std::move(message.data);
        cv_.notify_all();
        return std::nullopt;
    case HelperMessage::Kind::heartbeat:
        return std::nullopt;
    case HelperMessage::Kind::event:
    case HelperMessage::Kind::result:
    case HelperMessage::Kind::error:
    case HelperMessage::Kind::ask:
        break;
    }
    const auto it = pending_.find(message.id);
    if (it == pending_.end() || it->second->generation != generation) {   // unknown / late: ignored (asks: denied)
        return is_ask ? std::optional<std::int64_t>(message.ask) : std::nullopt;
    }
    auto& p = *it->second;
    if (is_ask) {
        if (p.asks.size() >= kHelperMaxPendingAsks) return message.ask;
        p.asks.push_back({message.ask, std::move(message.name), std::move(message.data)});
    } else if (message.kind == HelperMessage::Kind::event) {
        if (p.events.size() >= kHelperMaxQueuedEvents) p.events.pop_front();
        p.events.emplace_back(std::move(message.name), std::move(message.data));
    } else if (message.kind == HelperMessage::Kind::result) {
        p.done = std::move(message.data);
        backoff_ = std::chrono::milliseconds(0);   // a healthy helper: the next crash restarts at once-ish
        pending_.erase(it);
    } else {
        p.done = std::unexpected(Error{std::move(message.name), std::move(message.message), 0});
        pending_.erase(it);
    }
    p.cv.notify_all();
    return std::nullopt;
}

void Helper::on_died(std::uint64_t generation, std::string reason, std::string code) {
    std::lock_guard lock(mu_);
    if (!instance_ || instance_->generation != generation || instance_->dead) return;
    instance_->dead = true;
    ++crashes_;
    last_error_ = reason;
    backoff_ = backoff_.count() == 0 ? config_.backoff_initial : std::min(backoff_ * 2, config_.backoff_max);
    next_start_ = clock::now() + backoff_;
    fail_pending_locked(generation, Error{std::move(code), std::format("{} stopped: {}", config_.name, reason), 503});
    if (instance_->proc) instance_->proc->kill_tree();
    cv_.notify_all();
}

// ------------------------------------------------------------------------------------------------- Helper

Helper::Helper(HelperConfig config) : config_(std::move(config)) {
    if (config_.max_line == 0 || config_.max_line > kHelperMaxLine) config_.max_line = kHelperMaxLine;
}

Helper::~Helper() { shutdown(); }

Status Helper::start() { return start_until(add_deadline(config_.start_timeout)); }

Status Helper::start_until(clock::time_point deadline) {
    std::lock_guard serial(start_mu_);
    std::shared_ptr<Instance> old;
    clock::time_point not_before;
    {
        std::lock_guard lock(mu_);
        if (shut_) return fail("shutdown", std::format("{} has been shut down", config_.name));
        if (instance_ && !instance_->dead && instance_->hello) return {};
        old = std::move(instance_);
        not_before = next_start_;
    }
    old.reset();   // joins the old threads and reaps the old process, outside mu_
    if (clock::now() < not_before) {
        if (not_before > deadline) {
            return fail("unavailable", std::format("{} is restarting after a crash", config_.name), 503);
        }
        std::this_thread::sleep_until(not_before);
    }

    std::filesystem::path tmp;
    {
        std::lock_guard lock(mu_);
        if (temp_dir_.empty()) {
            std::filesystem::path root = config_.temp_root;
            if (root.empty()) {
                const char* t = std::getenv("TMPDIR");
                root = t != nullptr ? std::filesystem::path(std::string(t, ::strnlen(t, 4096))) : "/tmp";
            }
#if ASTRALA_WINDOWS
            if (config_.temp_root.empty()) {   // %TEMP% (TMPDIR is not a Windows variable)
                std::array<wchar_t, MAX_PATH + 2> buf{};
                const DWORD n = ::GetTempPathW(static_cast<DWORD>(buf.size()), buf.data());
                if (n > 0 && n < buf.size()) root = std::filesystem::path(std::wstring(buf.data(), n));
            }
            // A new folder (CreateDirectoryW fails if the name exists) with the private DACL (the Windows 0700).
            auto sec = win::PrivateSecurity::make();
            if (!sec) return fail("unavailable", "cannot create the helper's temp directory: " + sec.error().message, 503);
            const std::filesystem::path dir = root / ("astrala-helper-" + ids::token_hex(8));
            if (::CreateDirectoryW(dir.c_str(), sec->attributes()) == 0) {
                return fail("unavailable", "cannot create the helper's temp directory: " + win::last_error_text(), 503);
            }
            temp_dir_ = dir;
#else
            std::string tmpl = (root / "astrala-helper-XXXXXX").string();
            if (::mkdtemp(tmpl.data()) == nullptr) {
                return fail("unavailable", std::format("cannot create the helper's temp directory: {}",
                                                       std::strerror(errno)), 503);
            }
            (void)::chmod(tmpl.c_str(), 0700);
            temp_dir_ = tmpl;
#endif
        }
        tmp = temp_dir_;
    }

    SpawnOptions o;
    o.argv = config_.argv;
    o.env = config_.env;
    o.env.set("ASTRALA_HELPER_TMP", tmp.string());
    o.env.set("ASTRALA_HELPER_PROTOCOL", std::to_string(kHelperProtocol));
    o.env.set("ASTRALA_HELPER_HEARTBEAT", std::format("{:.3f}", static_cast<double>(config_.heartbeat_interval.count()) / 1000.0));
    o.env.set("ASTRALA_HELPER_MAX_LINE", std::to_string(config_.max_line));
    o.cwd = config_.cwd.empty() ? tmp : config_.cwd;
    o.in = Stdio::pipe();
    o.out = Stdio::pipe();
    o.err = config_.log_path.empty() ? Stdio::null() : Stdio::pipe();
    o.child_files = config_.child_files;
#if ASTRALA_WINDOWS
    o.sandbox = config_.sandbox;
#endif
    o.group = Group::new_session;
    if (!config_.log_path.empty()) rotate(config_.log_path);
    auto proc = Process::spawn(o);
    if (!proc) {
        std::lock_guard lock(mu_);
        ++crashes_;
        last_error_ = proc.error().message;
        return fail("unavailable", std::format("{} could not start: {}", config_.name, proc.error().message), 503);
    }

    auto inst = std::make_shared<Instance>();
    UniqueFd out = proc->take_stdout();
    UniqueFd err = proc->take_stderr();
    inst->in = proc->take_stdin();
    if (config_.guardian) {
        auto g = launch_guardian(proc->pid(), config_.guardian_exe);
        if (g) inst->guardian = std::move(*g);
    }
    inst->proc = std::move(*proc);
    std::uint64_t gen = 0;
    {
        std::lock_guard lock(mu_);
        if (shut_) {
            // shutdown() ran meanwhile: do not install; inst dies below, outside mu_
        } else {
            gen = ++generation_;
            inst->generation = gen;
            ++starts_;
            instance_ = inst;
        }
    }
    if (gen == 0) {
        inst.reset();
        return fail("shutdown", std::format("{} has been shut down", config_.name));
    }

    const std::size_t max_line = config_.max_line;
    const auto start_timeout = config_.start_timeout;
    const auto hb_timeout = config_.heartbeat_timeout;
    // The reader may use the Process through a plain pointer: the Instance owns both and joins the reader before
    // the Process is destroyed.
    Process* child = &*inst->proc;
    Instance* self = inst.get();
    inst->reader = std::jthread([this, gen, max_line, start_timeout, hb_timeout, child, self, fd = std::move(out)](std::stop_token st) mutable {
        LineReader lines(std::move(fd), {.max_line = max_line, .max_total = 0, .split_on_cr = false});
        bool got_hello = false;
        const auto on_died = [&](std::string reason) {
            this->on_died(gen, std::move(reason));
            child->kill_tree();
            (void)child->wait_for(kKillWait);   // reap now: no zombie until the next start
        };
        while (true) {
            auto l = lines.next(got_hello ? hb_timeout : start_timeout, st);
            if (st.stop_requested()) return;
            if (!l) {
                on_died(l.error().code == "timeout" ? (got_hello ? "no heartbeat from the helper" : "no hello from the helper")
                                                   : l.error().message);
                return;
            }
            if (!*l) {
                on_died("the helper exited");
                return;
            }
            if ((*l)->truncated) {
                on_died("protocol violation: line too long");
                return;
            }
            auto m = parse_helper_line((*l)->text);
            if (!m) {
                on_died("protocol violation: " + m.error().message);
                return;
            }
            const bool is_hello = m->kind == HelperMessage::Kind::hello;
            if (is_hello == got_hello) {   // hello must come first, and only once
                on_died(got_hello ? "protocol violation: second hello" : "protocol violation: no hello first");
                return;
            }
            got_hello = true;
            if (auto deny = on_message(gen, std::move(*m))) self->answer(*deny, denied("no request is waiting for this answer"));
        }
    });
    if (err.valid()) {
        inst->errlog = std::jthread([path = config_.log_path, max = config_.max_log_bytes, fd = std::move(err)](std::stop_token st) mutable {
            LineReader lines(std::move(fd), {.max_line = kStderrMaxLine, .max_total = 0, .split_on_cr = false});
            UniqueFd log = open_log(path);
            std::size_t size = 0;
            while (true) {
                auto l = lines.next(kForever, st);
                if (!l || !*l) return;
                std::string text = (*l)->text;
                if ((*l)->truncated) text += " [line cut]";
                text += '\n';
                if (size + text.size() > max) {
                    log.reset();
                    rotate(path);
                    log = open_log(path);
                    size = 0;
                }
                if (log.valid()) {
                    (void)write_all(log.get(), text, std::chrono::milliseconds(1000));
                    size += text.size();
                }
            }
        });
    }

    if (config_.memory_limit > 0) {
        inst->memwatch = std::jthread([this, gen, child, self, limit = config_.memory_limit, poll = config_.memory_poll](std::stop_token st) {
            std::mutex m;
            std::condition_variable_any cv;
            while (!st.stop_requested()) {
                auto mem = process_memory(child->pid());
                if (!mem) return;   // gone
                const std::uint64_t held = mem->held();
                self->resident = held;
                if (held > self->peak_resident) self->peak_resident = held;
                if (held > limit) {
                    on_died(gen, std::format("memory limit exceeded ({} MiB > {} MiB)", held >> 20, limit >> 20), "limit");
                    child->kill_tree();
                    return;
                }
                std::unique_lock lk(m);
                cv.wait_for(lk, st, poll, [] { return false; });
            }
        });
    }

    std::unique_lock lock(mu_);
    const auto hello_deadline = std::min(deadline, add_deadline(config_.start_timeout));
    cv_.wait_until(lock, hello_deadline, [&] { return inst->hello || inst->dead || shut_; });
    if (inst->hello && !inst->dead && !shut_) return {};
    std::string reason = inst->dead ? last_error_ : (shut_ ? "shut down" : "no hello from the helper in time");
    if (!inst->dead) {
        inst->dead = true;
        ++crashes_;
        last_error_ = reason;
        backoff_ = backoff_.count() == 0 ? config_.backoff_initial : std::min(backoff_ * 2, config_.backoff_max);
        next_start_ = clock::now() + backoff_;
    }
    std::shared_ptr<Instance> failed;
    if (instance_ == inst) failed = std::move(instance_);
    lock.unlock();
    failed.reset();
    inst.reset();
    return fail(shut_ ? "shutdown" : "unavailable", std::format("{} could not start: {}", config_.name, reason), 503);
}

Result<Json> Helper::call(std::string_view method, Json params, const CallOptions& options) {
    if (options.stop.stop_requested()) return fail("cancelled", "cancelled");
    if (method.empty() || method.size() > kMaxNameBytes) return fail("invalid", "invalid method name");
    if (params.is_null()) params = Json::object();
    if (!params.is_object()) return fail("invalid", "params must be a JSON object");
    const auto timeout = options.timeout.count() > 0 ? options.timeout : config_.request_timeout;
    const auto deadline = add_deadline(timeout);

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (auto st = start_until(deadline); !st) return std::unexpected(st.error());
        std::shared_ptr<Instance> inst;
        std::shared_ptr<Pending> pending;
        std::int64_t id = 0;
        {
            std::lock_guard lock(mu_);
            if (shut_) return fail("shutdown", std::format("{} has been shut down", config_.name));
            if (!instance_ || instance_->dead) continue;   // died between start and now: start again
            inst = instance_;
            id = ++next_id_;
            pending = std::make_shared<Pending>();
            pending->generation = inst->generation;
            pending_[id] = pending;
        }
        Json request = Json::object();
        request.set("id", Json(static_cast<long long>(id)));
        request.set("method", Json(method));
        request.set("params", std::move(params));
        std::string line = request.dump();
        const auto forget = [&] {
            std::lock_guard lock(mu_);
            pending_.erase(id);
        };
        if (line.size() > config_.max_line) {
            forget();
            return fail("invalid", "the request is too large for one line; pass large data as a file in temp_dir()");
        }
        line += '\n';
        if (auto st = inst->write_line(line, std::min(left_until(deadline), std::chrono::milliseconds(30'000))); !st) {
            forget();
            return fail("unavailable", std::format("{} did not accept the request: {}", config_.name, st.error().message), 503);
        }

        std::string why;
        std::deque<Pending::Ask> leftover;
        {
            std::unique_lock lock(mu_);
            while (true) {
                if (!pending->asks.empty()) {
                    auto asks = std::move(pending->asks);
                    pending->asks.clear();
                    lock.unlock();
                    for (auto& a : asks) {
                        inst->answer(a.id, options.on_ask ? options.on_ask(a.question, a.data)
                                                          : denied("the core does not answer this question"));
                    }
                    lock.lock();
                    continue;
                }
                if (!pending->events.empty()) {
                    auto events = std::move(pending->events);
                    pending->events.clear();
                    lock.unlock();
                    if (options.on_event) {
                        for (const auto& [name, data] : events) options.on_event(name, data);
                    }
                    lock.lock();
                    continue;
                }
                if (pending->done) return std::move(*pending->done);
                if (options.stop.stop_requested()) {
                    why = "cancelled";
                    break;
                }
                if (clock::now() >= deadline) {
                    why = "timeout";
                    break;
                }
                pending->cv.wait_until(lock, std::min(deadline, clock::now() + kWaitSlice));
            }
            pending_.erase(id);
            leftover = std::move(pending->asks);
        }
        for (const auto& a : leftover) inst->answer(a.id, denied("the request has ended"));
        Json cancel = Json::object();
        cancel.set("cancel", Json(static_cast<long long>(id)));
        (void)inst->write_line(cancel.dump() + "\n", kControlWriteTimeout);
        inst.reset();
        if (why == "timeout") return fail("timeout", std::format("{} did not answer {} in time", config_.name, method), 504);
        return fail("cancelled", "cancelled");
    }
    return fail("unavailable", std::format("{} is not available", config_.name), 503);
}

void Helper::shutdown() {
    std::shared_ptr<Instance> inst;
    std::filesystem::path tmp;
    {
        std::lock_guard lock(mu_);
        shut_ = true;
        inst = std::move(instance_);
        fail_pending_locked(0, Error{"shutdown", std::format("{} was shut down", config_.name), 503});
        tmp = std::move(temp_dir_);
        temp_dir_.clear();
        cv_.notify_all();
    }
    if (inst && inst->proc) {
        bool alive = false;
        {
            std::lock_guard lock(mu_);
            alive = !inst->dead;
        }
        if (alive) {
            (void)inst->write_line("{\"shutdown\":true}\n", kControlWriteTimeout);
            {
                std::lock_guard w(inst->write_mu);
                inst->in.reset();   // EOF on the helper's stdin
            }
            if (!inst->proc->wait_for(config_.shutdown_grace)) (void)inst->proc->stop(std::chrono::milliseconds(1000));
        }
    }
    inst.reset();
    if (!tmp.empty()) {
#if ASTRALA_WINDOWS
        (void)astrala::fs::remove_tree(tmp);   // the helper wrote here: never through a junction
#else
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
#endif
    }
}

void Helper::kill() {
    std::shared_ptr<Instance> inst;
    {
        std::lock_guard lock(mu_);
        inst = instance_;
    }
    if (inst && inst->proc) inst->proc->kill_tree();
}

HelperStatus Helper::status() const {
    std::lock_guard lock(mu_);
    HelperStatus s;
    s.starts = starts_;
    s.crashes = crashes_;
    s.last_error = last_error_;
    if (instance_ && !instance_->dead && instance_->hello) {
        s.running = true;
        s.pid = instance_->proc ? instance_->proc->pid() : -1;
        s.hello = instance_->hello_data;
        s.resident = instance_->resident.load();
        s.peak_resident = instance_->peak_resident.load();
    }
    return s;
}

std::filesystem::path Helper::temp_dir() const {
    std::lock_guard lock(mu_);
    return temp_dir_;
}

}   // namespace astrala::proc
