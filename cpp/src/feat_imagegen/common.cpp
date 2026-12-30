// Python matched: astrala/media.py (_safe_user, MEDIA_TYPES, ID_RE, save_file, find_file, sniff_image, user_bytes,
// check_storage, input_image_too_big, job_limit, JOB_LIMITS, timeout_message, ENGINE_REASONS, engine_failure,
// track_child, untrack_child, reap_strays, _alive, _is_astrala), astrala/imagegen.py (png_size).
#include "common.hpp"

#include <fcntl.h>
#include <signal.h>
#if ASTRALA_WINDOWS
#include <windows.h>
// after windows.h:
#include <io.h>
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

#include "astrala/base/encoding.hpp"
#include "astrala/base/pathsep.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/media/image.hpp"
#include "astrala/media/sniff.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/proc/process.hpp"

namespace astrala::feat_imagegen {

namespace {
constexpr std::pair<std::string_view, std::string_view> kMediaTypes[] = {
    {"png", "image/png"}, {"jpg", "image/jpeg"}, {"webp", "image/webp"}, {"wav", "audio/wav"},
    {"mp3", "audio/mpeg"}, {"webm", "video/webm"}};

std::span<const std::uint8_t> bytes_of(std::string_view s) noexcept {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};   // C API boundary: byte view of text
}

// ps -o <field>= -p pid (a fixed program and fixed arguments, no shell).
#if ASTRALA_WINDOWS
long long self_pid() { return static_cast<long long>(::_getpid()); }
#else
long long self_pid() { return static_cast<long long>(::getpid()); }

std::string ps_field(pid_t pid, std::string_view field) {
    proc::SpawnOptions o;
    o.argv = {"/bin/ps", "-o", std::format("{}=", field), "-p", std::to_string(pid)};
    o.env = proc::Environment::engine();
    auto r = proc::run_capture(o, proc::CaptureLimits{.timeout = std::chrono::seconds(5)});
    if (!r) return {};
    return strip(r->head);
}

bool alive(pid_t pid) {
    if (pid <= 1) return false;
    if (::kill(pid, 0) != 0) return errno == EPERM;
    return ps_field(pid, "stat").find('Z') == std::string::npos;
}

bool is_astrala(pid_t pid) {
    const std::string c = ps_field(pid, "command");
    return c.find("server.py") != std::string::npos || lower(c).find("astrala") != std::string::npos ||
           c.find("uvicorn") != std::string::npos;
}
#endif

std::mutex g_re_mu;   // guards g_re (pattern cache; entries are never removed, so references stay valid)
std::map<std::pair<std::string, bool>, PyRe>& re_cache() {
    static std::map<std::pair<std::string, bool>, PyRe> m;
    return m;
}
}   // namespace

// ------------------------------------------------------------------------------------------------ utilities
double now() noexcept {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

double pround(double x, int digits) noexcept {
    if (!std::isfinite(x)) return x;
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof buf, x, std::chars_format::fixed, digits + 6);
    if (r.ec != std::errc{}) return x;
    // Python rounds the exact binary value half to even; format with the exact digits and round that.
    const double scale = std::pow(10.0, digits);
    const double v = x * scale;
    double fl = std::floor(v);
    const double diff = v - fl;
    if (diff > 0.5 || (diff == 0.5 && std::fmod(fl, 2.0) != 0.0)) fl += 1.0;
    return fl / scale;
}

std::string fmt_g(double v) {
    if (std::isnan(v)) return "nan";
    if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
    std::string s = std::format("{:g}", v);
    // C++ {:g} drops the exponent's leading zero pad differently: Python prints e+06, C++ also e+06. Keep.
    return s;
}

std::string py_str(const Json& v) {
    if (v.is_null()) return {};
    if (v.is_string()) return v.str();
    if (v.is_bool()) return v.bool_or(false) ? "True" : "False";
    if (v.is_int()) return std::to_string(v.int_or(0));
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (std::isfinite(d) && d == std::floor(d) && std::fabs(d) < 1e16) return std::format("{:.1f}", d);
        return std::format("{}", d);
    }
    return v.dump();
}

