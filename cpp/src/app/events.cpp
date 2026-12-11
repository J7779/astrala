// Python matched: server.py (_stream: the start frame, task + queue, cancel on disconnect; _request_id; sse();
// /api/stop owner check via TASK_OWNER), astrala/agent.py (agent.tasks), publish.py (": ping").
#include <algorithm>
#include <limits>
#include <format>

#include "astrala/app/context.hpp"
#include "astrala/app/events.hpp"
#include "astrala/app/limits.hpp"
#include "astrala/base/ids.hpp"
#include "internal.hpp"

namespace astrala::app {

std::string sse_frame(const Event& event) {
    return "data: " + python_json_dumps(event, PythonDumpOptions{.ensure_ascii = false}) + "\n\n";
}

std::string_view sse_ping() noexcept { return ": ping\n\n"; }

namespace {
constexpr std::string_view kRawType = "sse_raw";
constexpr std::string_view kCommentType = "sse_comment";
constexpr std::string_view kBytesType = "stream_bytes";

// One `prefix` line per line of `text` (CRLF, CR and LF all end a line), so no caller text can end the frame.
void prefixed_lines(std::string& out, std::string_view prefix, std::string_view text) {
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\r' || text[i] == '\n') {
            out += prefix;
            out += text.substr(start, i - start);
            out += '\n';
            if (i < text.size() && text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
            start = i + 1;
        }
    }
}
}   // namespace

std::string sse_raw_frame(std::string_view data, std::string_view event_name, std::string_view id) {
    std::string out;
    if (const auto one = id.substr(0, id.find_first_of(std::string_view("\r\n\0", 3))); !one.empty()) {
        out += "id: ";
        out += one;
        out += '\n';
    }
    const auto cut = event_name.find_first_of("\r\n");
    if (const auto name = event_name.substr(0, cut); !name.empty()) {
        out += "event: ";
        out += name;
        out += '\n';
    }
    prefixed_lines(out, "data: ", data);
    out += '\n';
    return out;
}

std::string sse_comment_frame(std::string_view text) {
    std::string out;
    prefixed_lines(out, ": ", text);
    out += '\n';
    return out;
}

Event sse_raw_event(std::string_view data, std::string_view event_name, std::string_view id) {
    return Json::object({{"type", std::string(kRawType)}, {"data", std::string(data)}, {"event", std::string(event_name)},
                         {"id", std::string(id)}});
}

Event stream_bytes_event(std::string_view bytes) {
    return Json::object({{"type", std::string(kBytesType)}, {"bytes", std::string(bytes)}});
}

bool ndjson_line_ok(std::string_view chunk) noexcept {
    return !chunk.empty() && chunk.back() == '\n' && chunk.find('\n') == chunk.size() - 1;
}

std::optional<std::int64_t> last_event_id(const Context& ctx) noexcept {
    const auto hdr = ctx.header("last-event-id");
    if (!hdr || hdr->empty()) return std::nullopt;
    std::int64_t v = 0;
    for (const char c : *hdr) {
        if (c < '0' || c > '9') return std::nullopt;
        const int d = c - '0';
        if (v > (std::numeric_limits<std::int64_t>::max() - d) / 10) {
            v = std::numeric_limits<std::int64_t>::max();   // keep scanning: a later non-digit still refuses
            continue;
        }
        v = v * 10 + d;
    }
    return v;
}

std::int64_t resume_after(const Context& ctx, std::int64_t after) noexcept {
    if (const auto id = last_event_id(ctx)) return *id;
    return std::max<std::int64_t>(after, 0);
}

Event sse_comment_event(std::string_view text) {
    return Json::object({{"type", std::string(kCommentType)}, {"text", std::string(text)}});
}

std::optional<std::string> raw_stream_frame(const Event& event) {
    const std::string& type = event["type"].str();
    if (type == kRawType) return sse_raw_frame(event["data"].str(), event["event"].str(), event["id"].str());
    if (type == kBytesType) return event["bytes"].str();
    if (type == kCommentType) return sse_comment_frame(event["text"].str());
    return std::nullopt;
}

