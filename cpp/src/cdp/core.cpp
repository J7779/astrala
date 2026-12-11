// astrala::cdp — browser process, pipe connection, targets and request interception.
// Python reference: astrala/browser_tool.py _launch / render (Playwright: launch, new_context with proxy 127.0.0.1:9,
// accept_downloads=False, service_workers="block", route("**/*"), route_web_socket), cpp/helpers/browser.py.
#include "core.hpp"
#if !ASTRALA_WINDOWS
#include "os.hpp"
#endif

#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <format>
#include <system_error>

#include "astrala/base/encoding.hpp"

#if !ASTRALA_WINDOWS
extern char** environ;
#endif

namespace astrala::cdp {
namespace {

namespace fs = std::filesystem;
using clock = std::chrono::steady_clock;

[[maybe_unused]] constexpr std::size_t kReadChunk = 256 * 1024;
[[maybe_unused]] constexpr std::chrono::milliseconds kWriteTimeout{10'000};
constexpr std::chrono::milliseconds kSetupTimeout{10'000};
constexpr std::size_t kMaxLifecycleLoaders = 64;
[[maybe_unused]] constexpr std::size_t kMaxPids = 4096;

#if !ASTRALA_WINDOWS
int move_high(int fd) {   // keeps our pipe ends away from 0..9 so the child's dup2 to 3/4 cannot collide
    const int high = ::fcntl(fd, F_DUPFD_CLOEXEC, 10);
    ::close(fd);
    return high;
}

void descendants(pid_t root, std::vector<pid_t>& out) {
    const auto kids = os::child_pids(root, kMaxPids);
    for (pid_t k : kids) {
        if (k <= 0 || std::ranges::find(out, k) != out.end() || out.size() >= kMaxPids) continue;
        out.push_back(k);
        descendants(k, out);
    }
}
#endif

Json header_list(const std::vector<std::pair<std::string, std::string>>& h) {
    Json arr = Json::array();
    for (const auto& [k, v] : h) arr.push_back(Json::object({{"name", k}, {"value", v}}));
    return arr;
}

}   // namespace

std::string clip_text(std::string_view s, std::size_t max) {
    if (s.size() <= max) return std::string(s);
    std::size_t cut = max;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;   // never split a code point
    return std::string(s.substr(0, cut));
}

// ------------------------------------------------------------------------------------------------ connection
bool Core::write_frame(const std::string& frame) {
#if ASTRALA_WINDOWS
    (void)frame;
    return false;   // no browser is ever launched on Windows (Browser::launch)
#else
    std::lock_guard lk(write_m);
    std::string_view rest(frame.data(), frame.size() + 1);   // includes the terminating NUL of std::string
    const auto deadline = clock::now() + kWriteTimeout;
    while (!rest.empty()) {
        const ssize_t n = ::write(wfd, rest.data(), rest.size());
        if (n > 0) {
            rest.remove_prefix(static_cast<std::size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
            if (left <= 0) return false;
            pollfd p{wfd, POLLOUT, 0};
            (void)::poll(&p, 1, static_cast<int>(std::min<long long>(left, 200)));
            continue;
        }
        return false;
    }
    return true;
#endif
}

Result<Json> Core::send(std::string_view method, Json params, const std::string& session,
                        std::chrono::milliseconds timeout, std::stop_token st) {
    std::int64_t id = 0;
    {
        std::lock_guard lk(m);
        if (dead) return fail("closed", reason.empty() ? "The browser is closed." : reason, 503);
        id = ++next_id;
        pending.emplace(id, Slot{});
    }
    Json msg = Json::object({{"id", id}, {"method", std::string(method)}, {"params", std::move(params)}});
    if (!session.empty()) msg.set("sessionId", session);
    std::string frame = msg.dump();
    if (frame.size() > kMaxOutgoingBytes) {
        std::lock_guard lk(m);
        pending.erase(id);
        return fail("too_large", std::format("The command {} is too large.", method));
    }
    if (!write_frame(frame)) {
        mark_dead("The browser stopped reading its commands.");
        std::lock_guard lk(m);
        pending.erase(id);
        return fail("closed", "The browser stopped reading its commands.", 503);
    }
    const auto deadline = clock::now() + timeout;
    std::unique_lock lk(m);
    for (;;) {
        auto it = pending.find(id);
        if (it != pending.end() && it->second.ready) {
            Slot slot = std::move(it->second);
            pending.erase(it);
            if (slot.error) return std::unexpected(*slot.error);
            return std::move(slot.value);
        }
        if (dead) {
            pending.erase(id);
            return fail("closed", reason.empty() ? "The browser is closed." : reason, 503);
        }
        if (st.stop_requested() || stop.get_token().stop_requested()) {
            pending.erase(id);
            return fail("cancelled", "cancelled");
        }
        if (clock::now() >= deadline) {
            pending.erase(id);
            return fail("timeout",
                        std::format("The browser did not answer {} within {} ms.", method, timeout.count()), 504);
        }
        cv.wait_until(lk, std::min(deadline, clock::now() + std::chrono::milliseconds(100)));
    }
}

void Core::post(std::string_view method, Json params, const std::string& session) {
    std::int64_t id = 0;
    {
        std::lock_guard lk(m);
        if (dead) return;
        id = ++next_id;   // not in `pending`: the reply is dropped
    }
    Json msg = Json::object({{"id", id}, {"method", std::string(method)}, {"params", std::move(params)}});
    if (!session.empty()) msg.set("sessionId", session);
    std::string frame = msg.dump();
    if (frame.size() > kMaxOutgoingBytes) return;
    if (!write_frame(frame)) mark_dead("The browser stopped reading its commands.");
}

bool Core::enqueue(std::function<void(std::stop_token)> fn) {
    {
        std::lock_guard lk(qm);
        if (stop.stop_requested() || queue.size() >= kMaxPausedQueue) return false;
        queue.push_back(std::move(fn));
    }
    qcv.notify_one();
    return true;
}

void Core::mark_dead(std::string why) {
    {
        std::lock_guard lk(m);
        if (!dead) {
            dead = true;
            reason = closing ? "The browser is closed." : std::move(why);
            for (auto& [sid, p] : pages) p->closed = true;
        }
    }
    cv.notify_all();
    stop.request_stop();
    qcv.notify_all();
}

void Core::start_threads() {
    reader = std::jthread([this](std::stop_token st) { read_loop(st); });
    for (std::size_t i = 0; i < kWorkers; ++i) {
        workers.emplace_back([this](std::stop_token st) { worker_loop(st); });
    }
}

void Core::read_loop(std::stop_token st) {
#if ASTRALA_WINDOWS
    (void)st;
    mark_dead("The browser closed unexpectedly.");
#else
    FrameSplitter split;
    std::string buf(kReadChunk, '\0');
    while (!st.stop_requested()) {
        pollfd p{rfd, POLLIN, 0};
        const int pr = ::poll(&p, 1, 200);
        if (pr < 0 && errno != EINTR) {
            mark_dead("The browser closed unexpectedly.");
            return;
        }
        if (pr <= 0) continue;
        const ssize_t n = ::read(rfd, buf.data(), buf.size());
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) {
            mark_dead("The browser closed unexpectedly.");
            return;
        }
        auto frames = split.feed(std::string_view(buf.data(), static_cast<std::size_t>(n)));
        if (!frames) {
            mark_dead("The browser sent a message that is too large.");
            if (pid > 0) ::kill(pid, SIGKILL);
            return;
        }
        for (auto& f : *frames) {
            Incoming in = parse_incoming(f);
            if (in.kind == Incoming::Kind::invalid) continue;   // ignored, never trusted
            dispatch(std::move(in));
        }
    }
#endif
}

void Core::worker_loop(std::stop_token st) {
    for (;;) {
        std::function<void(std::stop_token)> fn;
        {
            std::unique_lock lk(qm);
            qcv.wait(lk, st, [&] { return !queue.empty() || stop.stop_requested(); });
            if (queue.empty()) return;   // stopping, nothing left
            fn = std::move(queue.front());
            queue.pop_front();
        }
        fn(stop.get_token());
    }
}

// ------------------------------------------------------------------------------------------------ events
void Core::dispatch(Incoming in) {
    if (in.kind == Incoming::Kind::reply) {
        {
            std::lock_guard lk(m);
            auto it = pending.find(in.id);
            if (it == pending.end()) return;
            it->second.ready = true;
            if (in.error) it->second.error = *in.error;
            else it->second.value = std::move(in.params);
        }
        cv.notify_all();
        return;
    }
    const std::string& me = in.method;
    const Json& p = in.params;
    if (me == "Target.attachedToTarget") {
        std::string sid(p["sessionId"].string_or(""));
        if (sid.empty()) return;
        const bool waiting = p["waitingForDebugger"].bool_or(false);
        Json info = p["targetInfo"];
        auto self = shared_from_this();
        if (!enqueue([self, sid, info = std::move(info), waiting](std::stop_token st) mutable {
                self->setup_target(std::move(sid), std::move(info), waiting, st);
            })) {
            post("Target.detachFromTarget", Json::object({{"sessionId", sid}}), "");
        }
        return;
    }
    if (me == "Target.detachedFromTarget") {
        const std::string sid(p["sessionId"].string_or(""));
        {
            std::lock_guard lk(m);
            child_sessions.erase(sid);
            popup_sessions.erase(sid);
            if (auto it = pages.find(sid); it != pages.end()) {
                it->second->closed = true;
                pages.erase(it);
            }
        }
        cv.notify_all();
        return;
    }
    if (me == "Fetch.requestPaused") {
        auto self = shared_from_this();
        std::string sid = in.session_id;
        Json params = p;
        const std::string rid(p["requestId"].string_or(""));
        if (!enqueue([self, sid = std::move(sid), params = std::move(params)](std::stop_token st) mutable {
                self->handle_paused(std::move(sid), std::move(params), st);
            })) {
            post("Fetch.failRequest", Json::object({{"requestId", rid}, {"errorReason", "BlockedByClient"}}),
                 in.session_id);
        }
        return;
    }
    if (me == "Browser.downloadWillBegin") {
        std::lock_guard lk(m);
        ++events.downloads_refused;
        return;
    }
    if (me == "Page.javascriptDialogOpening") {
        {
            std::lock_guard lk(m);
            ++events.dialogs_dismissed;
        }
        post("Page.handleJavaScriptDialog", Json::object({{"accept", false}}), in.session_id);
        return;
    }
    std::unique_lock lk(m);
    auto pit = pages.find(in.session_id);
    if (pit == pages.end()) return;
    PageState& pg = *pit->second;
    if (me == "Page.lifecycleEvent") {
        if (p["frameId"].str() != pg.main_frame_id && !pg.main_frame_id.empty()) return;
        const std::string loader = p["loaderId"].str();
        const std::string name = p["name"].str();
        if (!pg.lifecycle.contains(loader)) {
            pg.loader_order.push_back(loader);
            if (pg.loader_order.size() > kMaxLifecycleLoaders) {
                pg.lifecycle.erase(pg.loader_order.front());
                pg.loader_order.pop_front();
            }
        }
        if (pg.lifecycle[loader].size() < 32) pg.lifecycle[loader].insert(name);
        if (name == "init") pg.current_loader = loader;
    } else if (me == "Page.frameNavigated") {
        const Json& f = p["frame"];
        if (!f.contains("parentId")) {
            pg.main_frame_id = f["id"].str();
            pg.url = clip_text(f["url"].str(), 64 * 1024);
        }
    } else if (me == "Page.navigatedWithinDocument") {
        if (p["frameId"].str() == pg.main_frame_id) pg.url = clip_text(p["url"].str(), 64 * 1024);
    } else if (me == "Inspector.targetCrashed") {
        pg.crashed = true;
    } else if (me == "Runtime.consoleAPICalled" || me == "Runtime.exceptionThrown" || me == "Log.entryAdded") {
        ConsoleMessage c;
        if (me == "Runtime.consoleAPICalled") {
            c.level = clip_text(p["type"].str(), 32);
            std::string text;
            for (const Json& a : p["args"].items()) {
                if (!text.empty()) text += ' ';
                if (a.contains("value")) text += a["value"].is_string() ? a["value"].str() : a["value"].dump();
                else text += a["description"].string_or(a["type"].string_or(""));
                if (text.size() > kMaxConsoleText) break;
            }
            c.text = clip_text(text, kMaxConsoleText);
        } else if (me == "Runtime.exceptionThrown") {
            const Json& d = p["exceptionDetails"];
            c.level = "exception";
            c.text = clip_text(d["exception"]["description"].string_or(d["text"].string_or("")), kMaxConsoleText);
            c.url = clip_text(d["url"].str(), kMaxUrlInRecords);
        } else {
            const Json& e = p["entry"];
            c.level = clip_text(e["level"].str(), 32);
            c.text = clip_text(e["text"].str(), kMaxConsoleText);
            c.url = clip_text(e["url"].str(), kMaxUrlInRecords);
        }
        pg.console.push_back(std::move(c));
        if (pg.console.size() > kMaxConsoleEntries) pg.console.pop_front();
    } else if (me == "Network.requestWillBeSent") {
        NetworkEntry e;
        e.url = clip_text(p["request"]["url"].str(), kMaxUrlInRecords);
        e.method = clip_text(p["request"]["method"].str(), 16);
        e.resource_type = clip_text(p["type"].str(), 32);
        const std::string rid = clip_text(p["requestId"].str(), 128);
        if (const auto it = pg.request_seq.find(rid);
            it != pg.request_seq.end() && p.contains("redirectResponse") && it->second >= pg.network_base) {
            NetworkEntry& prev = pg.network[it->second - pg.network_base];
            prev.status = static_cast<int>(p["redirectResponse"]["status"].int_or(0));
            prev.finished = true;
        }
        pg.network.push_back(std::move(e));
        pg.request_seq[rid] = pg.network_base + pg.network.size() - 1;
        if (pg.network.size() > kMaxNetworkEntries) {
            pg.network.pop_front();
            ++pg.network_base;
        }
        if (pg.request_seq.size() > 4 * kMaxNetworkEntries) {
            std::erase_if(pg.request_seq, [&](const auto& kv) { return kv.second < pg.network_base; });
        }
    } else if (me == "Network.responseReceived" || me == "Network.loadingFinished" || me == "Network.loadingFailed") {
        const auto it = pg.request_seq.find(p["requestId"].str());
        if (it == pg.request_seq.end() || it->second < pg.network_base) return;
        NetworkEntry& e = pg.network[it->second - pg.network_base];
        if (me == "Network.responseReceived") e.status = static_cast<int>(p["response"]["status"].int_or(0));
        else if (me == "Network.loadingFinished") e.finished = true;
        else {
            e.failed = true;
            e.finished = true;
            e.error = clip_text(p["errorText"].str(), 200);
        }
    } else {
        return;
    }
    lk.unlock();
    cv.notify_all();
}

// A new target (tab, frame, worker): ours are claimed by new_page(); other tabs (popups) are closed before they run;
// frames and workers get the interceptor before they run, or are closed.
void Core::setup_target(std::string sid, Json info, bool waiting, std::stop_token st) {
    const std::string type = info["type"].str();
    const std::string target = info["targetId"].str();
    if (type == "page") {
        bool claimed = false;
        {
            std::lock_guard lk(m);
            auto ps = std::make_shared<PageState>();
            ps->session_id = sid;
            ps->target_id = target;
            pages[sid] = ps;
            if (auto it = expected.find(target); it != expected.end()) {
                it->second = sid;
                claimed = true;
            } else if (creating > 0 && info["openerId"].string_or("").empty() && orphans.size() < kMaxTargets) {
                orphans[target] = sid;   // may be the tab new_page() is creating; decided when it knows its id
                claimed = true;
            } else {
                ++events.popups_closed;
                pages.erase(sid);
            }
        }
        cv.notify_all();
        if (!claimed) refuse_popup(sid, target, waiting, st);
        return;
    }
    bool too_many = false;
    {
        std::lock_guard lk(m);
        too_many = child_sessions.size() >= kMaxTargets;
        if (too_many) ++events.targets_refused;
        else child_sessions[sid] = type;
    }
    if (too_many) {   // never posted under `m` (post takes it)
        post("Target.closeTarget", Json::object({{"targetId", target}}), "");
        return;
    }
    if (opts.interceptor) {
        auto r = send("Fetch.enable", Json::object({{"patterns", array_of(Json::object({{"urlPattern", "*"}}))}}),
                      sid, kSetupTimeout, st);
        if (!r) {
            {
                std::lock_guard lk(m);
                ++events.targets_refused;
            }
            post("Target.closeTarget", Json::object({{"targetId", target}}), "");
            post("Target.detachFromTarget", Json::object({{"sessionId", sid}}), "");
            return;
        }
    }
    (void)send("Target.setAutoAttach",
               Json::object({{"autoAttach", true}, {"waitForDebuggerOnStart", true}, {"flatten", true}}), sid,
               kSetupTimeout, st);
    if (waiting) post("Runtime.runIfWaitingForDebugger", Json::object(), sid);
}

// A tab nobody asked for (window.open, target=_blank): its requests are refused, it is let go (a paused popup
// would block a same-process opener) and closed.
void Core::refuse_popup(const std::string& sid, const std::string& target, bool waiting, std::stop_token st) {
    {
        std::lock_guard lk(m);
        popup_sessions.insert(sid);
    }
    auto r = send("Fetch.enable", Json::object({{"patterns", array_of(Json::object({{"urlPattern", "*"}}))}}), sid,
                  kSetupTimeout, st);
    if (r && waiting) post("Runtime.runIfWaitingForDebugger", Json::object(), sid);
    post("Target.closeTarget", Json::object({{"targetId", target}}), "");
}

void Core::handle_paused(std::string sid, Json p, std::stop_token st) {
    const std::string rid(p["requestId"].string_or(""));
    bool popup = false;
    {
        std::lock_guard lk(m);
        popup = popup_sessions.contains(sid);
    }
    if (popup) {   // a tab nobody asked for: nothing it asks for loads
        post("Fetch.failRequest", Json::object({{"requestId", rid}, {"errorReason", "BlockedByClient"}}), sid);
        return;
    }
    PausedRequest req;
    req.url = p["request"]["url"].str();
    req.method = p["request"]["method"].str();
    for (const auto& [k, v] : p["request"]["headers"].members()) {
        if (req.headers.size() >= 128) break;
        req.headers.emplace_back(k, v.is_string() ? v.str() : v.dump());
    }
    if (const Json* entries = p["request"].find("postDataEntries"); entries && entries->is_array()) {
        for (const Json& e : entries->items()) {
            if (auto b = encoding::base64_decode(e["bytes"].str())) req.post_data += *b;
        }
    } else {
        req.post_data = p["request"]["postData"].str();
    }
    req.resource_type = p["resourceType"].str();
    {
        std::lock_guard lk(m);
        if (auto it = pages.find(sid); it != pages.end()) {
            req.target_type = "page";
            req.navigation = req.resource_type == "Document" &&
                             (p["frameId"].str() == it->second->main_frame_id || it->second->main_frame_id.empty());
        } else if (auto c = child_sessions.find(sid); c != child_sessions.end()) {
            req.target_type = c->second;
        }
    }
    Decision d = opts.interceptor ? opts.interceptor(req, st) : Decision::refuse();
    if (d.kind == Decision::Kind::proceed) {   // only schemes that never touch the network
        const std::string_view u(req.url);
        if (u.starts_with("data:") || u.starts_with("blob:") || u.starts_with("about:")) {
            post("Fetch.continueRequest", Json::object({{"requestId", rid}}), sid);
            return;
        }
    }
    if (d.kind == Decision::Kind::fulfill && d.status >= 100 && d.status <= 599 &&
        d.body.size() <= (kMaxOutgoingBytes / 4) * 3 - 4096) {
        Json params = Json::object({{"requestId", rid}, {"responseCode", d.status},
                                    {"responseHeaders", header_list(d.headers)}, {"body", encoding::base64_encode(d.body)}});
        post("Fetch.fulfillRequest", std::move(params), sid);
        return;
    }
    static constexpr std::array<std::string_view, 15> kReasons = {
        "Failed", "Aborted", "TimedOut", "AccessDenied", "ConnectionClosed", "ConnectionReset", "ConnectionRefused",
        "ConnectionAborted", "ConnectionFailed", "NameNotResolved", "InternetDisconnected", "AddressUnreachable",
        "BlockedByClient", "BlockedByResponse", "BlockedByClient"};
    std::string why = "BlockedByClient";
    if (std::ranges::find(kReasons, d.reason) != kReasons.end()) why = d.reason;
    post("Fetch.failRequest", Json::object({{"requestId", rid}, {"errorReason", why}}), sid);
}

// ------------------------------------------------------------------------------------------------ shutdown
bool Core::shutdown() noexcept {
    {
        std::lock_guard lk(m);
        if (closed) return close_result;
        closed = true;
        closing = true;
    }
#if ASTRALA_WINDOWS
    // No browser process exists on Windows (Browser::launch is unavailable there): stop the threads only.
    mark_dead("The browser is closed.");
    stop.request_stop();
    qcv.notify_all();
    if (reader.joinable()) {
        reader.request_stop();
        reader.join();
    }
    for (auto& w : workers) {
        w.request_stop();
        if (w.joinable()) w.join();
    }
    workers.clear();
    std::lock_guard lk(m);
    close_result = true;
    return close_result;
#else
    if (pid > 0) {
        bool alive = false;
        {
            std::lock_guard lk(m);
            alive = !dead;
        }
        if (alive) (void)send("Browser.close", Json::object(), "", std::chrono::milliseconds(1500));
        const auto deadline = clock::now() + kCloseGrace;
        int status = 0;
        while (!reaped && clock::now() < deadline) {
            const pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        // Whatever is left: every descendant and the whole group, then reap.
        std::vector<pid_t> kids;
        if (!reaped) descendants(pid, kids);
        for (pid_t g : os::group_pids(pgid, kMaxPids)) {
            if (std::ranges::find(kids, g) == kids.end()) kids.push_back(g);
        }
        if (pgid > 1) (void)::kill(-pgid, SIGKILL);
        for (pid_t k : kids) {
            if (k > 1 && k != ::getpid()) (void)::kill(k, SIGKILL);
        }
        if (!reaped) {
            if (::kill(pid, SIGKILL) == 0 || errno != ESRCH) {}
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            reaped = true;
        }
    }
    mark_dead("The browser is closed.");
    stop.request_stop();
    qcv.notify_all();
    if (reader.joinable()) {
        reader.request_stop();
        reader.join();
    }
    for (auto& w : workers) {
        w.request_stop();
        if (w.joinable()) w.join();
    }
    workers.clear();
    {
        std::lock_guard qlk(qm);
        queue.clear();   // queued tasks hold the Core: drop them so nothing outlives shutdown
    }
    {
        std::lock_guard wlk(write_m);   // no writer is inside write_frame when the descriptor goes
        if (wfd >= 0) ::close(wfd);
        wfd = -1;
    }
    if (rfd >= 0) ::close(rfd);
    rfd = -1;
    // Group members killed above disappear once launchd reaps them.
    bool none_left = true;
    if (pgid > 1) {
        const auto deadline = clock::now() + std::chrono::milliseconds(3000);
        for (;;) {
            none_left = os::group_pids(pgid, kMaxPids).empty();
            if (none_left || clock::now() >= deadline) break;
            (void)::kill(-pgid, SIGKILL);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    bool removed = true;
    if (!folder.empty()) {
        std::error_code ec;
        fs::remove_all(folder, ec);
        // A renderer that was still writing when killed can leave a file behind for a moment: retry briefly.
        for (int i = 0; i < 10 && fs::exists(folder, ec); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            fs::remove_all(folder, ec);
        }
        removed = !fs::exists(folder, ec);
    }
    std::lock_guard lk(m);
    close_result = removed && none_left;
    return close_result;
#endif
}

Core::~Core() { (void)shutdown(); }

// ------------------------------------------------------------------------------------------------ Browser
Browser::Browser(std::shared_ptr<Core> core) noexcept : core_(std::move(core)) {}
Browser::Browser(Browser&&) noexcept = default;
Browser& Browser::operator=(Browser&& o) noexcept {
    if (this != &o) {
        if (core_) (void)core_->shutdown();
        core_ = std::move(o.core_);
    }
    return *this;
}
Browser::~Browser() {
    if (core_) (void)core_->shutdown();
}

const std::string& Browser::version() const noexcept { return core_->version; }
const std::filesystem::path& Browser::executable() const noexcept { return core_->executable; }
pid_t Browser::pid() const noexcept { return core_->pid; }
pid_t Browser::pgid() const noexcept { return core_->pgid; }
const std::filesystem::path& Browser::folder() const noexcept { return core_->folder; }
bool Browser::alive() const noexcept {
    std::lock_guard lk(core_->m);
    return !core_->dead;
}
std::string Browser::end_reason() const {
    std::lock_guard lk(core_->m);
    return core_->dead ? core_->reason : std::string();
}
Result<Json> Browser::command(std::string_view method, Json params, std::chrono::milliseconds timeout) {
    return core_->send(method, std::move(params), "", timeout);
}
bool Browser::close() noexcept { return core_ ? core_->shutdown() : true; }

Result<Browser> Browser::launch(LaunchOptions o) {
#if ASTRALA_WINDOWS
    // Chromium takes its DevTools pipe on descriptors 3 and 4 (POSIX); the Windows launch (inherited pipe handles,
    // a job object) is not built yet: the browser tools report themselves unavailable, nothing is started.
    (void)o;
    return fail("unavailable", "The headless browser is not available on Windows yet.", 503);
#else
    if (o.width < 1 || o.width > kMaxViewport || o.height < 1 || o.height > kMaxViewport) {
        return fail("invalid", "The window size is out of range.");
    }
    for (const auto& a : o.extra_args) {
        if (refused_argument(a)) return fail("invalid", std::format("The browser argument {} is not allowed.", a));
    }
    for (std::string_view s : {std::string_view(o.user_agent), std::string_view(o.proxy_server)}) {
        if (s.size() > 512 || std::ranges::any_of(s, [](char c) { return static_cast<unsigned char>(c) < 0x20; })) {
            return fail("invalid", "The user agent or proxy is not valid.");
        }
    }
    fs::path exe = o.executable;
    if (exe.empty()) {
        auto found = find_browser(o.find);
        if (!found) return std::unexpected(found.error());
        exe = found->executable;
    } else if (!exe.is_absolute() || ::access(exe.c_str(), X_OK) != 0) {
        return fail("unavailable", std::format("No browser at {}.", exe.string()), 503);
    }
    fs::path root = o.temp_root;
    if (root.empty()) {
        const char* t = std::getenv("TMPDIR");
        root = t && *t == '/' ? fs::path(t) : fs::path("/tmp");
    }
    std::string templ = (root / "astrala-cdp-XXXXXX").string();
    if (::mkdtemp(templ.data()) == nullptr) {
        return fail("unavailable", std::format("Could not make a private folder under {}.", root.string()), 503);
    }
    auto core = std::make_shared<Core>();
    core->folder = templ;
    core->executable = exe;
    (void)::chmod(templ.c_str(), 0700);
    for (const char* sub : {"profile", "home", "tmp"}) {
        if (::mkdir((core->folder / sub).c_str(), 0700) != 0) {
            return fail("unavailable", "Could not make the browser's private folders.", 503);
        }
    }
    const fs::path profile = core->folder / "profile";

    std::array<int, 2> to_child{-1, -1}, from_child{-1, -1};
    if (::pipe(to_child.data()) != 0 || ::pipe(from_child.data()) != 0) {
        for (int fd : {to_child[0], to_child[1], from_child[0], from_child[1]}) {
            if (fd >= 0) ::close(fd);
        }
        return fail("unavailable", "Could not make the browser's pipes.", 503);
    }
    for (int* fd : {&to_child[0], &to_child[1], &from_child[0], &from_child[1]}) *fd = move_high(*fd);
    if (std::ranges::any_of(std::array{to_child[0], to_child[1], from_child[0], from_child[1]},
                            [](int fd) { return fd < 0; })) {
        for (int fd : {to_child[0], to_child[1], from_child[0], from_child[1]}) {
            if (fd >= 0) ::close(fd);
        }
        return fail("unavailable", "Could not make the browser's pipes.", 503);
    }
    core->wfd = to_child[1];
    core->rfd = from_child[0];
    (void)::fcntl(core->wfd, F_SETFL, ::fcntl(core->wfd, F_GETFL) | O_NONBLOCK);
    os::no_sigpipe(core->wfd);
    (void)::fcntl(core->rfd, F_SETFL, ::fcntl(core->rfd, F_GETFL) | O_NONBLOCK);

    std::vector<std::string> args{exe.string()};
    for (auto& a : launch_arguments(o, profile)) args.push_back(std::move(a));
    std::vector<std::string> env{"HOME=" + (core->folder / "home").string(),
                                 "TMPDIR=" + (core->folder / "tmp").string() + "/",
                                 "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "LANG=en_US.UTF-8"};
    std::vector<char*> argv, envp;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    for (auto& e : env) envp.push_back(e.data());
    envp.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    ::posix_spawn_file_actions_init(&fa);
    ::posix_spawnattr_init(&attr);
    const std::string log = o.log_path.empty() ? std::string("/dev/null") : o.log_path.string();
    ::posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    ::posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    ::posix_spawn_file_actions_adddup2(&fa, 1, 2);
    ::posix_spawn_file_actions_adddup2(&fa, to_child[0], 3);
    ::posix_spawn_file_actions_adddup2(&fa, from_child[1], 4);
    (void)os::close_above(&fa, 4);
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    ::posix_spawnattr_setsigmask(&attr, &none);
    ::posix_spawnattr_setsigdefault(&attr, &all);
    ::posix_spawnattr_setpgroup(&attr, 0);
    ::posix_spawnattr_setflags(&attr, os::spawn_flags(static_cast<short>(POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF |
                                                                     POSIX_SPAWN_SETSIGMASK)));
    pid_t child = -1;
    const int rc = ::posix_spawn(&child, exe.c_str(), &fa, &attr, argv.data(), envp.data());
    ::posix_spawn_file_actions_destroy(&fa);
    ::posix_spawnattr_destroy(&attr);
    ::close(to_child[0]);
    ::close(from_child[1]);
    if (rc != 0) {
        return fail("unavailable", std::format("The browser could not be started: {}.", std::strerror(rc)), 503);
    }
    core->pid = child;
    core->pgid = child;
    core->opts = std::move(o);
    core->start_threads();

    auto v = core->send("Browser.getVersion", Json::object(), "", core->opts.launch_timeout);
    if (!v) {
        const std::string why = v.error().message;
        (void)core->shutdown();
        return fail("unavailable", std::format("The browser did not start: {}", why), 503);
    }
    core->version = std::string((*v)["product"].string_or(""));
    auto dl = core->send("Browser.setDownloadBehavior", Json::object({{"behavior", "deny"}, {"eventsEnabled", true}}),
                         "", kSetupTimeout);
    auto aa = core->send("Target.setAutoAttach",
                         Json::object({{"autoAttach", true}, {"waitForDebuggerOnStart", true}, {"flatten", true}}), "",
                         kSetupTimeout);
    if (!dl || !aa) {
        const std::string why = !dl ? dl.error().message : aa.error().message;
        (void)core->shutdown();
        return fail("unavailable", std::format("The browser could not be set up: {}", why), 503);
    }
    return Browser(std::move(core));
#endif
}

}   // namespace astrala::cdp
