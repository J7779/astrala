// Safe archive extraction for engine runtimes (astrala/engines.py safe_extract, _safe_member, _safe_link,
// _links_stay_inside). `.tar.gz` / `.tar` are read by the strict ustar/pax reader in archive.cpp (gzip through the
// system zlib); `.zip` by the docs library's ZipReader. Every member is checked before anything is written.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::appmgmt {

inline constexpr std::uint64_t kExtractMaxTotal = 2ULL * 1024 * 1024 * 1024;   // engines.safe_extract max_total
inline constexpr std::uint64_t kExtractMaxMember = 1ULL * 1024 * 1024 * 1024;   // one member, decompressed
inline constexpr std::size_t kExtractMaxEntries = 100'000;
inline constexpr std::size_t kTarMaxNameBytes = 4096;                            // path or link target
inline constexpr std::size_t kTarMaxPaxBytes = 64 * 1024;                        // one pax / GNU long-name record
inline constexpr std::size_t kTarMaxComponents = 128;                            // path depth
inline constexpr std::size_t kTarBlock = 512;

struct ExtractLimits {
    std::uint64_t max_total = kExtractMaxTotal;
    std::uint64_t max_member = kExtractMaxMember;
    std::size_t max_entries = kExtractMaxEntries;
};

// A pull source of bytes. read() returns 0 at the end.
class ByteSource {
public:
    ByteSource() = default;
    ByteSource(const ByteSource&) = delete;
    ByteSource& operator=(const ByteSource&) = delete;
    virtual ~ByteSource() = default;
    [[nodiscard]] virtual Result<std::size_t> read(std::span<std::byte> out) = 0;
};

// Bytes held in memory (`data` must outlive the source).
[[nodiscard]] std::unique_ptr<ByteSource> memory_source(std::span<const std::byte> data);
// A file opened read-only (O_NOFOLLOW). Error "io".
[[nodiscard]] Result<std::unique_ptr<ByteSource>> file_source(const std::filesystem::path& path);
// gzip-decoding wrapper (zlib, concatenated members allowed, zero padding after the last member allowed).
// Errors "damaged" (bad gzip data / trailing garbage / truncated), "limit" (more than max_out decoded bytes).
[[nodiscard]] std::unique_ptr<ByteSource> gunzip_source(std::unique_ptr<ByteSource> inner, std::uint64_t max_out);

// One tar member after pax / GNU long-name records are applied.
struct TarEntry {
    enum class Kind : std::uint8_t { file, directory, symlink, hardlink };
    Kind kind = Kind::file;
    std::string name;        // as stored (prefix/name or pax path)
    std::string link;        // symlink / hardlink target
    std::uint64_t size = 0;  // data bytes (files only; 0 otherwise)
    std::uint32_t mode = 0;  // permission bits from the header
};

// Strict ustar / pax / GNU-longname reader. Refuses (code "unsafe_archive") device, FIFO and other special entries,
// sparse / multi-volume entries, base-256 sizes, bad checksums, malformed pax records, a global pax header that sets
// path / linkpath / size, oversized members, names or records. Errors "damaged" for truncated data.
class TarReader {
public:
    TarReader(ByteSource& source, const ExtractLimits& limits) noexcept : src_(source), limits_(limits) {}
    // The next member, or nullopt at the end (a zero block or a clean end of data). Skips unread data first.
    [[nodiscard]] Result<std::optional<TarEntry>> next();
    // The current member's data in chunks (at most once per member).
    [[nodiscard]] Status read_data(const std::function<Status(std::span<const std::byte>)>& sink);

private:
    [[nodiscard]] Status read_exact(std::span<std::byte> out);
    [[nodiscard]] Status skip(std::uint64_t n);
    [[nodiscard]] Result<std::string> read_record(std::uint64_t size);
    ByteSource& src_;
    ExtractLimits limits_;
    std::uint64_t remaining_ = 0;   // data bytes of the current member not yet consumed
    std::uint64_t padding_ = 0;     // padding after it
    std::size_t entries_ = 0;
};

// Why a member name is refused (engines._safe_member), or nullopt. Not empty, no NUL, no backslash, not absolute,
// no drive letter, no ".." component, at most kTarMaxNameBytes and kTarMaxComponents.
[[nodiscard]] std::optional<std::string> member_name_problem(std::string_view name);
// Normalised components of a safe name ("" and "." dropped).
[[nodiscard]] std::vector<std::string> member_parts(std::string_view name);
// Why a symlink at `member` pointing to `target` is refused (engines._safe_link, lexical), or nullopt.
[[nodiscard]] std::optional<std::string> link_problem(std::string_view member, std::string_view target);

// engines.safe_extract: extracts a .zip, .tar.gz or .tar into `dest` (created, 0755) after checking every member;
// after writing, every symlink under dest must resolve inside it (chained links), else everything written is
// removed. Returns the member names. Errors: "unsafe_archive" (with the Python message), "damaged", "limit", "io".
[[nodiscard]] Result<std::vector<std::string>> safe_extract(const std::filesystem::path& archive,
                                                            const std::filesystem::path& dest,
                                                            const ExtractLimits& limits = {});

// Python repr() of a str for messages ('...' with escapes).
[[nodiscard]] std::string py_repr(std::string_view s);

}   // namespace astrala::appmgmt
