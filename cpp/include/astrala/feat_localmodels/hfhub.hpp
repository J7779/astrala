// Hugging Face Hub client and download manager (port of astrala/hub.py HubClient, Job, DownloadManager, with
// huggingface_hub's hf_hub_download replaced by a hand-written client on netclient).
//
// Download rules (the owner's model-safety rule; each has a test that fails when the check is removed):
//  - only files modelsafety::downloadable() accepts (never pickle or code files);
//  - only pinned revisions: every file names a 40-hex commit; the Hub must answer for exactly that commit;
//  - nothing gated: a repository the Hub reports as gated is not downloaded;
//  - only the configured official hosts (HubConfig::allowed_hosts), redirects included, https:443 in production;
//  - every file is checked against the size and hash the Hub's tree lists (SHA-256 for LFS files, the git blob id
//    for small files) BEFORE it becomes visible: blobs are linked into snapshots/ (cache layout) or renamed into
//    the target folder (embeddings) only after the check; weights whose content is pickle/zip are refused;
//  - partial files are `blobs/<etag>.incomplete` (cache) or `.cache/huggingface/download/...` (embeddings),
//    which the library scan never lists.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::db { class Database; }

namespace astrala::feat_localmodels {

class Library;

// Hosts the Hub serves model files from (api, file resolution, LFS CDN, Xet bridge). Redirects to any other host are
// refused.
inline constexpr std::string_view kHubHosts[] = {
    "huggingface.co", "cdn-lfs.huggingface.co", "cdn-lfs-us-1.huggingface.co", "cdn-lfs-eu-1.huggingface.co",
    "cdn-lfs.hf.co", "cdn-lfs-us-1.hf.co", "cdn-lfs-eu-1.hf.co", "cas-bridge.xethub.hf.co", "transfer.xethub.hf.co",
    // Hugging Face moves its file servers between subdomains (us.aws.cdn.hf.co, 2026): any subdomain of its own two
    // domains. Safe to widen: the token only goes to the endpoint, and every file is checked against the SHA-256 the
    // pinned file list gives before it is kept.
    ".hf.co", ".huggingface.co"};
inline constexpr std::chrono::milliseconds kHubTimeout{15'000};        // httpx.AsyncClient(timeout=15)
inline constexpr std::chrono::milliseconds kSearchSizesBudget{6'000};  // asyncio.wait_for(..., 6)
inline constexpr std::size_t kSearchParallel = 8;                      // asyncio.Semaphore(8)
inline constexpr double kTreeCacheSeconds = 600;                       // _tree cache
inline constexpr std::size_t kTreeCacheMax = 400;                      // evict 100 oldest above this
inline constexpr std::size_t kMaxApiBody = 32u << 20;                  // one Hub API answer
inline constexpr std::size_t kMaxRemoteConfig = 2'000'000;             // config.json read for classify
inline constexpr std::size_t kMaxJobFiles = 4096;                      // files in one download job
inline constexpr std::size_t kMaxJobs = 256;                           // jobs kept in the list (finished ones dropped first)

struct HubConfig {
    std::string endpoint = "https://huggingface.co";
    // Built with Policy::public_only() + allowed_hosts + port 443 unless given (tests pass a loopback client).
    std::shared_ptr<const netclient::Client> client;
    std::vector<std::string> allowed_hosts{std::begin(kHubHosts), std::end(kHubHosts)};
    std::function<std::string()> token;                        // settings "hf_token" ("" = none)
    std::function<std::optional<std::uint64_t>()> memory_total; // sysinfo.system_memory()["total"]
};

// One file of a repository as the Hub's tree lists it.
struct TreeFile {
    std::string path;
    std::uint64_t size = 0;            // lfs.size or size
    std::string oid;                   // git blob id (sha1 hex)
    std::optional<std::string> sha256; // lfs.oid for LFS files
};

// What repo() learned besides its public JSON (kept for the download planner).
struct RepoInfo {
    Json json;                         // the /api/hub/repo answer (without "_sizes")
    std::map<std::string, std::uint64_t> sizes;   // "_sizes"
    std::string commit;                // the commit the listing is pinned to ("" when the Hub did not say)
    bool gated = false;
};

class HubClient {
public:
    HubClient(HubConfig config, std::shared_ptr<Library> library);
    [[nodiscard]] const HubConfig& config() const noexcept { return config_; }
    [[nodiscard]] const netclient::Client& client() const noexcept { return *client_; }

    // /api/models/{repo}/tree/{revision}?recursive=1 (files only); cached 10 minutes per (repo, revision).
    [[nodiscard]] Result<std::vector<TreeFile>> tree(std::string_view repo, std::string_view revision, std::stop_token stop = {});
    // /api/models/{repo}: the model info object (error "not_found" for 404, "http" for others).
    [[nodiscard]] Result<Json> info(std::string_view repo, std::stop_token stop = {});
    // HubClient.search: {"results", "query", "type", "sort"}.
    [[nodiscard]] Result<Json> search(std::string_view q, std::string_view kind, std::string_view sort, std::int64_t limit,
                                      std::stop_token stop = {});
    // HubClient.repo: files, sizes, detected type and download choices; pinned to the commit the Hub reports.
    [[nodiscard]] Result<RepoInfo> repo(std::string_view repo, std::stop_token stop = {});
    [[nodiscard]] std::vector<netclient::Header> auth_headers() const;

private:
    HubConfig config_;
    std::shared_ptr<const netclient::Client> client_;
    std::shared_ptr<Library> library_;
    std::mutex mu_;   // guards trees_
    std::map<std::string, std::pair<double, std::vector<TreeFile>>, std::less<>> trees_;
};

// One file to download: path, expected size (for progress), the pinned commit.
struct DownloadFile {
    std::string path;
    std::uint64_t size = 0;
    std::string revision;              // 40-hex commit (required)
};

// The files /api/hub/download fetches from a repo: the listed ones of `wanted` (a JSON array of paths; empty or null =
// the default choice). GGUF chat models and diffusion GGUFs (image or video, listed as quants) take the recommended
// quant by default (chat models also their first vision projector) and only .gguf paths; every other kind takes its
// planned files. Pinned to the commit of the listing.
[[nodiscard]] std::vector<DownloadFile> plan_download(const RepoInfo& info, const Json& wanted);

// DownloadManager: background jobs (one thread each), progress, cancel / resume / dismiss.
class DownloadManager {
public:
    struct Options {
        std::filesystem::path embeddings_dir;    // <models>/embeddings
        db::Database* db = nullptr;              // the downloads table (optional)
        std::chrono::milliseconds backoff_initial{500};
        int max_attempts = 5;
    };
    DownloadManager(std::shared_ptr<HubClient> hub, std::shared_ptr<Library> library, Options options);
    ~DownloadManager();
    DownloadManager(const DownloadManager&) = delete;
    DownloadManager& operator=(const DownloadManager&) = delete;

    // Newest first, Job.public() each.
    [[nodiscard]] Json list() const;
    [[nodiscard]] bool active() const;
    [[nodiscard]] std::size_t active_count() const;
    // Starts (or returns the running job for the same repo and file set). `write_main_ref`: the files are the
    // commit `main` pointed to when the plan was made, so refs/main is written (as hf_hub_download does).
    // Error "invalid" for an empty or oversized list.
    [[nodiscard]] Result<Json> start(std::string_view repo, std::vector<DownloadFile> files, std::string_view kind,
                                     std::string_view label = {}, bool write_main_ref = false);
    // nullopt: no such job. A running or finished job is returned as is; a failed/cancelled one starts again.
    [[nodiscard]] std::optional<Json> resume(std::string_view job_id);
    [[nodiscard]] bool cancel(std::string_view job_id);
    void dismiss(std::string_view job_id, bool discard_partial);
    // Called (on the job's thread) with the job's public JSON when a job finishes with status "done".
    void on_done(std::function<void(const Json& job)> callback);
    // Stops every job and waits for the threads.
    void shutdown() noexcept;

    struct Job;   // private, defined in hfhub.cpp

private:
    void run(std::shared_ptr<Job> job, std::stop_token stop);
    [[nodiscard]] Status fetch_one(Job& job, const DownloadFile& file, std::uint64_t base_done, std::stop_token stop);
    [[nodiscard]] std::filesystem::path dest_for(std::string_view repo, std::string_view kind) const;

    std::shared_ptr<HubClient> hub_;
    std::shared_ptr<Library> library_;
    Options options_;
    mutable std::mutex mu_;   // guards jobs_, callbacks_ and every Job's mutable fields
    std::vector<std::shared_ptr<Job>> jobs_;   // insertion order
    std::vector<std::function<void(const Json&)>> callbacks_;
    std::vector<std::pair<std::shared_ptr<Job>, std::jthread>> threads_;   // one per started job; finished ones joined on start/shutdown
};

// SHA-1 of "blob <size>\0" + content (the git blob id the Hub's tree reports for small files).
[[nodiscard]] Result<std::string> git_blob_id(const std::filesystem::path& path);

}   // namespace astrala::feat_localmodels
