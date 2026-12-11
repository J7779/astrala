// Files: one file with conditional requests and a single Range (serve_file), and a directory tree (StaticFiles):
// fixed extension -> Content-Type map, X-Content-Type-Options: nosniff, no directory listings, no dotfiles, no
// symlinks that lead outside the root, Range and ETag support.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "astrala/base/result.hpp"
#include "astrala/http/request.hpp"
#include "astrala/http/response.hpp"
#include "astrala/http/router.hpp"

namespace astrala::http {

// Content-Type for a file name by its extension (js, mjs, css, html, svg, woff2, json, png, webp, wasm, map, txt,
// ico, webmanifest — what static/ holds; text types with "; charset=utf-8" as Starlette sends them). Empty if the
// extension is not in the map.
[[nodiscard]] std::string_view content_type_for(std::string_view filename) noexcept;

struct FileOptions {
    std::string cache_control;    // empty = no Cache-Control header
    bool nosniff = true;
};

// Responds with an open regular file: ETag ("<mtime-ns hex>-<size hex>") and Last-Modified; If-None-Match /
// If-Modified-Since -> 304; one "bytes=" range -> 206 with Content-Range, an unsatisfiable one -> 416 with
// "Content-Range: bytes */<size>"; several ranges or a malformed Range header -> the whole file (200); If-Range
// that does not match -> the whole file. Errors: 404 if the file cannot be opened or is not a regular file.
[[nodiscard]] Result<Response> serve_file(const Request& request, const std::filesystem::path& path,
                                          std::string_view content_type, const FileOptions& options = {});
// Same, from an already open descriptor (takes ownership).
[[nodiscard]] Result<Response> serve_fd(const Request& request, Fd fd, std::string_view content_type,
                                        const FileOptions& options = {});

struct StaticOptions {
    std::string cache_control = "no-cache";   // server.py: /static/ revalidated with ETag (vendor: set by the app)
};

class StaticFiles {
public:
    // `root` must be an existing directory; it is resolved (realpath) once.
    [[nodiscard]] static Result<StaticFiles> open(const std::filesystem::path& root, StaticOptions options = {});
    // Serves `relative` (a normal-form path remainder such as "js/app.js"). 404 for: an empty path or a directory,
    // any segment starting with '.', an extension outside the map, anything that resolves outside the root.
    // 405 for methods other than GET/HEAD.
    [[nodiscard]] Result<Response> serve(const Request& request, std::string_view relative) const;
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

private:
    StaticFiles(std::filesystem::path root, StaticOptions o) : root_(std::move(root)), options_(std::move(o)) {}
    std::filesystem::path root_;
    StaticOptions options_;
};

// Registers GET (and HEAD) "<prefix>/{path:path}" serving `files` (as Starlette's app.mount("/static", ...)).
[[nodiscard]] Status mount_static(Router& router, std::string_view prefix, std::shared_ptr<const StaticFiles> files,
                                  RouteOptions options = {});

}   // namespace astrala::http
