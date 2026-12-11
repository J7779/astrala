// The workbench command runner. Python reference: astrala/terminal.py (scrub_env via proc::Environment::
// scrubbed_parent, split, decide, Job.view, Runner.start/_run/_kill/stop/shutdown, MAX_JOBS_PER_USER, HISTORY).
#include "astrala/feat_workspace/terminal.hpp"

#include <signal.h>
#if !ASTRALA_WINDOWS
#include <poll.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <format>
#include <stop_token>
#include <thread>

#include "astrala/base/ids.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_agent/tools.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/textlib/shlex.hpp"
#include "internal.hpp"

namespace astrala::feat_workspace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

Result<std::vector<std::string>> split_command(const Json& command) {
    if (!command.is_string() || detail::py_strip(command.str()).empty() || length(command.str()) > kMaxCommandLength ||
        command.str().find('\0') != std::string::npos)
        return std::unexpected(Error{"invalid", "Type a command (at most 8000 characters).", 400});
    auto argv = textlib::shlex_split(command.str());
    if (!argv) return std::unexpected(Error{"invalid", "Could not parse the command: " + argv.error().message, 400});
    if (argv->empty()) return std::unexpected(Error{"invalid", "Type a command.", 400});
    return argv;
}

std::pair<std::string, std::string> decide(std::string_view rule_effect, std::string_view verdict, std::string_view mode,
                                           bool confirmed) {
    if (rule_effect == "deny" || verdict == "deny") return {"deny", "deny_rule"};
    if (mode == "plan") return {"deny", "plan"};
    if (verdict == "unresolved") return confirmed ? std::pair<std::string, std::string>{"run", "confirmed"}
                                                  : std::pair<std::string, std::string>{"confirm", "unresolved"};
    if (mode == "auto") return {"run", "auto"};
    if (rule_effect == "allow") return {"run", "rule"};
    return confirmed ? std::pair<std::string, std::string>{"run", "confirmed"} : std::pair<std::string, std::string>{"confirm", "ask"};
}

// One job. `mutex` guards every field below it; `thread` is joined by the runner (never detached).
struct Runner::Job {
    std::string id, user, cwd, command, kind;
    std::vector<std::string> argv;
    double started = 0.0;
    mutable std::mutex mutex;
    std::string out;
    std::size_t total = 0;
    bool done = false;
    std::optional<int> code;
    std::optional<double> ended;
    bool stopped = false, timed_out = false;
    std::optional<std::string> error;
    std::mutex join_mutex;   // serialises join() of `thread` (two threads must never join it at once)
    std::jthread thread;     // its callable holds a plain Job* (the runner joins before the Job can go away)

    [[nodiscard]] Json view(std::int64_t offset) const {
        std::lock_guard lock(mutex);
        const auto off = static_cast<std::size_t>(std::clamp<std::int64_t>(offset, 0, static_cast<std::int64_t>(out.size())));
        return Json::object({{"id", id}, {"command", command}, {"cwd", cwd}, {"started", started}, {"done", done},
                             {"code", code ? Json(*code) : Json()}, {"ended", ended ? Json(*ended) : Json()}, {"stopped", stopped},
                             {"timed_out", timed_out}, {"error", error ? Json(*error) : Json()}, {"kind", kind},
                             {"offset", static_cast<std::int64_t>(out.size())}, {"total", static_cast<std::int64_t>(total)},
                             {"truncated", total > out.size()}, {"out", detail::decode_replace(std::string_view(out).substr(off))}});
    }
};