namespace {
std::optional<double> parse_float_text(std::string_view s) {
    const std::string t = strip(s);
    if (t.empty()) return std::nullopt;
    std::string_view x = t;
    if (x.front() == '+') x.remove_prefix(1);
    std::string low = lower(x);
    std::erase(low, '_');
    double out = 0;
    const auto r = std::from_chars(low.data(), low.data() + low.size(), out);
    if (r.ec != std::errc{} || r.ptr != low.data() + low.size()) {
        if (low == "inf" || low == "infinity") return HUGE_VAL;
        if (low == "-inf" || low == "-infinity") return -HUGE_VAL;
        return std::nullopt;
    }
    return out;
}
}   // namespace

std::optional<std::int64_t> py_int(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9.2e18) return std::nullopt;
        return static_cast<std::int64_t>(std::trunc(d));
    }
    if (v.is_string()) {
        std::string t = strip(v.str());
        if (!t.empty() && t.front() == '+') t.erase(0, 1);
        if (t.empty() || t.front() == '_' || t.back() == '_' || t.find("__") != std::string::npos) return std::nullopt;
        std::erase(t, '_');
        std::int64_t out = 0;
        const auto r = std::from_chars(t.data(), t.data() + t.size(), out);
        if (r.ec != std::errc{} || r.ptr != t.data() + t.size()) return std::nullopt;
        return out;
    }
    return std::nullopt;
}

std::optional<double> py_float(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1.0 : 0.0;
    if (v.is_number()) return v.double_or(0);
    if (v.is_string()) return parse_float_text(v.str());
    return std::nullopt;
}

bool none_or_empty(const Json& v) noexcept { return v.is_null() || (v.is_string() && v.str().empty()); }

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::string strip(std::string_view s) {
    auto ws_at_front = [](std::string_view t) -> std::size_t {
        if (t.empty()) return 0;
        const auto c = static_cast<unsigned char>(t.front());
        if (c == ' ' || (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x1f)) return 1;
        if (t.starts_with("\xc2\xa0") || t.starts_with("\xc2\x85")) return 2;
        if (t.starts_with("\xe3\x80\x80") || t.starts_with("\xe2\x80\xa8") || t.starts_with("\xe2\x80\xa9")) return 3;
        if (t.size() >= 3 && t[0] == '\xe2' && t[1] == '\x80' && static_cast<unsigned char>(t[2]) >= 0x80 &&
            static_cast<unsigned char>(t[2]) <= 0x8a)
            return 3;
        return 0;
    };
    auto ws_at_back = [](std::string_view t) -> std::size_t {
        if (t.empty()) return 0;
        const auto c = static_cast<unsigned char>(t.back());
        if (c == ' ' || (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x1f)) return 1;
        if (t.ends_with("\xc2\xa0") || t.ends_with("\xc2\x85")) return 2;
        if (t.ends_with("\xe3\x80\x80") || t.ends_with("\xe2\x80\xa8") || t.ends_with("\xe2\x80\xa9")) return 3;
        if (t.size() >= 3 && t[t.size() - 3] == '\xe2' && t[t.size() - 2] == '\x80' &&
            static_cast<unsigned char>(t.back()) >= 0x80 && static_cast<unsigned char>(t.back()) <= 0x8a)
            return 3;
        return 0;
    };
    while (std::size_t n = ws_at_front(s)) s.remove_prefix(n);
    while (std::size_t n = ws_at_back(s)) s.remove_suffix(n);
    return std::string(s);
}

std::size_t char_len(std::string_view s) noexcept {
    std::size_t n = 0;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xe ? 3 : (c >> 3) == 0x1e ? 4 : 1;
        if (len > 1) {
            if (i + len > s.size()) len = 1;
            else
                for (std::size_t k = 1; k < len; ++k)
                    if ((static_cast<unsigned char>(s[i + k]) & 0xc0) != 0x80) { len = 1; break; }
        }
        i += len;
        ++n;
    }
    return n;
}