namespace {

bool coalescable(const Json& e) {
    const auto& type = e["type"].str();
    return (type == "text" || type == "reasoning") && e["text"].is_string();
}

class EventQueueImpl final : public EventQueue {
public:
    [[nodiscard]] bool push(Event event) override {
        std::unique_lock lock(mutex_);
        if (closed_) return false;
        if (queue_.size() >= kEventQueueCapacity && coalescable(event)) {
            // Merge into the newest queued delta of the same kind and parent instead of blocking.
            for (auto it = queue_.rbegin(); it != queue_.rend(); ++it) {
                if (!coalescable(*it)) break;
                if ((*it)["type"].str() == event["type"].str() && (*it)["parent"] == event["parent"]) {
                    it->set("text", (*it)["text"].str() + event["text"].str());
                    return true;
                }
                break;
            }
        }
        if (!space_.wait_for(lock, kEmitBlockLimit, [&] { return closed_ || queue_.size() < kEventQueueCapacity; }))
            return false;   // the consumer stalled for kEmitBlockLimit: the run stops
        if (closed_) return false;
        queue_.push_back(std::move(event));
        ready_.notify_one();
        return true;
    }

    [[nodiscard]] std::optional<Event> pop(std::chrono::milliseconds wait, std::stop_token stop) override {
        std::unique_lock lock(mutex_);
        if (!ready_.wait_for(lock, stop, wait, [&] { return !queue_.empty() || closed_; })) return std::nullopt;
        if (queue_.empty()) return std::nullopt;   // closed and drained
        Event e = std::move(queue_.front());
        queue_.pop_front();
        space_.notify_one();
        return e;
    }

    void close() noexcept override {
        std::lock_guard lock(mutex_);
        closed_ = true;
        ready_.notify_all();
        space_.notify_all();
    }

