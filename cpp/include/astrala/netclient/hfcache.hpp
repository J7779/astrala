// The Hugging Face cache layout that Python's huggingface_hub reads and writes (port of the parts of
// hf_hub_download, try_to_load_from_cache and scan_cache_dir that astrala/hub.py uses):
//
//   <root>/models--org--name/blobs/<etag>                      file content, named by ETag (SHA-256 for LFS files)
//   <root>/models--org--name/blobs/<etag>.incomplete           partial download (resumable)
//   <root>/models--org--name/snapshots/<commit>/<path>         relative symlink to ../../blobs/<etag>
//   <root>/models--org--name/refs/<revision>                   the commit a branch or tag pointed to
//   <root>/.locks/models--org--name/<etag>.lock                flock taken while a blob is downloaded
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/download.hpp"

namespace astrala::netclient {

inline constexpr std::string_view kHfEndpoint = "https://huggingface.co";
inline constexpr std::size_t kMaxRepoIdPart = 96;    // huggingface_hub.validate_repo_id
inline constexpr std::size_t kMaxRevision = 256;
inline constexpr int kMaxHubRelativeRedirects = 5;

enum class RepoType : std::uint8_t { model, dataset, space };

// "models--org--name" for ("org/name", model). Validates the id like huggingface_hub.validate_repo_id
// (one optional namespace, [A-Za-z0-9_.-], no "--" or "..", no leading/trailing '-' or '.'). Error "invalid".
[[nodiscard]] Result<std::string> repo_folder_name(std::string_view repo_id, RepoType type = RepoType::model);

// True for a full 40-character lower-case hex commit id.
[[nodiscard]] bool is_commit_hash(std::string_view s) noexcept;

struct HfFileRequest {
    std::string repo_id;
    std::string filename;               // relative path inside the repository, '/' separated
    std::string revision = "main";      // branch, tag or commit
    RepoType type = RepoType::model;
    std::string endpoint = std::string(kHfEndpoint);
    std::string token;                  // HF token: sent as Bearer to the endpoint's origin only; wiped after use
    std::function<void(const DownloadProgress&)> on_progress;
    int max_attempts = 5;
    Stall stall{1024, std::chrono::milliseconds(20'000)};
    std::chrono::milliseconds backoff_initial{500};
    std::function<Status(const std::filesystem::path&, std::uint64_t)> check_free_space;   // default statvfs
};

struct HfFileResult {
    std::filesystem::path pointer;   // snapshots/<commit>/<filename>
    std::filesystem::path blob;      // blobs/<etag>
    std::string commit, etag;
    std::uint64_t size = 0;
    bool downloaded = false;         // false: already in the cache
    std::uint64_t resumed_bytes = 0;
};

struct CachedFile {
    std::string name;                // path relative to the snapshot, '/' separated
    std::filesystem::path file_path; // the pointer (symlink) in the snapshot
    std::filesystem::path blob_path; // the first symlink hop (as huggingface_hub reports it); size from the final target
    std::uint64_t size_on_disk = 0;
    double blob_last_modified = 0;
};

struct CachedRevision {
    std::string commit;
    std::filesystem::path snapshot_path;
    std::vector<CachedFile> files;
    std::vector<std::string> refs;   // sorted
    std::uint64_t size_on_disk = 0;  // unique blobs of this revision
    double last_modified = 0;        // newest blob mtime (snapshot folder mtime when empty)
};

struct CachedRepo {
    std::string repo_id;
    RepoType type = RepoType::model;
    std::filesystem::path repo_path;
    std::vector<CachedRevision> revisions;   // sorted by commit
    std::uint64_t size_on_disk = 0;          // unique blobs referenced by any revision
    std::size_t nb_files = 0;                // unique blobs
    std::vector<std::filesystem::path> incomplete;   // blobs/*.incomplete
    std::uint64_t incomplete_bytes = 0;
};

struct CacheScan {
    std::vector<CachedRepo> repos;           // sorted by folder name
    std::vector<std::string> warnings;       // folders and files that were skipped, and why
};

class HfCache {
public:
    explicit HfCache(std::filesystem::path root) : root_(std::move(root)) {}

    // hf_hub_download into this cache: HEAD .../resolve/<revision>/<filename> (relative redirects followed), then
    // the blob from the location the Hub names (resumable, SHA-256 checked when the ETag is one), symlink, ref.
    // Errors: "invalid", "not_found", "http", plus download_file's.
    [[nodiscard]] Result<HfFileResult> download(const Client& client, HfFileRequest request, std::stop_token stop = {}) const;

    // try_to_load_from_cache: the snapshot path of a cached file, or nullopt.
    [[nodiscard]] std::optional<std::filesystem::path> try_to_load(std::string_view repo_id, std::string_view filename,
                                                                   std::string_view revision = "main",
                                                                   RepoType type = RepoType::model) const;

    // scan_cache_dir, read-only: never creates, modifies or deletes anything. Error "not_found" if root is missing.
    [[nodiscard]] Result<CacheScan> scan() const;

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

private:
    std::filesystem::path root_;
};

}   // namespace astrala::netclient