bool id_chars(std::string_view s, std::size_t lo, std::size_t hi) noexcept {
    if (s.size() < lo || s.size() > hi) return false;
    return std::ranges::all_of(s, [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

std::string token(std::size_t nbytes) { return ids::token_urlsafe(nbytes); }

std::int64_t random_seed() {
    // randbelow(2**31 - 1): rejection sampling on 31 random bits.
    for (;;) {
        const std::string b = ids::random_bytes(4);
        std::uint32_t v = 0;
        for (char c : b) v = (v << 8) | static_cast<unsigned char>(c);
        v &= 0x7fffffffU;
        if (v < 0x7fffffffU) return static_cast<std::int64_t>(v);
    }
}

std::string path_name(std::string_view p) {
    const auto i = astrala::text::last_separator(p);
    return std::string(i == std::string_view::npos ? p : p.substr(i + 1));
}

std::string path_stem(std::string_view p) {
    std::string n = path_name(p);
    const auto i = n.rfind('.');
    if (i == std::string::npos || i == 0) return n;
    return n.substr(0, i);
}

std::string path_parent(std::string_view p) {
    const auto i = astrala::text::last_separator(p);
    if (i == std::string_view::npos) return ".";
    if (i == 0) return "/";
    return std::string(p.substr(0, i));
}

// ------------------------------------------------------------------------------------------------ PyRe
namespace {
// Top-level '|' split (outside groups and classes, not escaped).
std::vector<std::string> split_alternatives(std::string_view p) {
    std::vector<std::string> out;
    int depth = 0;
    bool in_class = false;
    std::size_t start = 0;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const char c = p[i];
        if (c == '\\') { ++i; continue; }
        if (in_class) { if (c == ']') in_class = false; continue; }
        if (c == '[') { in_class = true; if (i + 1 < p.size() && p[i + 1] == ']') ++i; continue; }
        if (c == '(') ++depth;
        else if (c == ')') --depth;
        else if (c == '|' && depth == 0) { out.emplace_back(p.substr(start, i - start)); start = i + 1; }
    }
    out.emplace_back(p.substr(start));
    return out;
}

// Position of a top-level "(?!" and of its closing ')', if any.
std::optional<std::pair<std::size_t, std::size_t>> find_lookahead(std::string_view p) {
    int depth = 0;
    bool in_class = false;
    std::optional<std::size_t> open;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const char c = p[i];
        if (c == '\\') { ++i; continue; }
        if (in_class) { if (c == ']') in_class = false; continue; }
        if (c == '[') { in_class = true; if (i + 1 < p.size() && p[i + 1] == ']') ++i; continue; }
        if (c == '(') {
            if (depth == 0 && p.substr(i).starts_with("(?!")) open = i;
            ++depth;
        } else if (c == ')') {
            --depth;
            if (depth == 0 && open) return std::pair{*open, i};
        }
    }
    return std::nullopt;
}

std::optional<textlib::Regex> compile(std::string_view p, bool icase) {
    auto r = textlib::Regex::compile(p, {.flags = icase ? unsigned{textlib::kIgnoreCase} : 0U});
    if (!r) return std::nullopt;
    return std::move(*r);
}

bool hit(const Result<std::optional<textlib::Match>>& r) { return r && r->has_value(); }
}   // namespace

PyRe PyRe::make(std::string_view pattern, bool ignore_case) {
    PyRe out;
    out.pattern_ = std::string(pattern);
    out.ok_ = true;
    for (const std::string& alt : split_alternatives(pattern)) {
        Alt a;
        if (auto la = find_lookahead(alt)) {
            const std::string pre = alt.substr(0, la->first);
            const std::string neg = alt.substr(la->first + 3, la->second - la->first - 3);
            const std::string post = alt.substr(la->second + 1);
            a.whole = compile(pre + post, ignore_case);
            a.pre = compile(pre, ignore_case);
            a.neg = compile(neg, ignore_case);
            a.post = compile(post, ignore_case);
            if (!a.whole || !a.pre || !a.neg || !a.post) out.ok_ = false;
        } else {
            a.plain = compile(alt, ignore_case);
            if (!a.plain) out.ok_ = false;
        }
        out.alts_.push_back(std::move(a));
    }
    return out;
}

bool PyRe::search(std::string_view text) const {
    if (!ok_) return false;
    for (const Alt& a : alts_) {
        if (a.plain) {
            if (hit(a.plain->search(text))) return true;
            continue;
        }
        if (!hit(a.whole->search(text))) continue;   // necessary: PRE then POST somewhere
        for (std::size_t s = 0; s <= text.size(); ++s) {
            if (!hit(a.pre->match(text, s))) continue;
            for (std::size_t e = s; e <= text.size(); ++e) {
                if (!hit(a.pre->fullmatch(text, s, e))) continue;
                if (hit(a.neg->match(text, e))) continue;
                if (hit(a.post->match(text, e))) return true;
            }
        }
    }
    return false;
}

const PyRe& re_of(std::string_view pattern, bool ignore_case) {
    std::lock_guard lock(g_re_mu);
    auto& m = re_cache();
    auto key = std::pair{std::string(pattern), ignore_case};
    auto it = m.find(key);
    if (it == m.end()) it = m.emplace(key, PyRe::make(pattern, ignore_case)).first;
    return it->second;
}

bool re_search(std::string_view pattern, std::string_view text, bool ignore_case) {
    return re_of(pattern, ignore_case).search(text);
}

// ------------------------------------------------------------------------------------------------ media files
std::string safe_user(std::string_view user_in) {
    const std::string u = user_in.empty() ? std::string("owner") : std::string(user_in);
    const bool ok = !u.empty() && u.size() <= 80 && u != "." && u != ".." && std::ranges::all_of(u, [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
               c == '-';
    });
    if (ok) return u;
    crypto::Sha256 h;
    h.update(u);
    const auto d = h.finish();
    std::string raw(d.size(), '\0');
    for (std::size_t i = 0; i < d.size(); ++i) raw[i] = static_cast<char>(d[i]);
    return "u-" + encoding::hex_encode(raw).substr(0, 24);
}

std::span<const std::pair<std::string_view, std::string_view>> media_types() noexcept { return kMediaTypes; }

std::optional<std::string_view> media_type(std::string_view ext) noexcept {
    for (const auto& [e, t] : kMediaTypes)
        if (e == ext) return t;
    return std::nullopt;
}

bool valid_file_id(std::string_view fid) noexcept { return id_chars(fid, 16, 64); }

namespace {
Status write_new_file(const stdfs::path& path, std::string_view data) {
    std::error_code ec;
    stdfs::create_directories(path.parent_path(), ec);
    if (ec) return fail("io", std::format("Cannot create {}.", path.parent_path().filename().string()), 500);
#if ASTRALA_WINDOWS
    (void)fs::set_mode(path.parent_path(), 0700);
    auto f = fs::open_beneath(path.parent_path(), path.filename().string(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (!f) return fail("io", "Cannot write the file.", 500);
    if (!f->write_all(data)) {
        f->reset();
        stdfs::remove(path, ec);
        return fail("io", "Cannot write the file.", 500);
    }
    return {};
#else
    ::chmod(path.parent_path().c_str(), 0700);
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return fail("io", "Cannot write the file.", 500);
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            ::close(fd);
            ::unlink(path.c_str());
            return fail("io", "Cannot write the file.", 500);
        }
        off += static_cast<std::size_t>(n);
    }
    if (::close(fd) != 0) return fail("io", "Cannot write the file.", 500);
    return {};
#endif
}
}   // namespace

Result<std::string> save_file(const stdfs::path& data, std::string_view user, std::string_view bytes, std::string_view ext) {
    if (!media_type(ext)) return fail("invalid", std::format("Refusing to store a .{} file.", ext), 400);
    const stdfs::path dir = data / "media" / safe_user(user);
    const std::string fid = token(18);
    if (auto st = write_new_file(dir / std::format("{}.{}", fid, ext), bytes); !st) return std::unexpected(st.error());
    return fid;
}

std::optional<std::pair<stdfs::path, std::string>> find_file(const stdfs::path& data, std::string_view user,
                                                           std::string_view fid) {
    if (!valid_file_id(fid)) return std::nullopt;
    const stdfs::path dir = data / "media" / safe_user(user);
    for (const auto& [ext, ctype] : kMediaTypes) {
        const stdfs::path f = dir / std::format("{}.{}", fid, ext);
#if ASTRALA_WINDOWS
        const DWORD a = ::GetFileAttributesW(f.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) == 0)
            return std::pair{f, std::string(ctype)};
#else
        struct stat st {};
        if (::lstat(f.c_str(), &st) == 0 && S_ISREG(st.st_mode)) return std::pair{f, std::string(ctype)};
#endif
    }
    return std::nullopt;
}

