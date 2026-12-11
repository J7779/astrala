// File responses and the static directory. Python reference: starlette.staticfiles.StaticFiles and
// starlette.responses.FileResponse (ETag/Last-Modified, 304, Range -> 206/416), Python's mimetypes for the content
// types of what static/ holds, server.py's guard (Cache-Control for /static/, nosniff via security.apply_headers).
#include "astrala/http/static_files.hpp"

#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <array>
#include <charconv>
#include <climits>
#include <cstdlib>
#include <format>
#include <utility>

#include "fileio.hpp"

namespace astrala::http {

namespace {

struct Mime {
    std::string_view ext;
    std::string_view type;
};
constexpr std::array<Mime, 15> kMime{{
    {"js", "text/javascript; charset=utf-8"},
    {"mjs", "text/javascript; charset=utf-8"},
    {"css", "text/css; charset=utf-8"},
    {"html", "text/html; charset=utf-8"},
    {"svg", "image/svg+xml"},
    {"woff2", "font/woff2"},
    {"json", "application/json"},
    {"png", "image/png"},
    {"webp", "image/webp"},
    {"wasm", "application/wasm"},
    {"map", "application/json"},
    {"txt", "text/plain; charset=utf-8"},
    {"ico", "image/x-icon"},
    {"webmanifest", "application/manifest+json"},
    {"woff", "font/woff"},
}};

Result<std::uint64_t> parse_u64(std::string_view s) {
    if (s.empty() || s.size() > 19) return fail("parse", "bad number");
    std::uint64_t v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size()) return fail("parse", "bad number");
    return v;
}

struct Range {
    std::uint64_t first = 0;
    std::uint64_t last = 0;
};
enum class RangeResult { none, ok, unsatisfiable };

// One "bytes=" range; several ranges or bad syntax -> none (serve everything).
RangeResult parse_range(std::string_view h, std::uint64_t size, Range& out) {
    constexpr std::string_view unit = "bytes=";
    if (h.size() < unit.size() || !iequals(h.substr(0, unit.size()), unit)) return RangeResult::none;
    std::string_view spec = h.substr(unit.size());
    while (!spec.empty() && spec.front() == ' ') spec.remove_prefix(1);
    while (!spec.empty() && spec.back() == ' ') spec.remove_suffix(1);
    if (spec.find(',') != std::string_view::npos) return RangeResult::none;
    const auto dash = spec.find('-');
    if (dash == std::string_view::npos) return RangeResult::none;
    const auto a = spec.substr(0, dash);
    const auto b = spec.substr(dash + 1);
    if (a.empty()) {
        auto n = parse_u64(b);
        if (!n) return RangeResult::none;
        if (*n == 0 || size == 0) return RangeResult::unsatisfiable;
        out.first = size - std::min(*n, size);
        out.last = size - 1;
        return RangeResult::ok;
    }
    auto first = parse_u64(a);
    if (!first) return RangeResult::none;
    std::uint64_t last = 0;
    if (b.empty()) {
        last = size == 0 ? 0 : size - 1;
    } else {
        auto l = parse_u64(b);
        if (!l || *l < *first) return RangeResult::none;
        last = std::min(*l, size == 0 ? 0 : size - 1);
    }
    if (*first >= size) return RangeResult::unsatisfiable;
    out.first = *first;
    out.last = last;
    return RangeResult::ok;
}

bool etag_matches(std::string_view list, std::string_view etag, bool weak) {
    if (list == "*") return true;
    auto strip_weak = [](std::string_view t) { return t.starts_with("W/") ? t.substr(2) : t; };
    while (!list.empty()) {
        const auto comma = list.find(',');
        auto item = list.substr(0, comma);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.remove_prefix(1);
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) item.remove_suffix(1);
        if (weak ? strip_weak(item) == strip_weak(etag) : item == etag) return true;
        if (comma == std::string_view::npos) break;
        list.remove_prefix(comma + 1);
    }
    return false;
}

}   // namespace