    [[nodiscard]] bool closed_and_empty() {
        std::lock_guard lock(mutex_);
        return closed_ && queue_.empty();
    }

private:
    std::mutex mutex_;                          // guards queue_ and closed_
    std::condition_variable_any ready_, space_;
    std::deque<Event> queue_;
    bool closed_ = false;
};

bool valid_request_id(std::string_view id) {
    if (id.empty() || id.size() > kMaxRequestIdBytes) return false;
    return std::ranges::all_of(id, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

}   // namespace

struct RunRegistryImpl::Run {
    std::string request_id;
    Principal owner;
    std::string kind;
    std::shared_ptr<EventQueueImpl> queue = std::make_shared<EventQueueImpl>();
    std::stop_source stop;
    std::atomic<bool> finished{false};
    std::jthread thread;   // last member: joined first on destruction
};

namespace {

class RunHandleImpl final : public RunHandle {
public:
    explicit RunHandleImpl(std::shared_ptr<RunRegistryImpl::Run> run) : run_(std::move(run)) {}
    ~RunHandleImpl() override { run_->stop.request_stop(); }
    [[nodiscard]] const std::string& request_id() const noexcept override { return run_->request_id; }
    [[nodiscard]] EventQueue& events() noexcept override { return *run_->queue; }
    void request_stop() noexcept override { run_->stop.request_stop(); }

private:
    std::shared_ptr<RunRegistryImpl::Run> run_;
};

}   // namespace

RunRegistryImpl::RunRegistryImpl(Log& log) : log_(log) {}
RunRegistryImpl::~RunRegistryImpl() { stop_all(std::chrono::seconds(5)); }

void RunRegistryImpl::reap_locked() {
    std::erase_if(runs_, [](const std::shared_ptr<Run>& r) { return r->finished.load(); });
}

std::string RunRegistryImpl::request_id(std::string_view wanted) const {
    if (valid_request_id(wanted)) {
        std::lock_guard lock(mutex_);
        const bool running = std::ranges::any_of(runs_, [&](const std::shared_ptr<Run>& r) {
            return !r->finished.load() && r->request_id == wanted;
        });
        if (!running) return std::string(wanted);
    }
    return ids::uuid4_hex();
}

Result<std::unique_ptr<RunHandle>> RunRegistryImpl::start(RunSpec spec) {
    auto run = std::make_shared<Run>();
    {
        std::lock_guard lock(mutex_);
        reap_locked();
        if (runs_.size() >= kMaxActiveRuns) return fail("limit", "Too many requests are running. Try again shortly.", 429);
        const auto mine = std::ranges::count_if(runs_, [&](const std::shared_ptr<Run>& r) { return r->owner.id == spec.owner.id; });
        if (std::cmp_greater_equal(mine, kMaxActiveRunsPerOwner))
            return fail("limit", "Too many of your requests are running. Try again shortly.", 429);
        if (spec.request_id.empty() || std::ranges::any_of(runs_, [&](const std::shared_ptr<Run>& r) { return r->request_id == spec.request_id; }))
            spec.request_id = ids::uuid4_hex();
        run->request_id = spec.request_id;
        run->owner = spec.owner;
        run->kind = spec.kind;
        runs_.push_back(run);
    }
    (void)run->queue->push(Json::object({{"type", "start"}, {"request_id", run->request_id}}));
    // The thread holds a raw pointer only: the Run (and so the jthread) is owned by the registry and the handle, never
    // by its own thread (a jthread must not destroy itself).
    Run* raw = run.get();
    auto body = std::move(spec.body);
    run->thread = std::jthread([raw, body = std::move(body), this] {
        auto queue = raw->queue;
        const std::stop_token stop = raw->stop.get_token();
        std::atomic<bool> done_sent{false};
        EmitFn emit = [&](Event e) -> bool {
            if (e["type"].str() == "done") done_sent = true;
            const bool ok = queue->push(std::move(e));
            if (!ok) raw->stop.request_stop();
            return ok && !stop.stop_requested();
        };
        Status st;
        try {
            st = body(emit, stop);
        } catch (const std::exception& e) {
            st = fail("internal", e.what());
        } catch (...) {
            st = fail("internal", "Internal error");
        }
        if (!st) {
            log_.write(LogLevel::warning, "astrala.runs", std::format("run {} failed: {}", raw->request_id, st.error().message));
            (void)queue->push(Json::object({{"type", "error"}, {"message", st.error().message}}));
            (void)queue->push(Json::object({{"type", "done"}}));
        } else if (!done_sent) {
            if (stop.stop_requested()) (void)queue->push(Json::object({{"type", "done"}, {"cancelled", true}}));
            else (void)queue->push(Json::object({{"type", "done"}}));
        }
        queue->close();
        raw->finished = true;
    });
    return std::unique_ptr<RunHandle>(std::make_unique<RunHandleImpl>(run));
}

bool RunRegistryImpl::stop(std::string_view request_id, const Principal& caller) {
    std::lock_guard lock(mutex_);
    for (const auto& r : runs_) {
        if (r->finished || r->request_id != request_id) continue;
        if (!r->owner.id.empty() && r->owner.id != caller.id) return false;   // not yours
        r->stop.request_stop();
        return true;
    }
    return false;
}

void RunRegistryImpl::stop_all(std::chrono::milliseconds wait) noexcept {
    std::vector<std::shared_ptr<Run>> runs;
    {
        std::lock_guard lock(mutex_);
        runs = runs_;
    }
    for (const auto& r : runs) {
        r->stop.request_stop();
        r->queue->close();
    }
    const auto deadline = std::chrono::steady_clock::now() + wait;
    for (const auto& r : runs) {
        while (!r->finished && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::lock_guard lock(mutex_);
    reap_locked();
}

std::size_t RunRegistryImpl::active() const noexcept {
    std::lock_guard lock(mutex_);
    return static_cast<std::size_t>(std::ranges::count_if(runs_, [](const std::shared_ptr<Run>& r) { return !r->finished.load(); }));
}

}   // namespace astrala::app