void remove_file(const stdfs::path& data, std::string_view user, std::string_view fid) noexcept {
    if (fid.empty()) return;
    if (auto hit = find_file(data, user, fid)) {
        std::error_code ec;
        stdfs::remove(hit->first, ec);
    }
}

Result<std::string> read_regular(const stdfs::path& path, std::size_t max) {
#if ASTRALA_WINDOWS
    auto f = fs::open_beneath(path.parent_path(), path.filename().string(), O_RDONLY);   // a reparse point is refused
    if (!f) return fail("not_found", "No such file", 404);
    const auto h = reinterpret_cast<HANDLE>(::_get_osfhandle(f->get()));   // C API boundary
    BY_HANDLE_FILE_INFORMATION info{};
    if (h == INVALID_HANDLE_VALUE || ::GetFileInformationByHandle(h, &info) == FALSE ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 || ::GetFileType(h) != FILE_TYPE_DISK)
        return fail("not_found", "No such file", 404);
    if (((static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow) > max)
        return fail("limit", "The file is too large.", 413);
    auto out = f->read_all(max);
    if (!out) return fail("limit", "The file is too large.", 413);
    return out;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return fail("not_found", "No such file", 404);
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return fail("not_found", "No such file", 404);
    }
    if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > max) {
        ::close(fd);
        return fail("limit", "The file is too large.", 413);
    }
    std::string out(static_cast<std::size_t>(st.st_size), '\0');
    std::size_t off = 0;
    while (off < out.size()) {
        const ssize_t n = ::read(fd, out.data() + off, out.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        off += static_cast<std::size_t>(n);
    }
    ::close(fd);
    out.resize(off);
    return out;
#endif
}