std::string_view content_type_for(std::string_view filename) noexcept {
    const auto slash = filename.rfind('/');
    const auto base = slash == std::string_view::npos ? filename : filename.substr(slash + 1);
    const auto dot = base.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return {};
    const auto ext = base.substr(dot + 1);
    for (const auto& m : kMime) {
        if (iequals(m.ext, ext)) return m.type;
    }
    return {};
}

Result<Response> serve_fd(const Request& request, Fd fd, std::string_view content_type, const FileOptions& options) {
    fileio::FileStat st;
    if (!fd.valid() || !fileio::stat_fd(fd.get(), st) || !st.regular) return fail("not_found", "Not Found", 404);
    const auto size = st.size;
    const auto mtime_ns = static_cast<std::uint64_t>(st.mtime_sec) * 1'000'000'000ull +
                          static_cast<std::uint64_t>(st.mtime_nsec);
    const std::string etag = std::format("\"{:x}-{:x}\"", mtime_ns, size);
    const std::string last_modified = http_date(st.mtime_sec);

    auto common = [&](Response& r) {
        r.header("ETag", etag);
        r.header("Last-Modified", last_modified);
        r.header("Accept-Ranges", "bytes");
        if (options.nosniff) r.header("X-Content-Type-Options", "nosniff");
        if (!options.cache_control.empty()) r.header("Cache-Control", options.cache_control);
    };

    // Conditional GET
    bool not_modified = false;
    if (const auto inm = request.header("if-none-match")) {
        not_modified = etag_matches(*inm, etag, true);
    } else if (const auto ims = request.header("if-modified-since")) {
        if (auto t = parse_http_date(*ims); t && st.mtime_sec <= *t) not_modified = true;
    }
    if (not_modified && (request.method() == "GET" || request.method() == "HEAD")) {
        Response r(304);
        common(r);
        return r;
    }

    Range range;
    RangeResult rr = RangeResult::none;
    if (const auto rh = request.header("range"); rh && (request.method() == "GET" || request.method() == "HEAD")) {
        bool if_range_ok = true;
        if (const auto ir = request.header("if-range")) {
            if (ir->starts_with("\"") || ir->starts_with("W/")) {
                if_range_ok = *ir == etag;   // strong comparison
            } else {
                auto t = parse_http_date(*ir);
                if_range_ok = t && *t == st.mtime_sec;
            }
        }
        if (if_range_ok) rr = parse_range(*rh, size, range);
    }
    if (rr == RangeResult::unsatisfiable) {
        Response r(416);
        common(r);
        r.header("Content-Range", std::format("bytes */{}", size));
        return r;
    }
    if (rr == RangeResult::ok) {
        const std::uint64_t len = range.last - range.first + 1;
        Response r = Response::file(FileBody{std::move(fd), range.first, len}, content_type, 206);
        common(r);
        r.header("Content-Range", std::format("bytes {}-{}/{}", range.first, range.last, size));
        return r;
    }
    Response r = Response::file(FileBody{std::move(fd), 0, size}, content_type, 200);
    common(r);
    return r;
}

Result<Response> serve_file(const Request& request, const std::filesystem::path& path, std::string_view content_type,
                            const FileOptions& options) {
    Fd fd(fileio::open_read(path, false));
    if (!fd.valid()) return fail("not_found", "Not Found", 404);
    return serve_fd(request, std::move(fd), content_type, options);
}

Result<StaticFiles> StaticFiles::open(const std::filesystem::path& root, StaticOptions options) {
#if ASTRALA_WINDOWS
    auto final_root = fileio::final_path(root);   // every link resolved (the realpath twin)
    if (!final_root) return fail("not_found", "Static root does not exist.");
    std::filesystem::path real = std::move(*final_root);
#else
    std::array<char, PATH_MAX + 1> buf{};
    if (::realpath(root.c_str(), buf.data()) == nullptr) return fail("not_found", "Static root does not exist.");
    std::filesystem::path real(std::string(buf.data(), ::strnlen(buf.data(), buf.size())));
#endif
    std::error_code ec;
    if (!std::filesystem::is_directory(real, ec)) return fail("invalid", "Static root is not a directory.");
    return StaticFiles(std::move(real), std::move(options));
}

