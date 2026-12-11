// Private helpers of feat_knowledge shared by the store, the crawler and the routes.
#pragma once

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <optional>
#include <string_view>
#include <tuple>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"

namespace astrala::feat_knowledge {

// What stat(2) says of a path (links followed): the modification time (seconds and nanoseconds since the epoch), the
// size, and the device and inode (on Windows the volume serial number and the file index). kb_stat.cpp.
struct FileStat {
    std::int64_t mtime_sec = 0, mtime_nsec = 0;
    std::uint64_t size = 0, dev = 0, ino = 0;
    [[nodiscard]] double mtime() const noexcept { return static_cast<double>(mtime_sec) + static_cast<double>(mtime_nsec) / 1e9; }
    [[nodiscard]] long long mtime_ns() const noexcept { return mtime_sec * 1'000'000'000LL + mtime_nsec; }
};
// nullopt with errno set (ENOENT or ENOTDIR when the path or a parent is missing) if it cannot be read.
[[nodiscard]] std::optional<FileStat> stat_path(const std::filesystem::path& p) noexcept;


// A loaded index of one knowledge base (knowledge._load_index), shared read-only by searches.
struct KnowledgeStore::Index {
    std::tuple<std::int64_t, std::int64_t, std::string> stamp;
    std::vector<IndexRow> rows;
    std::vector<std::size_t> vec_rows;
    std::vector<float> matrix;                  // vec_rows.size() x dim (empty when ivf is used)
    std::optional<std::size_t> dim;
    std::optional<Ivf> ivf;
    ParentIndex parents;
    bool disabled_any = false;
    std::optional<BM25> bm25;
};

}   // namespace astrala::feat_knowledge

namespace astrala::feat_knowledge::detail {

// Errors raised while indexing carry the Python exception class name in Error::code ("ValueError",
// "FileNotFoundError", "PermissionError", "Damaged", ...), so kb_sources.error reads as Python's
// f"{type(e).__name__}: {e}".
[[nodiscard]] inline Error py_error(std::string_view pyname, std::string message, int status = 400) {
    return Error{std::string(pyname), std::move(message), status};
}
// f"{type(e).__name__}: {e}" for an Error (library codes map to the nearest Python class).
[[nodiscard]] std::string py_error_text(const Error& e);
// time.time()
[[nodiscard]] double now() noexcept;
// Python str(Path(p)) after os.path.expanduser: "~" expanded, "//" and "/./" collapsed, trailing "/" dropped.
[[nodiscard]] std::string py_path_str(std::string_view raw);
// Path.resolve() (non-strict).
[[nodiscard]] std::filesystem::path py_resolve(const std::filesystem::path& p);

// knowledge.extract_doc(name, data) in the sandboxed child: {"text", "type", "date"?, "tags"?, "title"?}.
// Images go through the child's Vision OCR. Errors use py_error names.
[[nodiscard]] Result<Json> extract_doc(const KnowledgeOptions& opt, std::string_view name, std::string_view data,
                                       std::stop_token stop);
// The extractor program (ASTRALA_KB_EXTRACT, next to the executable, or the build folder layout).
[[nodiscard]] Result<std::filesystem::path> extractor_path(const KnowledgeOptions& opt);

}   // namespace astrala::feat_knowledge::detail
