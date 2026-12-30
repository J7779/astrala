// Port of the huggingface_hub cache behaviour astrala/hub.py relies on: hf_hub_download (_hf_hub_download_to_cache_dir,
// get_hf_file_metadata, _normalize_etag, _create_symlink, _cache_commit_hash_for_specific_revision, the .locks
// folder), try_to_load_from_cache and scan_cache_dir (huggingface_hub 2.6 as installed in .venv), and hub.py's
// resumable patch (stable <etag>.incomplete, Range resume, SHA-256 check for LFS ETags).
#define __STDC_WANT_LIB_EXT1__ 1   // memset_s
#include <string.h>

#include "astrala/netclient/hfcache.hpp"

#include "fsops.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <thread>

namespace astrala::netclient {
namespace {

constexpr std::chrono::milliseconds kHeadTimeout{10'000};   // HF_HUB_ETAG_TIMEOUT
constexpr std::chrono::milliseconds kLockPoll{50};
constexpr std::size_t kMaxRefBytes = 256;
constexpr std::size_t kMaxNameBytes = 4096;

bool word(char c) noexcept { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

bool valid_part(std::string_view p) noexcept {
    if (p.empty() || p.size() > kMaxRepoIdPart) return false;
    if (!word(p.front()) || !word(p.back())) return false;
    return std::ranges::all_of(p, [](char c) { return word(c) || c == '-' || c == '.'; });
}

bool safe_token(std::string_view s, std::size_t max) noexcept {
    return !s.empty() && s.size() <= max &&
           std::ranges::all_of(s, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_' || c == '.'; }) &&
           s != "." && s != "..";
}

bool valid_revision(std::string_view r) noexcept {
    if (r.empty() || r.size() > kMaxRevision || r.front() == '/' || r.back() == '/') return false;
    std::size_t start = 0;
    while (start <= r.size()) {
        const auto end = std::min(r.find('/', start), r.size());
        if (!safe_token(r.substr(start, end - start), kMaxRevision)) return false;
        start = end + 1;
    }
    return true;
}

bool valid_filename(std::string_view f) noexcept {
    if (f.empty() || f.size() > kMaxNameBytes || f.front() == '/' || f.find('\\') != std::string_view::npos ||
        f.find('\0') != std::string_view::npos)
        return false;
    std::size_t start = 0;
    while (start <= f.size()) {
        const auto end = std::min(f.find('/', start), f.size());
        const auto part = f.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        start = end + 1;
    }
    return true;
}

std::string quote(std::string_view s, bool keep_slash) {   // Python urllib.parse.quote
    std::string out;
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) != 0 || c == '_' || c == '.' || c == '-' || c == '~' || (keep_slash && c == '/')) {
            out.push_back(c);
        } else {
            out += std::format("%{:02X}", u);
        }
    }
    return out;
}

std::string normalize_etag(std::string_view e) {   // huggingface_hub._normalize_etag: lstrip("W/") then strip('"')
    while (!e.empty() && (e.front() == 'W' || e.front() == '/')) e.remove_prefix(1);
    while (!e.empty() && e.front() == '"') e.remove_prefix(1);
    while (!e.empty() && e.back() == '"') e.remove_suffix(1);
    return std::string(e);
}

std::string_view type_prefix(RepoType t) noexcept {
    switch (t) {
        case RepoType::model: return "models";
        case RepoType::dataset: return "datasets";
        case RepoType::space: return "spaces";
    }
    return "models";
}

std::optional<std::string> read_small(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    std::string s(kMaxRefBytes, '\0');
    in.read(s.data(), static_cast<std::streamsize>(s.size()));
    s.resize(static_cast<std::size_t>(in.gcount()));
    return s;
}

void wipe(std::string& s) noexcept {
#if ASTRALA_WINDOWS
    if (!s.empty()) fsops::wipe(s.data(), s.size());
#elif ASTRALA_MACOS
    if (!s.empty()) memset_s(s.data(), s.size(), 0, s.size());
#else
    if (!s.empty()) explicit_bzero(s.data(), s.size());
#endif
    s.clear();
}

class LockFile {
public:
    LockFile() = default;
    LockFile(const LockFile&) = delete;
    LockFile& operator=(const LockFile&) = delete;
    ~LockFile() {
        if (fd_ >= 0) {
            fsops::unlock(fd_);
            (void)fsops::close_fd(fd_);
        }
    }
    Status acquire(const std::filesystem::path& p, const std::stop_token& stop) {
        fd_ = fsops::open_rw_nofollow(p);
        if (fd_ < 0) return fail("io", "The cache lock could not be opened.");
        for (int e = fsops::try_lock(fd_); e != 0; e = fsops::try_lock(fd_)) {
            if (e != EWOULDBLOCK) return fail("io", "The cache lock could not be taken.");
            if (stop.stop_requested()) return fail("cancelled", "The download was cancelled.", 499);
            std::this_thread::sleep_for(kLockPoll);
        }
        return {};
    }

private:
    int fd_ = -1;
};

Status write_ref(const std::filesystem::path& root, const std::filesystem::path& rel, const std::string& commit) {
    const auto path = root / rel;
    if (const auto cur = read_small(path); cur && *cur == commit) return {};
    if (auto ok = make_parent_dirs(root, rel); !ok) return ok;
    std::random_device rd;
    auto tmp = path;
    tmp += std::format(".{:08x}.tmp", rd());
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << commit;
        if (!out) return fail("io", "The cache ref could not be written.");
    }
    if (!fsops::rename_replace(tmp, path)) return fail("io", "The cache ref could not be written.");
    return {};
}

Status link_pointer(const std::filesystem::path& root, const std::filesystem::path& pointer_rel, std::string_view filename,
                    std::string_view etag) {
    if (auto ok = make_parent_dirs(root, pointer_rel); !ok) return ok;
    std::string target;
    const auto depth = static_cast<std::size_t>(std::ranges::count(filename, '/')) + 2;
    for (std::size_t i = 0; i < depth; ++i) target += "../";
    target += "blobs/" + std::string(etag);
    const auto pointer = root / pointer_rel;
    if (const auto st = fsops::stat_path(pointer, false)) {
        if (!st->link) return {};   // a real file is there (symlink-less cache): keep it
        std::error_code ec;
        if (std::filesystem::read_symlink(pointer, ec).generic_string() == target && !ec) return {};   // already right
        fsops::remove_file(pointer);
    }
#if ASTRALA_WINDOWS
    // A name whose file is being removed refuses a new file until its last handle closes.
    for (int i = 0; i < 25; ++i) {
        if (fsops::make_link(target, pointer) || errno == EEXIST) return {};
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return fail("io", "The snapshot link could not be created.");
#else
    if (!fsops::make_link(target, pointer) && errno != EEXIST) return fail("io", "The snapshot link could not be created.");
    return {};
#endif
}

}   // namespace

bool is_commit_hash(std::string_view s) noexcept {
    return s.size() == 40 && std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

Result<std::string> repo_folder_name(std::string_view repo_id, RepoType type) {
    if (std::ranges::count(repo_id, '/') > 1) return fail("invalid", "The repository id has more than one '/'.");
    const auto slash = repo_id.find('/');
    const bool ok = slash == std::string_view::npos ? valid_part(repo_id)
                                                    : valid_part(repo_id.substr(0, slash)) && valid_part(repo_id.substr(slash + 1));
    if (!ok || repo_id.find("--") != std::string_view::npos || repo_id.find("..") != std::string_view::npos ||
        repo_id.ends_with(".git"))
        return fail("invalid", "The repository id is not valid.");
    std::string out(type_prefix(type));
    out += "--";
    for (const char c : repo_id) {
        if (c == '/') {
            out += "--";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

Result<HfFileResult> HfCache::download(const Client& client, HfFileRequest req, std::stop_token stop) const {
    struct Wipe {
        std::string& s;
        ~Wipe() { wipe(s); }
    } wipe_token{req.token};
    auto folder = repo_folder_name(req.repo_id, req.type);
    if (!folder) return std::unexpected(folder.error());
    if (!valid_filename(req.filename)) return fail("invalid", "The file name is not a valid relative path.");
    if (!valid_revision(req.revision)) return fail("invalid", "The revision is not valid.");
    while (req.endpoint.ends_with('/')) req.endpoint.pop_back();
    const std::filesystem::path repo_rel(*folder);
    HfFileResult out;

    if (is_commit_hash(req.revision)) {
        const auto pointer = root_ / repo_rel / "snapshots" / req.revision / req.filename;
        if (std::filesystem::exists(pointer)) {
            out.pointer = pointer;
            out.commit = req.revision;
            return out;
        }
    }

    // Metadata: HEAD on the resolve URL; relative redirects are followed, absolute ones (the CDN) are not.
    const std::string type_path = req.type == RepoType::model ? "" : std::string(type_prefix(req.type)) + "/";
    std::string url = std::format("{}/{}{}/resolve/{}/{}", req.endpoint, type_path, req.repo_id, quote(req.revision, false),
                                  quote(req.filename, true));
    Request head;
    head.method = "HEAD";
    if (!req.token.empty()) head.headers.push_back({"Authorization", "Bearer " + req.token});
    struct WipeHeaders {
        std::vector<Header>& h;
        ~WipeHeaders() {
            for (auto& x : h) wipe(x.value);
        }
    } wipe_head{head.headers};
    Limits limits;
    limits.follow_redirects = false;
    limits.total_timeout = kHeadTimeout;
    Result<ResponseHead> meta = fail("io", "unreachable");
    for (int i = 0; i <= kMaxHubRelativeRedirects; ++i) {
        head.url = url;
        meta = client.stream(head, limits, StreamHandlers{}, stop);
        if (!meta) return std::unexpected(meta.error());
        const auto loc = meta->header("location");
        const bool redirect = meta->status >= 300 && meta->status < 400 && loc;
        if (!redirect) break;
        const bool relative = loc->find("://") == std::string::npos && !loc->starts_with("//");
        if (!relative) break;
        url = url_join(url, *loc);
    }
    if (meta->status == 404) return fail("not_found", "The file or repository was not found on the Hub.", 404);
    if (meta->status == 401 || meta->status == 403)
        return fail("http", "The Hub refused access to this repository (a token may be needed).", meta->status);
    if (meta->status >= 400) return fail("http", std::format("The Hub answered {}.", meta->status), 502);
    const std::string commit = meta->header("x-repo-commit").value_or("");
    const std::string etag = normalize_etag(meta->header("x-linked-etag").or_else([&] { return meta->header("etag"); }).value_or(""));
    if (commit.empty() || etag.empty()) return fail("invalid", "The Hub did not report the file's commit or ETag.", 502);
    if (!safe_token(commit, 64) || !safe_token(etag, 128)) return fail("invalid", "The Hub sent a commit or ETag that is not a safe name.", 502);
    std::optional<std::uint64_t> size;
    const bool is_redirect = meta->status >= 300 && meta->status < 400;
    const auto size_text = meta->header("x-linked-size").or_else([&]() -> std::optional<std::string> {
        return is_redirect ? std::nullopt : meta->header("content-length");
    });
    if (size_text) {
        std::uint64_t v = 0;
        const auto [p, ec] = std::from_chars(size_text->data(), size_text->data() + size_text->size(), v);
        if (ec == std::errc() && p == size_text->data() + size_text->size()) size = v;
    }
    const auto location_header = meta->header("location");
    const std::string location = location_header ? url_join(url, *location_header) : url;

    out.commit = commit;
    out.etag = etag;
    if (req.revision != commit) {
        if (auto ok = write_ref(root_, repo_rel / "refs" / req.revision, commit); !ok) return std::unexpected(ok.error());
    }
    const auto blob_rel = repo_rel / "blobs" / etag;
    const auto pointer_rel = repo_rel / "snapshots" / commit / req.filename;
    if (auto p = contained_path(root_, pointer_rel); !p) return std::unexpected(p.error());
    out.blob = root_ / blob_rel;
    out.pointer = root_ / pointer_rel;
    std::uint64_t blob_size = 0;
    auto blob_ok = [&] {
        const auto st = fsops::stat_path(out.blob, false);
        if (!st || !st->regular) return false;
        blob_size = st->size;
        return !size || blob_size == *size;
    };
    if (fsops::stat_path(out.pointer, false) && blob_ok()) {
        out.size = blob_size;
        return out;
    }
    if (!blob_ok()) {
        const auto lock_rel = std::filesystem::path(".locks") / *folder / (etag + ".lock");
        if (auto ok = make_parent_dirs(root_, lock_rel); !ok) return std::unexpected(ok.error());
        LockFile lock;
        if (auto ok = lock.acquire(root_ / lock_rel, stop); !ok) return std::unexpected(ok.error());
        if (!blob_ok()) {   // still missing after waiting for another downloader
            DownloadOptions d;
            d.url = location;
            // The token goes to the endpoint's origin only (the Client also drops it on any cross-origin redirect).
            auto origin_of = [](const std::string& u) -> std::optional<Origin> {
                auto c = check_url(u, {});
                if (!c) return std::nullopt;
                auto h = normalize_host(c->host, HostRules::lenient);
                if (!h) return std::nullopt;
                return Origin{c->scheme, h->name, c->port};
            };
            const auto lo = origin_of(location);
            const auto eo = origin_of(req.endpoint + "/");
            if (!req.token.empty() && lo && eo && *lo == *eo) d.headers.push_back({"Authorization", "Bearer " + req.token});
            struct WipeD {
                std::vector<Header>& h;
                ~WipeD() {
                    for (auto& x : h) wipe(x.value);
                }
            } wipe_d{d.headers};
            d.root = root_;
            d.relative = blob_rel;
            d.partial_relative = repo_rel / "blobs" / (etag + std::string(kPartialSuffix));
            d.expected_size = size;
            if (etag.size() == 64 && std::ranges::all_of(etag, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; }))
                d.expected_sha256 = etag;
            d.on_progress = req.on_progress;
            d.max_attempts = req.max_attempts;
            d.stall = req.stall;
            d.backoff_initial = req.backoff_initial;
            if (req.check_free_space) d.check_free_space = req.check_free_space;
            auto r = download_file(client, d, stop);
            if (!r) return std::unexpected(r.error());
            out.downloaded = !r->already_present;
            out.resumed_bytes = r->resumed_bytes;
            blob_size = r->size;
        }
    }
    if (auto ok = link_pointer(root_, pointer_rel, req.filename, etag); !ok) return std::unexpected(ok.error());
    out.size = blob_size;
    return out;
}

std::optional<std::filesystem::path> HfCache::try_to_load(std::string_view repo_id, std::string_view filename,
                                                          std::string_view revision, RepoType type) const {
    auto folder = repo_folder_name(repo_id, type);
    if (!folder || !valid_filename(filename) || !valid_revision(revision)) return std::nullopt;
    const auto repo = root_ / *folder;
    std::string commit(revision);
    if (!is_commit_hash(revision)) {
        const auto ref = read_small(repo / "refs" / std::string(revision));
        if (!ref || !safe_token(*ref, 64)) return std::nullopt;
        commit = *ref;
    }
    const auto pointer = repo / "snapshots" / commit / std::string(filename);
    std::error_code ec;
    if (!std::filesystem::exists(pointer, ec)) return std::nullopt;
    return pointer;
}

Result<CacheScan> HfCache::scan() const {
    std::error_code ec;
    if (!std::filesystem::is_directory(root_, ec)) return fail("not_found", "The cache folder does not exist.", 404);
    CacheScan out;
    std::vector<std::filesystem::path> dirs;
    for (const auto& e : std::filesystem::directory_iterator(root_, ec)) dirs.push_back(e.path());
    std::ranges::sort(dirs);
    for (const auto& repo_path : dirs) {
        const std::string name = repo_path.filename().string();
        if (name == ".locks") continue;
        if (!std::filesystem::is_directory(repo_path, ec)) {
            out.warnings.push_back(name + ": not a folder");
            continue;
        }
        const auto sep = name.find("--");
        if (sep == std::string::npos) {
            out.warnings.push_back(name + ": not a repository folder");
            continue;
        }
        const std::string prefix = name.substr(0, sep);
        CachedRepo repo;
        if (prefix == "models") repo.type = RepoType::model;
        else if (prefix == "datasets") repo.type = RepoType::dataset;
        else if (prefix == "spaces") repo.type = RepoType::space;
        else {
            out.warnings.push_back(name + ": unknown repository type");
            continue;
        }
        repo.repo_path = repo_path;
        for (std::size_t i = sep + 2; i < name.size(); ++i) {
            if (name.compare(i, 2, "--") == 0) {
                repo.repo_id += '/';
                ++i;
            } else {
                repo.repo_id += name[i];
            }
        }
        const auto snapshots = repo_path / "snapshots";
        if (!std::filesystem::is_directory(snapshots, ec)) {
            out.warnings.push_back(name + ": no snapshots folder");
            continue;
        }
        std::map<std::string, std::vector<std::string>> refs_by_commit;
        const auto refs = repo_path / "refs";
        if (std::filesystem::is_directory(refs, ec)) {
            for (auto it = std::filesystem::recursive_directory_iterator(refs, ec); !ec && it != std::filesystem::recursive_directory_iterator();
                 it.increment(ec)) {
                if (!it->is_regular_file(ec) || it->path().filename() == ".DS_Store") continue;
                if (const auto c = read_small(it->path())) refs_by_commit[*c].push_back(it->path().lexically_relative(refs).generic_string());
            }
            ec.clear();
        }
        std::map<std::string, std::uint64_t> blobs;   // unique blobs of the repo (first symlink hop)
        std::vector<std::filesystem::path> revs;
        for (const auto& e : std::filesystem::directory_iterator(snapshots, ec)) revs.push_back(e.path());
        std::ranges::sort(revs);
        std::string corrupt;
        for (const auto& rev_path : revs) {
            if (rev_path.filename() == ".DS_Store") continue;
            if (!std::filesystem::is_directory(rev_path, ec)) {
                corrupt = "a snapshot is a file";
                break;
            }
            CachedRevision rev;
            rev.commit = rev_path.filename().string();
            rev.snapshot_path = rev_path;
            std::set<std::string> rev_blobs;
            for (auto it = std::filesystem::recursive_directory_iterator(rev_path, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                if (it->is_directory(ec)) continue;
                CachedFile f;
                f.file_path = it->path();
                f.name = it->path().lexically_relative(rev_path).generic_string();
                // Like huggingface_hub: keep the FIRST symlink hop (a repo blob may point into a shared store).
                if (it->is_symlink(ec)) {
                    const auto target = std::filesystem::read_symlink(it->path(), ec);
                    f.blob_path = (it->path().parent_path() / target).lexically_normal();
                } else {
                    f.blob_path = it->path();
                }
                const auto st = ec ? std::nullopt : fsops::stat_path(f.blob_path, true);
                if (!st) {
                    corrupt = std::format("blob missing (broken symlink) for {}", f.name);
                    break;
                }
                f.size_on_disk = st->size;
                f.blob_last_modified = st->mtime;
                rev.last_modified = std::max(rev.last_modified, f.blob_last_modified);
                if (rev_blobs.insert(f.blob_path.string()).second) rev.size_on_disk += f.size_on_disk;
                blobs[f.blob_path.string()] = f.size_on_disk;
                rev.files.push_back(std::move(f));
            }
            ec.clear();
            if (!corrupt.empty()) break;
            std::ranges::sort(rev.files, {}, &CachedFile::name);
            if (rev.files.empty()) {
                if (const auto st = fsops::stat_path(rev_path, true)) rev.last_modified = st->mtime;
            }
            if (const auto it = refs_by_commit.find(rev.commit); it != refs_by_commit.end()) {
                rev.refs = it->second;
                std::ranges::sort(rev.refs);
            }
            repo.revisions.push_back(std::move(rev));
        }
        if (!corrupt.empty()) {   // huggingface_hub skips the whole repository (CorruptedCacheException)
            out.warnings.push_back(name + ": " + corrupt);
            continue;
        }
        for (const auto& [_, s] : blobs) repo.size_on_disk += s;
        repo.nb_files = blobs.size();
        if (std::filesystem::is_directory(repo_path / "blobs", ec)) {
            for (const auto& e : std::filesystem::directory_iterator(repo_path / "blobs", ec)) {
                if (e.path().extension() == ".incomplete" && e.is_regular_file(ec)) {
                    repo.incomplete.push_back(e.path());
                    repo.incomplete_bytes += static_cast<std::uint64_t>(e.file_size(ec));
                }
            }
        }
        std::ranges::sort(repo.incomplete);
        out.repos.push_back(std::move(repo));
    }
    return out;
}

}   // namespace astrala::netclient
