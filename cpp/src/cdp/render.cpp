// astrala::cdp::render — port of cpp/helpers/browser.py (render, on_route, available) and astrala/browser_tool.py
// (_launch: Chromium WITH its sandbox, never a quiet fallback to an unsandboxed browser).
#include "astrala/cdp/render.hpp"

#if !ASTRALA_WINDOWS
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <format>
#include <mutex>

#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "core.hpp"

namespace astrala::cdp::render {
namespace {

namespace fs = std::filesystem;
using clock = std::chrono::steady_clock;

// browser.py _NO_RETURN: hop-by-hop and length headers are never handed back to the browser.
constexpr std::array<std::string_view, 5> kNoReturn = {"content-encoding", "content-length", "transfer-encoding",
                                                        "connection", "keep-alive"};
constexpr std::size_t kMaxResponseHeaders = 128;

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string scheme_of(std::string_view url) {
    const auto colon = url.find(':');
    if (colon == std::string_view::npos) return {};
    return lower(url.substr(0, colon));
}

// Python's url[:200] (code points).
std::string head200(std::string_view s) { return clip_code_points(s, 200); }

#if ASTRALA_WINDOWS
bool root_user() { return false; }   // no root: the Chromium sandbox works for every Windows account
#else
bool root_user() { return ::geteuid() == 0; }
#endif

// Stats of one render (browser.py `stats`). Guarded by m: paused requests are decided on several workers.
struct Stats {
    std::mutex m;
    std::size_t requests = 0;
    std::size_t bytes = 0;
    std::vector<std::string> blocked;
    std::string landed;
    void block(std::string entry) {
        std::lock_guard lk(m);
        if (blocked.size() < 4 * kMaxBlocked) blocked.push_back(std::move(entry));
    }
};

// A file the core wrote for us: a regular file (never a symlink) directly or deeper inside tmpdir. Read at most
// kMaxResponseBytes, then removed. Errors are refusals.
Result<std::string> take_body(const fs::path& tmpdir, const Json& value) {
    if (!value.is_string() || value.str().empty() || value.str().size() > 4096) return fail("bad_request", "no body path");
    const fs::path p(value.str());
    std::error_code ec;
    const fs::path root = fs::canonical(tmpdir, ec);
    if (ec || !p.is_absolute()) return fail("bad_request", "path outside the temp directory");
    const fs::path parent = fs::canonical(p.parent_path(), ec);
    if (ec) return fail("bad_request", "path outside the temp directory");
    const auto rel = parent.lexically_relative(root);
    if (rel.empty() || *rel.begin() == "..") return fail("bad_request", "path outside the temp directory");
    const fs::path real = parent / p.filename();
#if ASTRALA_WINDOWS
    // (The browser never runs on Windows yet: Browser::launch is unavailable there.) No link followed.
    std::error_code sec;
    if (!fs::is_regular_file(fs::symlink_status(real, sec))) return fail("bad_request", "the body path is not a regular file");
    auto data = astrala::fs::read_file(real, kMaxResponseBytes, false);
    if (!data) return fail("bad_request", "the body file cannot be opened");
    fs::remove(real, sec);
    return std::move(*data);
#else
    const int fd = ::open(real.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return fail("bad_request", "the body file cannot be opened");
    struct stat st {};
    std::string body;
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        const auto want = std::min<std::uint64_t>(static_cast<std::uint64_t>(st.st_size), kMaxResponseBytes);
        body.resize(static_cast<std::size_t>(want));
        std::size_t got = 0;
        while (got < body.size()) {
            const ssize_t n = ::read(fd, body.data() + got, body.size() - got);
            if (n <= 0) break;
            got += static_cast<std::size_t>(n);
        }
        body.resize(got);
    } else {
        ::close(fd);
        return fail("bad_request", "the body path is not a regular file");
    }
    ::close(fd);
    (void)::unlink(real.c_str());
    return body;
#endif
}

// Writes a new private file (never replacing anything, no link followed); false on any failure, nothing left behind.
#if ASTRALA_WINDOWS
bool write_new_private(const fs::path& path, std::string_view data) {
    // (The browser never runs on Windows yet.) A temp name plus rename would replace; this refuses existing paths.
    std::error_code ec;
    if (fs::exists(fs::symlink_status(path, ec))) return false;
    return static_cast<bool>(astrala::fs::write_file_atomic(path, data));
}
#endif

}   // namespace

std::string clip_code_points(std::string_view text, std::size_t n, bool* truncated) {
    std::size_t cps = 0, i = 0;
    while (i < text.size() && cps < n) {
        const auto c = static_cast<unsigned char>(text[i]);
        const std::size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        i = std::min(text.size(), i + len);
        ++cps;
    }
    if (truncated) *truncated = i < text.size();
    return std::string(text.substr(0, i));
}

std::string strip(std::string_view s) {
    // Python str.isspace for the code points innerText can produce.
    auto space_at = [&](std::size_t i, bool backwards) -> std::size_t {   // returns byte length of a space, or 0
        auto is_ws = [](char32_t cp) {
            return cp == 0x20 || (cp >= 0x09 && cp <= 0x0D) || (cp >= 0x1C && cp <= 0x1F) || cp == 0x85 ||
                   cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 ||
                   cp == 0x202F || cp == 0x205F || cp == 0x3000;
        };
        std::size_t start = i;
        if (backwards) {
            while (start > 0 && (static_cast<unsigned char>(s[start]) & 0xC0) == 0x80) --start;
        }
        const auto c = static_cast<unsigned char>(s[start]);
        std::size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (len == 0 || start + len > s.size()) return 0;
        char32_t cp = len == 1 ? c : c & (0xFF >> (len + 1));
        for (std::size_t k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[start + k]) & 0x3F);
        if (backwards && start + len != i + 1) return 0;
        return is_ws(cp) ? len : 0;
    };
    std::size_t b = 0, e = s.size();
    while (b < e) {
        const std::size_t l = space_at(b, false);
        if (l == 0) break;
        b += l;
    }
    while (e > b) {
        const std::size_t l = space_at(e - 1, true);
        if (l == 0) break;
        e -= l;
    }
    return std::string(s.substr(b, e - b));
}