namespace {
std::string py_repr(std::string_view s) {
    const bool dq = s.find('\'') != std::string_view::npos && s.find('"') == std::string_view::npos;
    const char q = dq ? '"' : '\'';
    std::string out(1, q);
    for (char c : s) {
        if (c == '\\' || c == q) out += '\\';
        out += c;
    }
    return out + q;
}

void run_job(std::stop_token stop, Runner::Job* job, std::chrono::seconds timeout, std::size_t max_bytes,
             const std::function<void(const Json&)>& on_done) {
    auto finish = [&] {
        {
            std::lock_guard lock(job->mutex);
            if (job->total > job->out.size()) job->out += std::format("\n[output truncated: {} more bytes]\n", job->total - job->out.size());
            job->done = true;
            job->ended = detail::now();
        }
        if (on_done) on_done(job->view(0));
    };
    proc::SpawnOptions o;
    o.argv = job->argv;
    if (o.argv[0].find('/') != std::string::npos && !fs::path(o.argv[0]).is_absolute()) o.argv[0] = (fs::path(job->cwd) / o.argv[0]).string();
    o.lookup = proc::Lookup::path_lookup;
    o.env = proc::Environment::scrubbed_parent();
    o.cwd = job->cwd;
    o.in = proc::Stdio::null();
    o.out = proc::Stdio::pipe();
    o.err = proc::Stdio::to_stdout();
    o.group = proc::Group::new_session;
    auto child = proc::Process::spawn(o);
    if (!child) {
        std::lock_guard lock(job->mutex);
        std::string why = child.error().message;
        if (child.error().code == "not_found") why = "No such file or directory";
        job->error = std::format("Could not start {}: {}", py_repr(job->argv[0]), why);
        job->out += *job->error + "\n";
        job->code = 127;
        job->done = true;
        job->ended = detail::now();
    }
    if (!child) {
        if (on_done) on_done(job->view(0));
        return;
    }
    proc::UniqueFd fd = child->take_stdout();
    const auto deadline = Clock::now() + timeout;
    bool timed_out = false, stopped = false;
    std::array<char, kReadChunk> chunk{};
    while (fd.valid()) {
        if (stop.stop_requested()) {
            stopped = true;
            break;
        }
        if (Clock::now() >= deadline) {
            timed_out = true;
            break;
        }
#if ASTRALA_WINDOWS
        auto ready = proc::wait_readable(fd.get(), std::chrono::milliseconds(100));
        if (!ready) break;
        if (!*ready) continue;
        auto r = proc::read_some(fd.get(), chunk);
        if (!r) break;
        if (!*r) continue;
        if (**r == 0) break;
        const auto got = **r;
#else
        pollfd p{fd.get(), POLLIN, 0};
        const int pr = ::poll(&p, 1, 100);
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) continue;
        const ssize_t n = ::read(fd.get(), chunk.data(), chunk.size());
        if (n == 0) break;
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            break;
        }
        const auto got = static_cast<std::size_t>(n);
#endif
        std::lock_guard lock(job->mutex);
        job->total += got;
        if (job->out.size() < max_bytes) job->out.append(chunk.data(), std::min(got, max_bytes - job->out.size()));
    }
    fd.reset();
    if (!timed_out && !stopped) {
        // The output ended; the program may still run (it closed its output): the same time limit applies.
        while (true) {
            if (stop.stop_requested()) {
                stopped = true;
                break;
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            if (left <= std::chrono::milliseconds(0)) {
                timed_out = true;
                break;
            }
            auto st = child->wait_for(std::min(left, std::chrono::milliseconds(100)));
            if (st) {
                std::lock_guard lock(job->mutex);
                job->code = st->returncode();
                break;
            }
        }
    }
    if (timed_out || stopped) {
        (void)child->signal_group(SIGKILL);
        child->kill_tree();
        const int rc = child->wait().returncode();
        std::lock_guard lock(job->mutex);
        if (timed_out) {
            job->timed_out = true;
            job->code = rc;
            job->out += std::format("\n[stopped after {}s]\n", timeout.count());
        } else {
            job->stopped = true;
            job->code = -SIGKILL;
        }
    }
    finish();
}

void join_job(Runner::Job& j) {
    std::lock_guard lock(j.join_mutex);
    if (j.thread.joinable() && j.thread.get_id() != std::this_thread::get_id()) j.thread.join();
}
}   // namespace

Runner::Runner(fs::path data_dir) : data_dir_(std::move(data_dir)) {}

Runner::~Runner() { shutdown(); }

std::vector<std::shared_ptr<Runner::Job>> Runner::trim(std::string_view user) {
    std::vector<std::shared_ptr<Job>> old, removed;
    for (const auto& [id, j] : jobs_) {
        if (j->user != user) continue;
        std::lock_guard lock(j->mutex);
        if (j->done) old.push_back(j);
    }
    if (old.size() <= kJobHistory) return removed;
    std::ranges::sort(old, {}, [](const std::shared_ptr<Job>& j) { return j->started; });
    for (std::size_t i = 0; i + kJobHistory < old.size(); ++i) {
        auto it = jobs_.find(old[i]->id);
        if (it == jobs_.end()) continue;
        removed.push_back(it->second);
        jobs_.erase(it);
    }
    return removed;
}

