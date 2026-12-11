// Admin set-up downloads of the pinned audio and 3-D models (audiogen.AudioGen.start_setup, threed.download_weights)
// through the local-models package's verified downloader (feat_localmodels::DownloadManager): pinned 40-hex
// revisions only, size + SHA-256 / git blob id checked before a file enters the cache, gated repositories refused,
// redirects only to the Hub's hosts, the token never sent to the file host. The 3-D engine install (pip + git in
// Python) is not ported: see audio3d.md.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common.hpp"

namespace astrala::feat_localmodels {
class DownloadManager;
class HubClient;
struct LocalModels;
}   // namespace astrala::feat_localmodels

namespace astrala::feat_audio3d {

struct SetupRepo {
    std::string repo, revision;
    std::vector<std::string> only;   // exact paths; empty = every file that passes the snapshot filter
    bool main_ref_if_missing = false;
};
struct SetupPlan {
    std::string key;                  // model id, or "threed"
    std::vector<SetupRepo> repos;
    bool send_token = true;           // threed downloads pass token=False in Python
    std::string label;
    std::string done_detail;
    Json initial;                     // the state published while running ({"state": "running", ...})
};

// snapshot_download's allow/ignore patterns of audiogen.start_setup plus modelsafety::downloadable.
[[nodiscard]] bool audio_snapshot_file(std::string_view path) noexcept;

class Setups {
public:
    explicit Setups(app::Services& svc);
    Setups(const Setups&) = delete;
    Setups& operator=(const Setups&) = delete;
    ~Setups();
    // Starts the plan unless one with the same key runs (then its state is returned). "unavailable" (503) when the
    // local-models package is not part of the build.
    [[nodiscard]] Result<Json> start(SetupPlan plan);
    [[nodiscard]] std::optional<Json> state(std::string_view key) const;
    [[nodiscard]] bool running(std::string_view key) const;
    // Hub roots for find_snapshot: the HF cache and the library's download folder.
    [[nodiscard]] std::vector<stdfs::path> roots() const;
    void shutdown() noexcept;

private:
    void run(SetupPlan plan, std::stop_token stop);
    void update(std::string_view key, const Json& patch);
    [[nodiscard]] Result<std::shared_ptr<feat_localmodels::DownloadManager>> manager(bool send_token);

    app::Services& svc_;
    mutable std::mutex mu_;   // guards states_, managers_, threads_
    std::map<std::string, Json, std::less<>> states_;
    std::shared_ptr<feat_localmodels::DownloadManager> with_token_, without_token_;
    std::vector<std::jthread> threads_;
};

}   // namespace astrala::feat_audio3d
