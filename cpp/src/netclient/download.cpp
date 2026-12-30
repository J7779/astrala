// Port of astrala/hub.py: _install_resumable_downloads (stable `.incomplete` partial, append with Range, keep the
// partial on failure, SHA-256 check of a resumed file, drop a partial larger than the expected size, disk-space
// check before writing) and Job (bytes, total, speed over a few seconds, resumed bytes, cancel). Added beyond the
// Python code: If-Range with the partial's strong ETag, stall detection with bounded retries and backoff, fsync and
// atomic rename, containment below the destination root, and an flock on the partial file.
// SHA-256 uses CommonCrypto directly on macOS (the `crypto` library of the C++ core did not exist when this was written)
// and the crypto library's incremental crypto::Sha256 elsewhere.
#include "astrala/netclient/download.hpp"

#if ASTRALA_MACOS
#include <CommonCrypto/CommonDigest.h>
#endif
#include "fsops.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <condition_variable>
#include <deque>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <thread>

#if !ASTRALA_MACOS
#include "astrala/crypto/hash.hpp"
#endif

namespace astrala::netclient {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kHashBlock = 1 << 20;
constexpr std::chrono::milliseconds kLockPoll{50};
constexpr std::size_t kMaxMetaBytes = 1024;

class File {
public:
    File() = default;
    explicit File(int fd) noexcept : fd_(fd) {}
    File(File&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    File& operator=(File&& o) noexcept {
        if (this != &o) {
            reset();
            fd_ = std::exchange(o.fd_, -1);
        }
        return *this;
    }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { reset(); }
    void reset() noexcept {
        if (fd_ >= 0) (void)fsops::close_fd(fd_);
        fd_ = -1;
    }
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool ok() const noexcept { return fd_ >= 0; }

private:
    int fd_ = -1;
};

#if ASTRALA_MACOS
class Sha256 {
public:
    Sha256() noexcept { reset(); }
    void reset() noexcept { CC_SHA256_Init(&ctx_); }
    void update(std::span<const char> data) noexcept {
        // CC_SHA256_Update takes a CC_LONG (32-bit) length: feed in bounded pieces.
        constexpr std::size_t kPiece = 1u << 30;
        while (!data.empty()) {
            const std::size_t n = std::min(data.size(), kPiece);
            CC_SHA256_Update(&ctx_, data.data(), static_cast<CC_LONG>(n));
            data = data.subspan(n);
        }
    }
    [[nodiscard]] std::string hex() noexcept {
        std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> d{};
        CC_SHA256_Final(d.data(), &ctx_);
        std::string out;
        out.reserve(64);
        for (const auto b : d) out += std::format("{:02x}", b);
        return out;
    }

private:
    CC_SHA256_CTX ctx_{};
};
#else
class Sha256 {
public:
    Sha256() noexcept { reset(); }
    void reset() noexcept { ctx_ = std::make_unique<crypto::Sha256>(); }
    void update(std::span<const char> data) noexcept { ctx_->update(std::as_bytes(data)); }
    [[nodiscard]] std::string hex() noexcept {
        const auto d = ctx_->finish();
        std::string out;
        out.reserve(64);
        for (const auto b : d) out += std::format("{:02x}", std::to_integer<unsigned>(b));
        return out;
    }

private:
    std::unique_ptr<crypto::Sha256> ctx_;   // crypto::Sha256 cannot be reset or moved: a new one per reset()
};
#endif

std::string lower_hex(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = (c >= 'A' && c <= 'F') ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}

Status write_all(int fd, std::span<const char> data) {
    while (!data.empty()) {
        const auto n = fileio::write_some(fd, data.data(), data.size());
        if (n < 0) {
            if (errno == EINTR) continue;
#ifdef EDQUOT
            if (errno == ENOSPC || errno == EDQUOT) return
#else
            if (errno == ENOSPC) return
#endif
                     fail("space", "The disk is full.");
            return fail("io", "The file could not be written.");
        }
        data = data.subspan(static_cast<std::size_t>(n));
    }
    return {};
}

// Hashes the first `size` bytes of the file into `h`.
Status hash_prefix(int fd, std::uint64_t size, Sha256& h) {
    std::vector<char> buf(kHashBlock);
    std::uint64_t done = 0;
    while (done < size) {
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), size - done));
        const auto n = fileio::pread_at(fd, buf.data(), want, done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail("io", "The partial file could not be read.");
        h.update(std::span<const char>(buf.data(), static_cast<std::size_t>(n)));
        done += static_cast<std::uint64_t>(n);
    }
    return {};
}

