// ZIP archives (PKWARE APPNOTE 6.3.x) read and written by hand; deflate/inflate through the system zlib.
//
// Reading is strict because archives are untrusted (uploads, Office documents, backups, agent imports):
//   - the whole central directory is validated when the archive is opened: every offset inside the file, local
//     headers agree with the directory, no two entries overlap, no entry data inside the directory, no duplicate
//     names, unsafe names refused (.., absolute, drive letters, backslashes, NUL, empty components, over-long),
//     symlink / device entries refused, encrypted entries refused, multi-disk archives refused; zip64 is read;
//   - extraction is streamed with a per-entry and a running total cap on the decompressed size and a ratio cap,
//     the decompressed size must equal the declared size and the CRC-32 must match.
// Writing produces archives CPython's zipfile reads: stored or deflated entries, UTF-8 names (flag bit 11 when not
// ASCII), zip64 when needed (or forced per entry), deterministic timestamps on request.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::docs {

// Default caps (documents: astrala/extract.py MAX_MEMBER / MAX_UNZIPPED; ratio and member count as
// astrala/dataops.py Limits).
inline constexpr std::uint64_t kZipMaxEntryBytes = 40ull * 1024 * 1024;
inline constexpr std::uint64_t kZipMaxTotalBytes = 120ull * 1024 * 1024;
inline constexpr std::size_t kZipMaxEntries = 200'000;
inline constexpr std::uint64_t kZipMaxRatio = 250;               // uncompressed / compressed
inline constexpr std::uint64_t kZipRatioFloor = 1024 * 1024;     // the ratio cap applies above this many bytes
inline constexpr std::size_t kZipMaxNameBytes = 1024;
inline constexpr std::size_t kZipChunk = 64 * 1024;              // streaming buffer size

struct ZipLimits {
    std::size_t max_entries = kZipMaxEntries;
    std::uint64_t max_entry_bytes = kZipMaxEntryBytes;   // decompressed bytes of one entry
    std::uint64_t max_total_bytes = kZipMaxTotalBytes;   // decompressed bytes read through one reader, all entries
    std::uint64_t max_ratio = kZipMaxRatio;
    std::uint64_t ratio_floor = kZipRatioFloor;
    std::size_t max_name_bytes = kZipMaxNameBytes;
};

struct ZipEntry {
    std::string name;                     // UTF-8 (flag bit 11 or Info-ZIP unicode path) or decoded from CP437
    std::uint64_t compressed_size = 0;
    std::uint64_t uncompressed_size = 0;
    std::uint64_t header_offset = 0;      // of the local header, in the file (prepended data accounted for)
    std::uint64_t data_offset = 0;        // of the entry data, in the file
    std::uint32_t crc32 = 0;
    std::uint16_t method = 0;             // 0 stored, 8 deflated; anything else is listed but cannot be read
    std::uint16_t flags = 0;
    std::uint16_t dos_time = 0;
    std::uint16_t dos_date = 0;
    std::uint16_t version_made_by = 0;
    std::uint32_t external_attr = 0;
    bool is_dir = false;                  // the name ends with '/'
};

// Why a name is refused, or nothing when it is safe: not empty, at most max_bytes, no NUL, no backslash, not
// absolute, no drive letter, no "", "." or ".." component (a single trailing '/' marks a directory).
[[nodiscard]] std::optional<std::string> zip_name_problem(std::string_view name, std::size_t max_bytes = kZipMaxNameBytes);

class ZipSource;   // where the archive bytes come from (memory or a file); defined in zip.cpp

class ZipReader {
public:
    // Opens an archive held in memory; `data` must outlive the reader. Validates the whole central directory.
    [[nodiscard]] static Result<ZipReader> open(std::span<const std::byte> data, const ZipLimits& limits = {});
    // Opens an archive file (read with pread; no mapping). Validates the whole central directory.
    [[nodiscard]] static Result<ZipReader> open_file(const std::filesystem::path& path, const ZipLimits& limits = {});

    ZipReader(ZipReader&&) noexcept;
    ZipReader& operator=(ZipReader&&) noexcept;
    ZipReader(const ZipReader&) = delete;
    ZipReader& operator=(const ZipReader&) = delete;
    ~ZipReader();

    // Entries in central-directory order.
    [[nodiscard]] const std::vector<ZipEntry>& entries() const noexcept { return entries_; }
    // The entry with exactly this name, or nullptr.
    [[nodiscard]] const ZipEntry* find(std::string_view name) const noexcept;
    // Decompressed bytes delivered so far by read()/stream() (counts against max_total_bytes).
    [[nodiscard]] std::uint64_t total_read() const noexcept { return total_read_; }