Json available(const FindOptions& find) {
    if (root_user()) {
        return Json::object({{"available", false},
                             {"detail", "Astrala runs as root, where Chromium cannot use its sandbox: the browser tool "
                                        "is unavailable."}});
    }
    auto f = find_browser(find);
    if (!f) return Json::object({{"available", false}, {"detail", f.error().message}});
    return Json::object({{"available", true}, {"detail", ""},
                         {"sandbox", Json::object({{"sandbox", true}, {"note", ""}})}});
}

Result<Json> render(const Host& host, const Json& p) {
    const Json& url_j = p["url"];
    if (!url_j.is_string() || url_j.str().empty() || url_j.str().size() > kMaxUrl) {
        return fail("bad_request", "expected a URL");
    }
    const std::string url = url_j.str();
    double timeout = kDefaultTimeout;
    if (const Json* t = p.find("timeout"); t && t->truthy()) {
        if (!t->is_number()) return fail("bad_request", "expected a number for timeout");
        timeout = t->double_or(kDefaultTimeout);
    }
    if (!std::isfinite(timeout)) timeout = kDefaultTimeout;
    timeout = std::min(std::max(timeout, kMinTimeout), kMaxTimeout);
    const bool want_shot = p.contains("screenshot") ? p["screenshot"].truthy() : true;
    if (root_user()) {
        return fail("unavailable", "No headless browser could be started: Astrala runs as root, where Chromium cannot "
                                   "use its sandbox.");
    }

    auto stats = std::make_shared<Stats>();
    const fs::path tmpdir = host.tmpdir;
    auto ask = host.ask;
    const double fetch_timeout = std::min(kRequestTimeout, timeout);

    LaunchOptions o;
    o.find = host.find;
    o.temp_root = tmpdir;
    o.width = kViewportWidth;
    o.height = kViewportHeight;
    o.user_agent = std::string(kUserAgent);
    o.proxy_server = std::string(kDeadProxy);
    o.interceptor = [stats, tmpdir, ask, fetch_timeout](const PausedRequest& r, std::stop_token st) -> Decision {
        const std::string scheme = scheme_of(r.url);
        if (scheme == "data" || scheme == "blob" || scheme == "about") return Decision::proceed_local();
        bool over = false;
        {
            std::lock_guard lk(stats->m);
            ++stats->requests;
            over = stats->requests > kMaxRequests || stats->bytes > kMaxTotalBytes;
        }
        // Service workers are blocked (browser.py: service_workers="block").
        bool service_worker = r.target_type == "service_worker";
        for (const auto& [k, v] : r.headers) service_worker |= lower(k) == "service-worker";
        if ((scheme != "http" && scheme != "https") || over || service_worker) {
            stats->block(head200(r.url));
            return Decision::refuse();
        }
        if (st.stop_requested()) return Decision::refuse("Aborted");
        std::string body_path;
        if (r.method == "POST" && !r.post_data.empty()) {
            const fs::path bp = tmpdir / std::format("render-{}.req", ids::token_hex(16));
#if ASTRALA_WINDOWS
            if (write_new_private(bp, std::string_view(r.post_data).substr(0, kMaxResponseBytes))) body_path = bp.string();
#else
            const int fd = ::open(bp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0) {
                const std::string_view data = std::string_view(r.post_data).substr(0, kMaxResponseBytes);
                std::size_t off = 0;
                while (off < data.size()) {
                    const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
                    if (n <= 0) break;
                    off += static_cast<std::size_t>(n);
                }
                ::close(fd);
                body_path = bp.string();
            }
#endif
        }
        Json headers = Json::object();
        for (const auto& [k, v] : r.headers) headers.set(lower(k), v);   // Playwright all_headers(): lower-case names
        Json question = Json::object({{"method", r.method}, {"url", r.url}, {"headers", std::move(headers)},
                                      {"body_path", body_path.empty() ? Json() : Json(body_path)},
                                      {"navigation", r.navigation}, {"timeout", fetch_timeout}});
        auto ans = ask ? ask("fetch", question, kAskTimeout) : Result<Json>(fail("denied", "no core"));
        if (!body_path.empty()) (void)::unlink(body_path.c_str());
        if (!ans) {   // every error from ask() is a refusal
            stats->block(std::format("{} ({})", head200(r.url), clip_code_points(ans.error().message, 200)));
            return Decision::refuse();
        }
        auto body = take_body(tmpdir, (*ans)["body_path"]);
        const Json& status_j = (*ans)["status"];
        if (!body || !status_j.is_number() || status_j.int_or(0) < 100 || status_j.int_or(0) > 599) {
            stats->block(std::format("{} ({})", head200(r.url), body ? "ValueError" : "HelperError"));
            return Decision::refuse("Failed");
        }
        bool over_total = false;
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto& [k, v] : (*ans)["headers"].members()) {
            if (out.size() >= kMaxResponseHeaders) break;
            const std::string lk = lower(k);
            if (std::ranges::find(kNoReturn, lk) != kNoReturn.end()) continue;
            std::string value = v.is_string() ? v.str() : v.dump();
            if (std::ranges::any_of(k, [](char c) { return static_cast<unsigned char>(c) < 0x21 || c == ':'; }) ||
                std::ranges::any_of(value, [](char c) { return c == '\r' || c == '\n' || c == '\0'; })) {
                continue;
            }
            out.emplace_back(k, std::move(value));
        }
        {
            std::lock_guard lk(stats->m);
            if (r.navigation && (*ans)["final_url"].is_string() && !(*ans)["final_url"].str().empty() &&
                (*ans)["final_url"].str() != r.url) {
                stats->landed = (*ans)["final_url"].str();
            }
            if (stats->bytes > kMaxTotalBytes) over_total = true;   // concurrent requests: checked again here
            else stats->bytes += body->size();
        }
        if (over_total) {
            stats->block(head200(r.url));
            return Decision::refuse();
        }
        return Decision::fulfill(static_cast<int>(status_j.int_or(200)), std::move(out), std::move(*body));
    };

    auto browser = Browser::launch(std::move(o));
    if (!browser) {
        return fail("unavailable", std::format("No headless browser could be started: {}", browser.error().message),
                    503);
    }
    std::string title, text, shot_path, final_url;
    Json nav_error;
    {
        auto page = browser->new_page();
        if (!page) {
            (void)browser->close();
            return fail("unavailable", std::format("No headless browser could be started: {}", page.error().message),
                        503);
        }
        const auto t0 = clock::now();
        const auto total = std::chrono::milliseconds(static_cast<long long>(timeout * 1000));
        // The request may be cancelled: a watcher closes the browser, which ends every wait at once.
        std::stop_callback on_cancel(host.stop, [&] { (void)browser->close(); });
        if (auto nav = page->navigate(url, WaitUntil::domcontentloaded, total); !nav) {
            std::string first = nav.error().message.substr(0, nav.error().message.find('\n'));
            nav_error = clip_code_points(first, 300);
        } else {
            const double elapsed = std::chrono::duration<double>(clock::now() - t0).count();
            const auto idle = std::chrono::milliseconds(
                static_cast<long long>(std::max(1000.0, (timeout - elapsed) * 500.0)));
            (void)page->wait_for_load_state(WaitUntil::networkidle, idle);
        }
        if (auto t = page->title()) {
            title = clip_code_points(*t, kMaxTitle);
            if (auto x = page->text()) text = std::move(*x);
            if (want_shot) {
                if (auto png = page->screenshot(false, kScreenshotTimeout); png && !png->empty()) {
                    const fs::path sp = tmpdir / std::format("render-{}.png", ids::token_hex(16));
#if ASTRALA_WINDOWS
                    if (write_new_private(sp, std::string_view(png->data(), png->size()))) shot_path = sp.string();
#else
                    const int fd = ::open(sp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
                    if (fd >= 0) {
                        std::size_t off = 0;
                        while (off < png->size()) {
                            const ssize_t n = ::write(fd, png->data() + off, png->size() - off);
                            if (n <= 0) break;
                            off += static_cast<std::size_t>(n);
                        }
                        ::close(fd);
                        if (off == png->size()) shot_path = sp.string();
                        else (void)::unlink(sp.c_str());
                    }
#endif
                }
            }
        }
        {
            std::lock_guard lk(stats->m);
            final_url = stats->landed;
        }
        if (final_url.empty()) final_url = page->url().value_or(url);
    }
    (void)browser->close();
    bool truncated = false;
    const std::string stripped = strip(text);
    std::string clipped = clip_code_points(stripped, kMaxText, &truncated);
    Json blocked = Json::array();
    std::size_t requests = 0, bytes = 0;
    {
        std::lock_guard lk(stats->m);
        for (std::size_t i = 0; i < stats->blocked.size() && i < kMaxBlocked; ++i) blocked.push_back(stats->blocked[i]);
        requests = stats->requests;
        bytes = stats->bytes;
    }
    return Json::object({{"url", url}, {"final_url", final_url}, {"title", title}, {"text", std::move(clipped)},
                         {"truncated", truncated}, {"screenshot_path", shot_path.empty() ? Json() : Json(shot_path)},
                         {"blocked", std::move(blocked)}, {"requests", requests}, {"bytes", bytes},
                         {"error", nav_error}, {"sandbox", true}});
}

}   // namespace astrala::cdp::render