bool interruptible_sleep(std::chrono::milliseconds d, const std::stop_token& stop) {
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock lock(m);
    cv.wait_for(lock, stop, d, [] { return false; });
    return !stop.stop_requested();
}

std::string read_meta(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::string s(kMaxMetaBytes, '\0');
    in.read(s.data(), static_cast<std::streamsize>(s.size()));
    s.resize(static_cast<std::size_t>(in.gcount()));
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (s.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos) return {};
    return s;
}

void write_meta(const std::filesystem::path& p, std::string_view etag) {
    std::error_code ec;
    if (etag.empty()) {
        std::filesystem::remove(p, ec);
        return;
    }
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << etag << '\n';
}

bool strong_etag(std::string_view e) { return !e.empty() && !e.starts_with("W/"); }

std::string bare_etag(std::string_view e) {
    if (e.starts_with("W/")) e.remove_prefix(2);
    if (e.size() >= 2 && e.front() == '"' && e.back() == '"') e = e.substr(1, e.size() - 2);
    return std::string(e);
}

std::optional<std::uint64_t> parse_u64(std::string_view s) {
    std::uint64_t v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

struct ContentRange {
    std::uint64_t start = 0, end = 0;
    std::optional<std::uint64_t> total;
};
std::optional<ContentRange> parse_content_range(std::string_view v) {   // "bytes 100-999/1000" or ".../*"
    if (!v.starts_with("bytes ")) return std::nullopt;
    v.remove_prefix(6);
    const auto dash = v.find('-');
    const auto slash = v.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || dash > slash) return std::nullopt;
    ContentRange r;
    const auto s = parse_u64(v.substr(0, dash));
    const auto e = parse_u64(v.substr(dash + 1, slash - dash - 1));
    if (!s || !e || *e < *s) return std::nullopt;
    r.start = *s;
    r.end = *e;
    if (v.substr(slash + 1) != "*") {
        r.total = parse_u64(v.substr(slash + 1));
        if (!r.total || *r.total <= r.end) return std::nullopt;
    }
    return r;
}

Status full_sync(int fd) {
    if (fsops::full_sync(fd)) return {};
    return fail("io", "The file could not be flushed to disk.");
}

void sync_dir(const std::filesystem::path& dir) { fsops::sync_dir(dir); }

bool is_regular_file_nolink(const std::filesystem::path& p, std::uint64_t* size = nullptr) {
    const auto st = fsops::stat_path(p, false);
    if (!st || !st->regular) return false;
    if (size != nullptr) *size = st->size;
    return true;
}

}   // namespace

std::string sha256_hex(std::string_view data) {
    Sha256 h;
    h.update(std::span<const char>(data.data(), data.size()));
    return h.hex();
}

Result<std::string> sha256_file(const std::filesystem::path& path) {
    const File f(fileio::open_read(path, false));
    if (!f.ok()) return fail("io", "The file could not be opened.");
    const auto size = fsops::fd_size(f.get());
    if (!size) return fail("io", "The file could not be read.");
    Sha256 h;
    if (auto ok = hash_prefix(f.get(), *size, h); !ok) return std::unexpected(ok.error());
    return h.hex();
}