    // The whole entry, decompressed, within the caps; CRC checked. Errors: "limit" (caps, ratio), "damaged"
    // (corrupt data, size or CRC mismatch), "unsupported" (method, encryption).
    [[nodiscard]] Result<std::string> read(const ZipEntry& entry);
    // The same, delivered in chunks of at most kZipChunk bytes to `sink` (which may stop the read by failing).
    // The CRC is only known at the end: a sink must not act irreversibly on data before stream() returns success.
    [[nodiscard]] Status stream(const ZipEntry& entry, const std::function<Status(std::span<const std::byte>)>& sink);

private:
    ZipReader(std::unique_ptr<ZipSource> src, ZipLimits limits) noexcept;
    [[nodiscard]] Status load();

    std::unique_ptr<ZipSource> src_;
    ZipLimits limits_;
    std::vector<ZipEntry> entries_;
    std::vector<std::size_t> by_name_;   // indexes into entries_, sorted by name
    std::uint64_t total_read_ = 0;
};

// ------------------------------------------------------------------ writing

struct DosTime {
    int year = 1980, month = 1, day = 1, hour = 0, minute = 0, second = 0;
};

enum class ZipMethod : std::uint16_t { stored = 0, deflated = 8 };

struct ZipEntryOptions {
    ZipMethod method = ZipMethod::deflated;
    int level = 6;                          // zlib level for deflated entries (zipfile's compresslevel)
    std::optional<DosTime> mtime;           // none: the writer's default (fixed 1980-01-01 when deterministic)
    std::optional<std::uint32_t> external_attr;   // none: regular file 0644 / directory 0755
    bool force_zip64 = false;               // zip64 extra in the local header (entries that may exceed 4 GiB)
};

class ZipSink;   // memory or file; defined in zip.cpp

class ZipWriter {
public:
    // Writes into memory; take() returns the archive after finish().
    [[nodiscard]] static ZipWriter to_memory(bool deterministic = false);
    // Creates `path` (must not exist; mode 0600; no symlink followed) and writes the archive into it.
    [[nodiscard]] static Result<ZipWriter> to_file(const std::filesystem::path& path, bool deterministic = false);

    ZipWriter(ZipWriter&&) noexcept;
    ZipWriter& operator=(ZipWriter&&) noexcept;
    ZipWriter(const ZipWriter&) = delete;
    ZipWriter& operator=(const ZipWriter&) = delete;
    ~ZipWriter();

    // Adds one whole entry. The name must pass zip_name_problem() and be valid UTF-8; duplicate names fail.
    [[nodiscard]] Status add(std::string_view name, std::span<const std::byte> data, const ZipEntryOptions& opts = {});
    [[nodiscard]] Status add(std::string_view name, std::string_view data, const ZipEntryOptions& opts = {});
    // Adds a directory entry ("name/").
    [[nodiscard]] Status add_directory(std::string_view name, const ZipEntryOptions& opts = {});
    // Streams one entry: begin, any number of write calls, end. Only one entry is open at a time.
    [[nodiscard]] Status begin(std::string_view name, const ZipEntryOptions& opts = {});
    [[nodiscard]] Status write(std::span<const std::byte> data);
    [[nodiscard]] Status end();
    // Writes the central directory (zip64 records when needed) and closes the file. Nothing can be added after.
    [[nodiscard]] Status finish();
    // The archive written to memory (empty for a file writer or before finish()).
    [[nodiscard]] std::string take();

private:
    explicit ZipWriter(std::unique_ptr<ZipSink> sink, bool deterministic) noexcept;
    struct Open;
    struct Done {
        std::string name;
        std::uint64_t header_offset, compressed, uncompressed;
        std::uint32_t crc, external_attr;
        std::uint16_t method, flags, dos_time, dos_date;
    };
    std::unique_ptr<ZipSink> sink_;
    std::unique_ptr<Open> open_;
    std::vector<Done> done_;
    std::set<std::string, std::less<>> names_;
    bool deterministic_ = false;
    bool finished_ = false;
};

// ------------------------------------------------------------------ helpers

// CRC-32 (ISO-HDLC, as zip and gzip use it), continuing from `crc`.
[[nodiscard]] std::uint32_t crc32(std::span<const std::byte> data, std::uint32_t crc = 0) noexcept;

// One gzip member (RFC 1952) of `data`; mtime 0, no file name, so the output is deterministic.
[[nodiscard]] Result<std::string> gzip_compress(std::span<const std::byte> data, int level = 6);
// Decompresses one or more concatenated gzip members (trailing zero padding allowed, anything else refused).
// Fails with "limit" as soon as the output would exceed max_out.
[[nodiscard]] Result<std::string> gzip_decompress(std::span<const std::byte> data, std::size_t max_out);

// Bytes of a string as a span (for the APIs above).
[[nodiscard]] inline std::span<const std::byte> as_bytes(std::string_view s) noexcept {
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}

}   // namespace astrala::docs
