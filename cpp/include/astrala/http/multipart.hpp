// multipart/form-data (RFC 7578, RFC 2046 section 5.1) and application/x-www-form-urlencoded request bodies.
// Python reference: Starlette's FormParser/MultiPartParser (python-multipart) as server.py's upload routes use them:
// fields in memory (max 1 MiB each, 1000 fields, 1000 files), files spooled out of memory.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/http/fd.hpp"
#include "astrala/http/headers.hpp"
#include "astrala/http/parser.hpp"
#include "astrala/http/request.hpp"

namespace astrala::http {

inline constexpr std::size_t kMaxBoundaryBytes = 70;
inline constexpr std::size_t kMaxPartHeaderBytes = 8 * 1024;
inline constexpr std::size_t kMaxPartHeaders = 16;
inline constexpr std::size_t kMaxFormFields = 1000;
inline constexpr std::size_t kMaxFormFiles = 1000;
inline constexpr std::size_t kMaxFieldBytes = 1024 * 1024;           // Starlette max_part_size
inline constexpr std::size_t kMaxMemoryFileBytes = 16 * 1024 * 1024; // files kept in memory when no temp_dir is set
inline constexpr std::size_t kMaxTransportPadding = 64;

struct MultipartLimits {
    std::size_t max_part_header_bytes = kMaxPartHeaderBytes;
    std::size_t max_part_headers = kMaxPartHeaders;
    std::size_t max_fields = kMaxFormFields;
    std::size_t max_files = kMaxFormFiles;
    std::size_t max_field_bytes = kMaxFieldBytes;
    std::uint64_t max_file_bytes = UINT64_MAX;   // per file; the request body limit bounds it as well
};

struct PartInfo {
    std::string name;                     // Content-Disposition name (required)
    std::optional<std::string> filename;  // present = a file part (raw; sanitising is the caller's job)
    std::string content_type;             // part Content-Type, "" if none
    Headers headers;
};

// The boundary parameter of a multipart/form-data Content-Type. Refused (400): another type, no boundary, a boundary
// over 70 characters, with characters outside RFC 2046 bchars, or ending in a space.
[[nodiscard]] Result<std::string> multipart_boundary(std::string_view content_type);

// Push parser: feed() body bytes in any split; events arrive in order begin, data*, end per part.
// Errors carry status 400 (malformed, limits) or 413 (a field or file over its size limit).
class MultipartParser {
public:
    struct Events {
        std::function<Status(const PartInfo&)> begin;
        std::function<Status(std::string_view)> data;
        std::function<Status()> end;
    };
    MultipartParser(std::string boundary, MultipartLimits limits = {});
    [[nodiscard]] Status feed(std::string_view bytes, const Events& events);
    // Fails unless the close delimiter was seen.
    [[nodiscard]] Status finish() const;
    [[nodiscard]] bool done() const noexcept { return state_ == State::done; }

private:
    enum class State { preamble, after_delimiter, headers, body, done };
    [[nodiscard]] Status parse_headers(std::string_view block, PartInfo& out) const;
    std::string delimiter_;   // "\r\n--" + boundary
    MultipartLimits limits_;
    State state_ = State::preamble;
    std::string buf_;
    std::size_t fields_ = 0;
    std::size_t files_ = 0;
    std::uint64_t part_bytes_ = 0;
    bool part_is_file_ = false;
};

// Where file parts go. The default writes a temp file in FormOptions::temp_dir (mode 0600, deleted with the Form).
class FileSink {
public:
    FileSink() = default;
    FileSink(const FileSink&) = delete;
    FileSink& operator=(const FileSink&) = delete;
    virtual ~FileSink() = default;
    [[nodiscard]] virtual Status write(std::string_view data) = 0;
    [[nodiscard]] virtual Status finish() = 0;
};

// A temporary file deleted when the object is destroyed (move-only).
class TempFile {
public:
    TempFile() = default;
    explicit TempFile(std::filesystem::path p) noexcept : path_(std::move(p)) {}
    TempFile(TempFile&& o) noexcept : path_(std::exchange(o.path_, {})) {}
    TempFile& operator=(TempFile&& o) noexcept;
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    ~TempFile();
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    // Gives up ownership (the file stays on disk), e.g. after moving it into place.
    std::filesystem::path release() noexcept { return std::exchange(path_, {}); }

private:
    std::filesystem::path path_;
};

struct UploadedFile {
    std::string field;
    std::string filename;
    std::string content_type;
    std::uint64_t size = 0;
    std::string data;                   // the bytes when kept in memory (no temp_dir, no custom sink)
    TempFile file;                      // the temp file when FormOptions::temp_dir is set
    std::shared_ptr<FileSink> sink;     // the custom sink when FormOptions::sink_factory is set
    [[nodiscard]] bool in_memory() const noexcept { return file.path().empty() && !sink; }
};

struct Form {
    Params fields;
    std::vector<UploadedFile> files;
    // Last value of a text field.
    [[nodiscard]] std::optional<std::string_view> field(std::string_view name) const noexcept;
    // First file of a field.
    [[nodiscard]] const UploadedFile* file(std::string_view name) const noexcept;
};

struct FormOptions {
    MultipartLimits limits;
    std::filesystem::path temp_dir;     // empty: file parts stay in memory (at most max_memory_file_bytes each)
    std::size_t max_memory_file_bytes = kMaxMemoryFileBytes;
    // Optional: makes the sink for each file part (overrides temp_dir).
    std::function<Result<std::shared_ptr<FileSink>>(const PartInfo&)> sink_factory;
};

// Since 2026-12-09: streams the request body into `sink` in bounded reads (never held in memory). The request's
// body limit applies while reading (413); read timeout / early end / disconnect fail with 408 / 400. Returns the
// number of bytes written.
[[nodiscard]] Result<std::uint64_t> copy_body(Request& request, FileSink& sink);

struct SavedBody {
    TempFile file;            // deleted when destroyed unless released
    std::uint64_t size = 0;
};
// Since 2026-12-09: streams the body into a new temp file (mode 0600) in `dir`; on any error the partial file is
// removed.
[[nodiscard]] Result<SavedBody> save_body_to_temp(Request& request, const std::filesystem::path& dir);

// Reads the request body as a form. multipart/form-data and application/x-www-form-urlencoded; any other (or no)
// Content-Type gives an empty form, as Starlette's request.form(). Errors: 400 malformed, 413 too large.
[[nodiscard]] Result<Form> read_form(Request& request, const FormOptions& options = {});

}   // namespace astrala::http