Result<std::string> Runner::start(std::string_view user, std::string_view cwd, std::string_view command,
                                  std::vector<std::string> argv, StartOptions options) {
    if (argv.empty() || argv[0].empty()) return std::unexpected(Error{"invalid", "Type a command.", 400});
    if (options.timeout <= std::chrono::seconds(0) || options.timeout > kMaxJobTimeout || options.max_bytes == 0 ||
        options.max_bytes > kMaxJobOutputBytes)
        return std::unexpected(Error{"invalid", "The command limits are out of range.", 400});
    // Working-folder rules at use (C++: the devtools root was checked when it was added; checked again here).
    std::error_code ec;
    if (auto why = feat_agent::folder_refusal(cwd, data_dir_)) return std::unexpected(Error{"forbidden", *why, 403});
    if (!fs::is_directory(cwd, ec)) return std::unexpected(Error{"invalid", std::format("Not a folder: {}", cwd), 400});
    auto job = std::make_shared<Job>();
    job->id = ids::uuid4_hex().substr(0, 16);
    job->user = std::string(user);
    job->cwd = std::string(cwd);
    job->command = std::string(command);
    job->kind = options.kind;
    job->argv = std::move(argv);
    job->started = detail::now();
    std::vector<std::shared_ptr<Job>> removed;
    {
        std::lock_guard lock(mutex_);
        if (closed_) return std::unexpected(Error{"unavailable", "The server is stopping.", 503});
        if (running_locked(user) >= kMaxJobsPerUser)
            return std::unexpected(Error{"limit", std::format("At most {} commands can run at once. Stop one first.", kMaxJobsPerUser), 429});
        jobs_.emplace(job->id, job);
        // The thread holds its own reference; the runner joins it on stop/shutdown/trim (never detached).
        job->thread = std::jthread([raw = job.get(), timeout = options.timeout, max = options.max_bytes,
                                    done = std::move(options.on_done)](std::stop_token st) { run_job(st, raw, timeout, max, done); });
        removed = trim(user);
    }
    for (const auto& j : removed) join_job(*j);
    return job->id;
}

std::size_t Runner::running_locked(std::string_view user) const {
    std::size_t n = 0;
    for (const auto& [id, j] : jobs_) {
        if (j->user != user) continue;
        std::lock_guard lock(j->mutex);
        if (!j->done) ++n;
    }
    return n;
}

std::size_t Runner::running(std::string_view user) const {
    std::lock_guard lock(mutex_);
    return running_locked(user);
}

std::optional<Json> Runner::view(std::string_view user, std::string_view job_id, std::int64_t offset) const {
    std::shared_ptr<Job> job;
    {
        std::lock_guard lock(mutex_);
        auto it = jobs_.find(job_id);
        if (it == jobs_.end() || it->second->user != user) return std::nullopt;
        job = it->second;
    }
    return job->view(offset);
}

std::optional<std::string> Runner::output(std::string_view user, std::string_view job_id) const {
    std::shared_ptr<Job> job;
    {
        std::lock_guard lock(mutex_);
        auto it = jobs_.find(job_id);
        if (it == jobs_.end() || it->second->user != user) return std::nullopt;
        job = it->second;
    }
    std::lock_guard lock(job->mutex);
    return job->out;
}

Json Runner::list(std::string_view user) const {
    std::vector<std::shared_ptr<Job>> mine;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [id, j] : jobs_)
            if (j->user == user) mine.push_back(j);
    }
    std::ranges::sort(mine, std::greater<>{}, [](const std::shared_ptr<Job>& j) { return j->started; });
    Json out = Json::array();
    for (const auto& j : mine) {
        Json v = j->view(INT64_MAX);
        v.erase("out");
        out.push_back(std::move(v));
    }
    return out;
}

bool Runner::stop(std::string_view user, std::string_view job_id) {
    std::shared_ptr<Job> job;
    {
        std::lock_guard lock(mutex_);
        auto it = jobs_.find(job_id);
        if (it == jobs_.end() || it->second->user != user) return false;
        job = it->second;
    }
    job->thread.request_stop();
    return true;
}

void Runner::stop_user(std::string_view user) {
    std::vector<std::shared_ptr<Job>> mine;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [id, j] : jobs_)
            if (j->user == user) mine.push_back(j);
    }
    for (const auto& j : mine) j->thread.request_stop();
    for (const auto& j : mine) join_job(*j);
}

void Runner::shutdown() {
    std::map<std::string, std::shared_ptr<Job>, std::less<>> all;
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
        all = jobs_;
    }
    for (const auto& [id, j] : all) j->thread.request_stop();
    for (const auto& [id, j] : all) join_job(*j);
}

}   // namespace astrala::feat_workspace