Result<Response> StaticFiles::serve(const Request& request, std::string_view relative) const {
    if (request.method() != "GET" && request.method() != "HEAD") return fail("method", "Method Not Allowed", 405);
    if (request.path_has_encoded_separator()) return fail("not_found", "Not Found", 404);
    while (relative.starts_with('/')) relative.remove_prefix(1);
    if (relative.find('%') != std::string_view::npos && (relative.find("%2F") != std::string_view::npos ||
                                                         relative.find("%5C") != std::string_view::npos)) {
        return fail("not_found", "Not Found", 404);   // a kept-encoded separator never reaches the file system
    }
    if (relative.empty() || relative.ends_with('/')) return fail("not_found", "Not Found", 404);
    std::string_view rest = relative;
    while (!rest.empty()) {
        const auto slash = rest.find('/');
        const auto seg = rest.substr(0, slash);
        if (seg.empty() || seg.front() == '.' || seg.find('\\') != std::string_view::npos ||
            seg.find('\0') != std::string_view::npos) {
            return fail("not_found", "Not Found", 404);
        }
        if (slash == std::string_view::npos) break;
        rest.remove_prefix(slash + 1);
    }
#if ASTRALA_WINDOWS
    // UTF-8 names; no stream ("a:b"), device (CON, NUL, ...) or trailing-dot/space component. The file is opened
    // first and the path of the handle, every link resolved, must be below the root: the check is on what was opened.
    const std::filesystem::path rel(std::u8string(reinterpret_cast<const char8_t*>(relative.data()), relative.size()));
    if (fileio::has_special_component(rel)) return fail("not_found", "Not Found", 404);
    auto full = root_ / rel;
    full.make_preferred();   // the root is a \\?\ path: no separator conversion happens below it
    Fd fd(fileio::open_read(full, false));
    if (!fd.valid()) return fail("not_found", "Not Found", 404);
    const auto final_file = fileio::final_path(fd.get());
    if (!final_file || !final_file->native().starts_with(root_.native() + L"\\")) return fail("not_found", "Not Found", 404);
    const auto real_u8 = final_file->generic_u8string();
    const auto ctype = content_type_for(std::string_view(reinterpret_cast<const char*>(real_u8.data()), real_u8.size()));
    if (ctype.empty()) return fail("not_found", "Not Found", 404);
#else
    const std::filesystem::path candidate = root_ / std::filesystem::path(std::string(relative));
    std::array<char, PATH_MAX + 1> buf{};
    if (::realpath(candidate.c_str(), buf.data()) == nullptr) return fail("not_found", "Not Found", 404);
    const std::string real(buf.data(), ::strnlen(buf.data(), buf.size()));
    const std::string prefix = root_.string() + "/";
    if (!real.starts_with(prefix)) return fail("not_found", "Not Found", 404);   // a symlink leading outside
    const auto ctype = content_type_for(real);
    if (ctype.empty()) return fail("not_found", "Not Found", 404);
    // The resolved path has no symlinks; O_NOFOLLOW refuses one swapped in for the last component since.
    Fd fd(fileio::open_read(real, true));
    if (!fd.valid()) return fail("not_found", "Not Found", 404);
#endif
    return serve_fd(request, std::move(fd), ctype, FileOptions{options_.cache_control, true});
}

Status mount_static(Router& router, std::string_view prefix, std::shared_ptr<const StaticFiles> files,
                    RouteOptions options) {
    if (!files) return fail("invalid", "No static files.");
    std::string p(prefix);
    while (p.ends_with('/')) p.pop_back();
    return router.get(p + "/{path:path}",
                      [files](Request& r) -> Result<Response> { return files->serve(r, r.path_param("path")); },
                      std::move(options));
}

}   // namespace astrala::http