std::uint64_t user_bytes(const stdfs::path& data, std::string_view user) {
    std::uint64_t total = 0;
    const std::string su = safe_user(user);
    for (const stdfs::path& root : {data / "media" / su, data / "audiogen" / "voices" / su}) {
        std::error_code ec;
        if (!stdfs::is_directory(root, ec)) continue;
        for (stdfs::recursive_directory_iterator it(root, stdfs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (it->is_regular_file(e2)) {
                const auto sz = it->file_size(e2);
                if (!e2) total += sz;
            }
        }
    }
    return total;
}

Status check_storage(app::Services& svc, std::string_view user) {
    if (!svc.config().is_server()) return {};
    const Json s = settings_of(svc);
    double cap = static_cast<double>(kStorageMbDefault);
    if (const Json* v = s.find("media_storage_mb"); v != nullptr) cap = py_float(*v).value_or(static_cast<double>(kStorageMbDefault));
    if (cap > 0 && static_cast<double>(user_bytes(stdfs::path(svc.paths().data), user)) >= cap * 1048576.0)
        return fail("storage", std::format("Your stored images, videos, 3D models and audio use more than {} GB. "
                                           "Delete some on the Create page first.", fmt_g(cap / 1024)), 507);
    return {};
}

Result<std::string> sniff_image(std::string_view data) {
    if (auto k = media::sniff_image_media(bytes_of(data))) return std::string(*k);
    return fail("bad_gateway", "The image endpoint returned something that is not a PNG, JPEG or WebP image.", 502);
}

std::optional<std::string> input_image_too_big(std::string_view data, std::uint32_t max_side) {
    media::ImageLimits lim;
    lim.max_side = 1u << 30;
    lim.max_pixels = ~std::uint64_t{0};
    lim.max_bytes = data.size() + 1;
    lim.min_side = 0;
    auto info = media::probe_image(bytes_of(data), lim);
    if (!info) return std::string("The picture could not be read.");
    const auto w = info->width, h = info->height;
    if (w < 1 || h < 1 || w > max_side || h > max_side)
        return std::format("The picture is {}x{} pixels; at most {} per side.", w, h, max_side);
    return std::nullopt;
}

std::optional<std::pair<std::int64_t, std::int64_t>> png_size(std::string_view d) noexcept {
    if (d.size() < 24 || d.substr(0, 8) != std::string_view("\x89PNG\r\n\x1a\n", 8) || d.substr(12, 4) != "IHDR")
        return std::nullopt;
    auto be = [&](std::size_t i) {
        return (std::int64_t{static_cast<unsigned char>(d[i])} << 24) | (std::int64_t{static_cast<unsigned char>(d[i + 1])} << 16) |
               (std::int64_t{static_cast<unsigned char>(d[i + 2])} << 8) | std::int64_t{static_cast<unsigned char>(d[i + 3])};
    };
    return std::pair{be(16), be(20)};
}

// ------------------------------------------------------------------------------------------------ jobs
Json settings_of(app::Services& svc) {
    Json s = svc.settings().settings();
    if (!s.is_object()) s = Json::object();
    const std::pair<std::string_view, Json> defaults[] = {
        {"imagegen_tokens_per_image", Json(1000)}, {"imagegen_daily_images", Json(0)},
        {"videogen_daily_videos", Json(0)}, {"videogen_tokens_per_video", Json(5000)},
        {"media_image_model", Json("")}, {"media_storage_mb", Json(kStorageMbDefault)},
        {"generation_max_seconds_image", Json(0)}, {"generation_max_seconds_video", Json(0)},
        {"generation_max_seconds_audio", Json(0)},
    };
    for (const auto& [k, v] : defaults)
        if (!s.contains(k)) s.set(k, v);
    return s;
}

std::int64_t setting_int(const Json& settings, std::string_view key) {
    const Json& v = settings[key];
    if (!v.truthy()) return 0;
    return py_int(v).value_or(0);
}

double job_limit(const Json& settings, std::string_view kind) {
    double v = 0;
    if (const Json* x = settings.find(std::format("generation_max_seconds_{}", kind)); x != nullptr && x->truthy())
        v = py_float(*x).value_or(0);
    if (v > 0 && std::isfinite(v)) return v;
    if (kind == "image") return kJobLimitImage;
    if (kind == "video") return kJobLimitVideo;
    if (kind == "3d") return kJobLimit3d;
    if (kind == "audio") return kJobLimitAudio;
    return 3600;
}

std::string timeout_message(double limit) {
    // f"{limit / 60:.0f}": round half to even, as Python's formatting of the binary value.
    return std::format("The job took longer than the limit of {:.0f} min and was stopped.", limit / 60);
}

std::string engine_failure(std::string_view what, std::optional<int> rc, std::string_view line_in,
                           std::optional<std::string>& detail, app::Log* log) {
    std::string line = strip(line_in);
    if (char_len(line) > kEngineLineMax) {
        std::size_t n = 0, i = 0;
        for (; i < line.size() && n < kEngineLineMax; ++n) {
            const auto c = static_cast<unsigned char>(line[i]);
            i += c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xe ? 3 : (c >> 3) == 0x1e ? 4 : 1;
        }
        line.resize(std::min(i, line.size()));
    }
    if (!line.empty() && log != nullptr)
        log->write(app::LogLevel::warning, "astrala.media",
                   std::format("{} failed (code {}): {}", what, rc ? std::to_string(*rc) : std::string("None"), line));
    detail = line.empty() ? std::nullopt : std::optional<std::string>(line);
    std::string reason;
    if (re_search(R"(out of memory|\bOOM\b|MemoryError|insufficient memory)", line, true))
        reason = "The machine ran out of memory.";
    else if (re_search(R"(no such file|not found|cannot open|can not (?:open|found)|failed to (?:open|load))", line, true))
        reason = "A model file could not be opened.";
    const std::string code = rc && *rc != 0 ? std::format(" with code {}", *rc) : std::string();
    return strip(std::format("The {} stopped{}. {}", what, code, reason));
}

void track_child(const stdfs::path& data, pid_t pid, std::string_view exe) noexcept {
    const stdfs::path dir = data / "runtime" / "gen";
    std::error_code ec;
    stdfs::create_directories(dir, ec);
    if (ec) return;
    std::string name = path_name(exe);
    if (name.size() > 80) name.resize(80);
    const Json j = Json::object({{"pid", Json(static_cast<long long>(pid))}, {"server", Json(self_pid())},
                                 {"exe", Json(name)}, {"started", Json(now())}});
    const stdfs::path f = dir / std::format("{}.json", pid);
    stdfs::remove(f, ec);
    (void)write_new_file(f, python_json_dumps(j));
}

void untrack_child(const stdfs::path& data, pid_t pid) noexcept {
    if (pid <= 0) return;
    std::error_code ec;
    stdfs::remove(data / "runtime" / "gen" / std::format("{}.json", pid), ec);
}

std::int64_t reap_strays(const stdfs::path& data, app::Log* log) {
    const stdfs::path dir = data / "runtime" / "gen";
    std::error_code ec;
    if (!stdfs::is_directory(dir, ec)) return 0;
    std::int64_t n = 0;
    std::vector<stdfs::path> files;
    for (const auto& e : stdfs::directory_iterator(dir, ec))
        if (e.path().extension() == ".json") files.push_back(e.path());
    for (const auto& f : files) {
        auto text = read_regular(f, 64 * 1024);
        auto j = text ? Json::parse(*text) : Result<Json>(std::unexpected(text.error()));
        auto pid = j ? py_int((*j)["pid"]) : std::nullopt;
        if (!j || !pid || !j->is_object()) {
            stdfs::remove(f, ec);
            continue;
        }
        const auto server = py_int((*j)["server"]).value_or(0);
        const std::string exe = py_str((*j)["exe"]);
#if ASTRALA_WINDOWS
        // Windows: every engine runs in a job object that ends it when the server that started it ends, so nothing is
        // left to stop; a pid alone (reused freely on Windows) is never enough to end a process. The record of an
        // earlier server is dropped.
        (void)log;
        if (server == self_pid() || (server > 0 && proc::pid_alive(static_cast<pid_t>(server)))) continue;
        stdfs::remove(f, ec);
        continue;
#else
        if (server == self_pid() || (server > 0 && alive(static_cast<pid_t>(server)) && is_astrala(static_cast<pid_t>(server))))
            continue;
        const auto p = static_cast<pid_t>(*pid);
        if (!exe.empty() && p > 1 && alive(p) && ::getpgid(p) == p && ps_field(p, "command").find(exe) != std::string::npos) {
            ::killpg(p, SIGTERM);
            for (int i = 0; i < 20 && alive(p); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (alive(p)) ::killpg(p, SIGKILL);
            ++n;
            if (log != nullptr)
                log->write(app::LogLevel::warning, "astrala.media",
                           std::format("stopped a generation process left by a previous server (pid {}, {})", p, exe));
        }
        stdfs::remove(f, ec);
#endif
    }
    return n;
}

// ------------------------------------------------------------------------------------------------ db rows
Result<std::optional<Json>> one_json(db::Database& db, std::string_view sql, std::initializer_list<db::Value> params) {
    auto r = db.one(sql, params);
    if (!r) return std::unexpected(r.error());
    if (!*r) return std::optional<Json>();
    auto j = db::to_json(**r, db::BlobPolicy::null);
    if (!j) return std::unexpected(j.error());
    return std::optional<Json>(std::move(*j));
}

Result<std::vector<Json>> query_json(db::Database& db, std::string_view sql, std::initializer_list<db::Value> params) {
    auto r = db.query(sql, params);
    if (!r) return std::unexpected(r.error());
    std::vector<Json> out;
    out.reserve(r->size());
    for (const auto& row : *r) {
        auto j = db::to_json(row, db::BlobPolicy::null);
        if (!j) return std::unexpected(j.error());
        out.push_back(std::move(*j));
    }
    return out;
}

db::Value to_value(const Json& v) {
    if (v.is_bool()) return db::Value(v.bool_or(false));
    if (v.is_int()) return db::Value(static_cast<long long>(v.int_or(0)));
    if (v.is_number()) return db::Value(v.double_or(0));
    if (v.is_string()) return db::Value(v.str());
    return db::Value();
}

}   // namespace astrala::feat_imagegen
