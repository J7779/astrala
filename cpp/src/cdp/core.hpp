// astrala::cdp internal: the connection to one browser process (pipe, reader thread, worker pool, targets).
#pragma once

#include <sys/types.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "astrala/cdp/browser.hpp"

namespace astrala::cdp {

// What one page (tab) session has seen. Guarded by Core::m.
struct PageState {
    std::string session_id, target_id, main_frame_id, url;
    std::map<std::string, std::set<std::string>> lifecycle;   // loaderId -> lifecycle event names
    std::deque<std::string> loader_order;                     // bounded history of loaderIds
    std::string current_loader;
    std::deque<ConsoleMessage> console;
    std::deque<NetworkEntry> network;
    std::uint64_t network_base = 0;                           // sequence number of network.front()
    std::unordered_map<std::string, std::uint64_t> request_seq;
    bool claimed = false, closed = false, crashed = false;
};

struct Core : std::enable_shared_from_this<Core> {
    LaunchOptions opts;
    std::filesystem::path folder, executable;
    std::string version;
    pid_t pid = -1, pgid = -1;

    int wfd = -1, rfd = -1;
    std::mutex write_m;               // one writer at a time on wfd

    // Everything below is guarded by m; cv is notified on every change (replies, page events, death).
    mutable std::mutex m;
    std::condition_variable cv;
    std::int64_t next_id = 0;
    struct Slot {
        bool ready = false;
        std::optional<Error> error;
        Json value;
    };
    std::unordered_map<std::int64_t, Slot> pending;   // waited-for replies
    bool dead = false, closing = false, closed = false;
    std::string reason;
    std::unordered_map<std::string, std::shared_ptr<PageState>> pages;       // by session id
    std::unordered_map<std::string, std::string> expected;                   // targetId -> sessionId ("" = not yet)
    std::unordered_map<std::string, std::string> orphans;                    // unclaimed page targets while creating
    int creating = 0;
    std::unordered_map<std::string, std::string> child_sessions;             // sessionId -> target type
    std::unordered_set<std::string> popup_sessions;                           // refused tabs (all requests fail)
    PageEvents events;
    bool reaped = false;
    bool close_result = false;

    // Worker pool. Guarded by qm.
    std::mutex qm;
    std::condition_variable_any qcv;
    std::deque<std::function<void(std::stop_token)>> queue;

    std::stop_source stop;
    std::vector<std::jthread> workers;
    std::jthread reader;

    ~Core();

    // Sends a command and waits for its reply. Errors: "closed", "timeout", "cdp" (the browser's error text).
    [[nodiscard]] Result<Json> send(std::string_view method, Json params, const std::string& session,
                                    std::chrono::milliseconds timeout, std::stop_token stop = {});
    // Sends a command whose reply is not waited for.
    void post(std::string_view method, Json params, const std::string& session);
    // Queues work for the pool; false when the queue is full or stopping.
    bool enqueue(std::function<void(std::stop_token)> fn);

    void start_threads();
    void read_loop(std::stop_token st);
    void worker_loop(std::stop_token st);
    void dispatch(Incoming in);
    void mark_dead(std::string why);
    void setup_target(std::string session, Json info, bool waiting, std::stop_token st);
    void handle_paused(std::string session, Json params, std::stop_token st);
    void refuse_popup(const std::string& session, const std::string& target, bool waiting, std::stop_token st);
    [[nodiscard]] bool write_frame(const std::string& frame);
    bool shutdown() noexcept;
};

[[nodiscard]] std::string clip_text(std::string_view s, std::size_t max);
// A one-element JSON array (Json::push_back returns the element, not the array).
[[nodiscard]] inline Json array_of(Json v) {
    Json a = Json::array();
    a.push_back(std::move(v));
    return a;
}

}   // namespace astrala::cdp