Result<std::filesystem::path> contained_path(const std::filesystem::path& root, const std::filesystem::path& relative) {
    if (root.empty()) return fail("blocked", "The destination folder is missing.", 403);
    if (relative.empty() || relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
        return fail("blocked", "The destination must be a relative path inside the folder.", 403);
    for (const auto& part : relative) {
#if ASTRALA_WINDOWS
        // Also no stream ("a:b"), device name (CON, NUL, ...) or trailing dot / space: Windows would open something else.
        const std::wstring& s = part.native();
        if (s.empty() || s == L"." || s == L".." || s.find(L'\0') != std::wstring::npos || fileio::is_special_component(s))
#else
        const std::string s = part.string();
        if (s.empty() || s == "." || s == ".." || s.find('\0') != std::string::npos)
#endif
            return fail("blocked", "The destination must be a relative path inside the folder.", 403);
    }
    return root / relative;
}

Status make_parent_dirs(const std::filesystem::path& root, const std::filesystem::path& relative) {
    if (auto p = contained_path(root, relative); !p) return std::unexpected(p.error());
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    if (ec) return fail("io", "The destination folder could not be created.");
    std::filesystem::path cur = root;
    for (const auto& part : relative.parent_path()) {
        cur /= part;
        auto st = fsops::stat_path(cur, false);
        if (!st) {
            if (!fsops::make_dir(cur) && errno != EEXIST) return fail("io", "A folder could not be created.");
            st = fsops::stat_path(cur, false);
            if (!st) return fail("io", "A folder could not be created.");
        }
        if (st->link || !st->directory)
            return fail("blocked", "A part of the destination path is a link or not a folder.", 403);
    }
    return {};
}

Status statvfs_free_space(const std::filesystem::path& dir, std::uint64_t needed) {
    const auto free_now = fsops::free_bytes(dir);
    if (!free_now) return {};   // unknown: let the write fail if it must
    const std::uint64_t avail = *free_now;
    if (avail < needed)
        return fail("space", std::format("Not enough free disk space: {} MB needed, {} MB free.", needed >> 20, avail >> 20), 507);
    return {};
}

Result<DownloadResult> download_file(const Client& client, const DownloadOptions& opt, std::stop_token stop) {
    if (opt.max_attempts < 1 || opt.max_attempts > kMaxDownloadAttempts) return fail("invalid", "The attempt count is out of range.");
    if (opt.expected_sha256 && (opt.expected_sha256->size() != 64 ||
                                !std::ranges::all_of(*opt.expected_sha256, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; })))
        return fail("invalid", "The expected SHA-256 is not 64 hex digits.");
    auto dest = contained_path(opt.root, opt.relative);
    if (!dest) return std::unexpected(dest.error());
    std::filesystem::path partial_rel = opt.partial_relative.value_or(opt.relative);
    if (!opt.partial_relative) partial_rel += std::string(kPartialSuffix);
    auto partial = contained_path(opt.root, partial_rel);
    if (!partial) return std::unexpected(partial.error());
    if (auto ok = make_parent_dirs(opt.root, opt.relative); !ok) return std::unexpected(ok.error());
    if (auto ok = make_parent_dirs(opt.root, partial_rel); !ok) return std::unexpected(ok.error());
    std::filesystem::path meta = *partial;
    meta += std::string(kMetaSuffix);
    const auto& free_space = opt.check_free_space ? opt.check_free_space : statvfs_free_space;

    DownloadResult result;
    result.path = *dest;

    // Lock the partial so a second download of the same file waits instead of interleaving writes.
    File pf(fsops::open_rw_nofollow(*partial));
    if (!pf.ok()) return fail(errno == ELOOP ? "blocked" : "io", "The partial file could not be opened.");
    const auto lock_deadline = opt.lock_timeout.count() > 0 ? Clock::now() + opt.lock_timeout : Clock::time_point::max();
    for (int lock_err = fsops::try_lock_beside_data(pf.get()); lock_err != 0; lock_err = fsops::try_lock_beside_data(pf.get())) {
        if (lock_err != EWOULDBLOCK) return fail("io", "The partial file could not be locked.");
        if (stop.stop_requested()) return fail("cancelled", "The download was cancelled.", 499);
        if (Clock::now() > lock_deadline) return fail("busy", "Another download of this file is running.", 409);
        std::this_thread::sleep_for(kLockPoll);
    }
    std::uint64_t existing = 0;
    if (is_regular_file_nolink(*dest, &existing) && (!opt.expected_size || existing == *opt.expected_size)) {
        // Another download finished it while this one waited (or it was there before).
        if (opt.expected_sha256) {
            auto sha = sha256_file(*dest);
            if (!sha) return std::unexpected(sha.error());
            if (*sha != lower_hex(*opt.expected_sha256)) return fail("checksum", "The existing file does not match its checksum.");
            result.sha256 = *sha;
        }
        result.size = existing;
        result.already_present = true;
        if (fsops::same_empty_file(pf.get(), *partial)) fsops::remove_file(*partial);   // the empty partial this call created
        return result;
    }

    std::string etag = read_meta(meta);
    const auto partial_size = fsops::fd_size(pf.get());
    if (!partial_size) return fail("io", "The partial file could not be read.");
    std::uint64_t offset = *partial_size;
    if ((opt.expected_size && offset > *opt.expected_size) || (offset > 0 && !strong_etag(etag) && !opt.expected_sha256)) {
        if (!fsops::truncate_zero(pf.get())) return fail("io", "The partial file could not be reset.");
        offset = 0;
        etag.clear();
    }
    Sha256 hasher;
    if (offset > 0) {
        if (auto ok = hash_prefix(pf.get(), offset, hasher); !ok) return std::unexpected(ok.error());
    }
    result.resumed_bytes = offset;
    std::optional<std::uint64_t> total = opt.expected_size;
    std::deque<std::pair<Clock::time_point, std::uint64_t>> samples;
    auto last_report = Clock::time_point{};
    int attempt = 0;
    bool complete = false;

    while (!complete) {
        ++attempt;
        result.attempts = attempt;
        if (stop.stop_requested()) return fail("cancelled", "The download was cancelled.", 499);
        if (total && offset == *total && offset > 0) {
            complete = true;
            break;
        }
        if (total) {
            if (auto ok = free_space(partial->parent_path(), *total - std::min(*total, offset)); !ok) return std::unexpected(ok.error());
        }
        if (!fsops::seek_to(pf.get(), offset)) return fail("io", "The partial file could not be positioned.");
        const std::uint64_t attempt_start = offset;

        Request req;
        req.url = opt.url;
        req.headers = opt.headers;
        if (offset > 0) {
            req.headers.push_back({"Range", std::format("bytes={}-", offset)});
            if (strong_etag(etag)) req.headers.push_back({"If-Range", etag});
        }
        Limits limits;
        limits.total_timeout = std::chrono::milliseconds(0);
        limits.connect_timeout = opt.connect_timeout;
        limits.stall = opt.stall;

        enum class Stop : std::uint8_t { none, http, range_mismatch, unsatisfiable, space, io, size };
        Stop why = Stop::none;
        Error stop_error;
        int status = 0;
        StreamHandlers h;
        h.on_head = [&](const ResponseHead& head) {
            status = head.status;
            const std::string new_etag = head.header("etag").value_or("");
            if (head.status == 200) {
                if (offset > 0) {   // the server sent the whole file (range ignored or the file changed): start over
                    if (!fsops::truncate_zero(pf.get()) || !fsops::seek_to(pf.get(), 0)) {
                        why = Stop::io;
                        stop_error = Error{"io", "The partial file could not be reset.", 0};
                        return false;
                    }
                    offset = 0;
                    hasher.reset();
                    result.resumed_bytes = 0;
                }
                if (const auto cl = head.header("content-length")) total = parse_u64(*cl).or_else([&] { return opt.expected_size; });
            } else if (head.status == 206) {
                const auto cr = parse_content_range(head.header("content-range").value_or(""));
                if (!cr || cr->start != offset) {
                    why = Stop::range_mismatch;
                    return false;
                }
                if (cr->total) total = cr->total;
            } else if (head.status == 416) {
                why = Stop::unsatisfiable;
                return false;
            } else {
                why = Stop::http;
                return false;
            }
            if (opt.expected_size && total && *total != *opt.expected_size) {
                why = Stop::size;
                stop_error = Error{"size", std::format("The server reports {} bytes, {} were expected.", *total, *opt.expected_size), 502};
                return false;
            }
            etag = new_etag;
            write_meta(meta, strong_etag(etag) ? etag : std::string());
            if (total && !opt.expected_size) {
                if (auto ok = free_space(partial->parent_path(), *total - std::min(*total, offset)); !ok) {
                    why = Stop::space;
                    stop_error = ok.error();
                    return false;
                }
            }
            return true;
        };
        h.on_data = [&](std::span<const char> chunk) {
            if (total && offset + chunk.size() > *total) {
                why = Stop::size;
                stop_error = Error{"size", "The server sent more bytes than announced.", 502};
                return false;
            }
            if (auto ok = write_all(pf.get(), chunk); !ok) {
                why = ok.error().code == "space" ? Stop::space : Stop::io;
                stop_error = ok.error();
                return false;
            }
            hasher.update(chunk);
            offset += chunk.size();
            if (opt.on_progress) {
                const auto now = Clock::now();
                samples.emplace_back(now, offset);
                while (samples.size() > 2 && now - samples.front().first > kSpeedWindow) samples.pop_front();
                if (now - last_report >= opt.progress_interval) {
                    last_report = now;
                    DownloadProgress p{offset, total, 0.0, attempt_start, attempt};
                    const auto dt = std::chrono::duration<double>(samples.back().first - samples.front().first).count();
                    if (dt > 0.001 && samples.back().second >= samples.front().second)
                        p.bytes_per_second = static_cast<double>(samples.back().second - samples.front().second) / dt;
                    opt.on_progress(p);
                }
            }
            return true;
        };
        auto r = client.stream(req, limits, h, stop);
        bool retry = false;
        if (why == Stop::space || why == Stop::io || why == Stop::size) return std::unexpected(stop_error);
        if (why == Stop::http) {
            if (status == 408 || status == 429 || status >= 500) {
                retry = true;
            } else {
                return fail("http", std::format("The server answered {}.", status), status == 401 || status == 403 ? status : 502);
            }
        } else if (why == Stop::range_mismatch || why == Stop::unsatisfiable) {
            if (why == Stop::unsatisfiable && total && offset == *total) {
                complete = true;
                break;
            }
            if (!fsops::truncate_zero(pf.get())) return fail("io", "The partial file could not be reset.");
            offset = 0;
            hasher.reset();
            result.resumed_bytes = 0;
            write_meta(meta, "");
            etag.clear();
            retry = true;
        } else if (!r) {
            const auto& code = r.error().code;
            if (code == "cancelled") return std::unexpected(r.error());
            if (code != "io" && code != "stalled" && code != "timeout") return std::unexpected(r.error());
            retry = true;
        } else if (total && offset < *total) {
            retry = true;   // the stream ended early without an error
        } else {
            complete = true;
            break;
        }
        if (retry) {
            if (attempt >= opt.max_attempts) {
                if (!r) return std::unexpected(r.error());
                return fail("io", std::format("The download did not complete after {} attempts.", attempt), 502);
            }
            const int shift = std::min(attempt - 1, 16);
            const auto delay = std::min(opt.backoff_max, opt.backoff_initial * (1LL << shift));
            if (!interruptible_sleep(delay, stop)) return fail("cancelled", "The download was cancelled.", 499);
        }
    }

    if (opt.expected_size && offset != *opt.expected_size)
        return fail("size", std::format("The file has {} bytes, {} were expected.", offset, *opt.expected_size), 502);
    const std::string sha = hasher.hex();
    if (opt.expected_sha256 && sha != lower_hex(*opt.expected_sha256)) {
        if (!opt.keep_partial_on_checksum_error) {
            fsops::remove_file(*partial);
            std::error_code ec;
            std::filesystem::remove(meta, ec);
        }
        return fail("checksum", "The download did not match its checksum and was discarded. Start it again.", 502);
    }
    if (auto ok = full_sync(pf.get()); !ok) return std::unexpected(ok.error());
    if (!fsops::rename_replace(*partial, *dest)) return fail("io", "The finished file could not be moved into place.");
    sync_dir(dest->parent_path());
    std::error_code ec;
    std::filesystem::remove(meta, ec);
    result.size = offset;
    result.sha256 = sha;
    result.etag = bare_etag(etag);
    if (opt.on_progress) opt.on_progress(DownloadProgress{offset, total, 0.0, result.resumed_bytes, attempt});
    return result;
}

}   // namespace astrala::netclient
