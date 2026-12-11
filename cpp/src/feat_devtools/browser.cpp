// WP-16 feat_devtools: browser tool, core side. Python reference: astrala/browser_tool.py (2026-12-09): check_url,
// url_refusal / local_refusal / _peer_refusal (decided by netclient's guard for every hop and for the peer reached),
// on_route's fetch (netguard.safe_fetch guarded, _local_fetch otherwise), render(); cpp/helpers/browser.py's ask.
#include "astrala/feat_devtools/browser.hpp"

#include <fcntl.h>
#if ASTRALA_WINDOWS
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <format>
#include <set>
#include <vector>

#include "astrala/app/helper.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/netclient/url.hpp"
#include "astrala/proc/helper.hpp"
#include "internal.hpp"

namespace astrala::feat_devtools::browser {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kNoForward[] = {"host", "content-length", "connection", "accept-encoding", "proxy-connection",
                                           "transfer-encoding", "upgrade", "te", "trailer", "keep-alive",
                                           "proxy-authorization"};
constexpr std::string_view kNoReturn[] = {"content-encoding", "content-length", "transfer-encoding", "connection", "keep-alive"};
constexpr std::string_view kGuardedForward[] = {"accept", "accept-language", "content-type", "referer"};
constexpr std::string_view kGuardedReturn[] = {"content-type", "content-language", "last-modified", "etag"};
constexpr std::string_view kLocalMethods[] = {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};

std::unexpected<Error> blocked(std::string message) {
    return std::unexpected<Error>(Error{"blocked", std::move(message), 403});
}

template <std::size_t N>
bool in(const std::string_view (&set)[N], std::string_view v) {
    return std::ranges::find(set, v) != std::end(set);
}

std::string scheme_of(std::string_view url) {   // urlsplit(url).scheme.lower()
    const auto c = url.find(':');
    if (c == std::string_view::npos || c == 0) return {};
    const std::string_view s = url.substr(0, c);
    if (!std::isalpha(static_cast<unsigned char>(s[0]))) return {};
    for (char ch : s) {
        if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '+' || ch == '-' || ch == '.')) return {};
    }
    return to_lower_ascii(s);
}

netclient::Policy policy_for(const BrokerOptions& o) {
    netclient::Policy p = o.guarded ? netclient::Policy::public_only() : netclient::Policy::local_owner();
    p.refuse_link_local = true;   // both modes: never link-local / cloud metadata
    p.listeners = o.listeners;    // both modes: never this app's own listeners
    if (!o.guarded) p.allowed_methods.assign(std::begin(kLocalMethods), std::end(kLocalMethods));
    return p;
}

}   // namespace

Result<std::string> check_url(const Json& url_in) {
    if (!url_in.is_string() || trim(url_in.str()).empty()) return blocked("Give the address to open.");
    std::string url(trim(url_in.str()));
    if (url.size() > kMaxUrl) return blocked("The address is too long.");
    if (url.find("://") == std::string::npos) url = "https://" + url;
    const std::string scheme = scheme_of(url);
    if (scheme != "http" && scheme != "https") return blocked("Only http:// and https:// pages can be opened.");
    if (auto c = netclient::check_url(url, {}); !c) return blocked(c.error().message);
    return url;
}

Result<fs::path> contained_file(const fs::path& root, std::string_view path) {
    auto no = [] { return std::unexpected<Error>(Error{"forbidden", "That file is outside the helper's folder.", 403}); };
#if ASTRALA_WINDOWS
    // Same rules with Windows identities: the file itself a regular file (a reparse point refused, as lstat refuses a
    // symlink), every folder above it up to the root a plain folder (no reparse point), the root found by identity.
    if (path.empty() || path.find('\0') != std::string_view::npos || path.size() > 4096) return no();
    const fs::path p{std::string(path)};
    if (!p.is_absolute()) return no();
    for (const auto& c : p) {
        if (c == ".." || c == ".") return no();
    }
    std::error_code ec;
    if (root.empty() || !fs::is_directory(fs::symlink_status(root, ec))) return no();
    const auto ls = fs::symlink_status(p, ec);
    if (!fs::exists(ls)) return std::unexpected<Error>(Error{"not_found", "No such file.", 404});
    if (!fs::is_regular_file(ls)) return no();
    for (fs::path q = p.parent_path();;) {
        const auto qs = fs::symlink_status(q, ec);
        if (ec || !fs::exists(qs)) return no();
        std::error_code eq;
        if (fs::equivalent(q, root, eq) && !eq) return p;
        if (fs::is_symlink(qs) || !fs::is_directory(qs)) return no();
        const fs::path up = q.parent_path();
        if (up == q) return no();
        q = up;
    }
#else
    if (path.empty() || path.find('\0') != std::string_view::npos || path.size() > 4096 || !path.starts_with("/")) return no();
    const fs::path p(path);
    for (const auto& c : p) {
        if (c == ".." || c == ".") return no();
    }
    struct stat rs {};
    if (root.empty() || ::stat(root.c_str(), &rs) != 0 || !S_ISDIR(rs.st_mode)) return no();
    struct stat fs_ {};
    if (::lstat(p.c_str(), &fs_) != 0) return std::unexpected<Error>(Error{"not_found", "No such file.", 404});
    if (!S_ISREG(fs_.st_mode)) return no();
    fs::path q = p.parent_path();
    while (true) {
        struct stat qs {};
        if (::lstat(q.c_str(), &qs) != 0) return no();
        if (qs.st_dev == rs.st_dev && qs.st_ino == rs.st_ino) return p;
        if (S_ISLNK(qs.st_mode) || !S_ISDIR(qs.st_mode)) return no();
        const fs::path up = q.parent_path();
        if (up == q) return no();
        q = up;
    }
#endif
}

std::optional<std::string> url_refusal(std::string_view url, const BrokerOptions& options) {
    const netclient::Policy policy = policy_for(options);
    auto resolver = options.resolver ? options.resolver : netclient::system_resolver();
    netclient::ResolveContext ctx;
    ctx.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    auto plan = netclient::plan_hop(url, policy, *resolver, ctx);
    if (!plan) return plan.error().message.empty() ? std::string("The address could not be checked.") : plan.error().message;
    return std::nullopt;
}

FetchBroker::FetchBroker(BrokerOptions options) : options_(std::move(options)), policy_(policy_for(options_)) {}

Result<Json> FetchBroker::answer(std::string_view question, const Json& data, std::stop_token stop) {
    if (question != "fetch") {
        refused_.fetch_add(1);
        return fail("denied", "Unknown question.");
    }
    auto r = fetch(data, stop);
    if (!r) refused_.fetch_add(1);
    return r;
}

Result<Json> FetchBroker::fetch(const Json& data, std::stop_token stop) {
    if (requests_.fetch_add(1) >= kMaxRequests) return blocked("Too many requests for one page.");
    if (bytes_.load() > kMaxTotalBytes) return blocked("The page loaded too much data.");
    if (!data.is_object()) return blocked("Bad request.");
    const Json& url = data["url"];
    if (!url.is_string() || url.str().empty() || url.str().size() > kMaxUrl) return blocked("Bad address.");
    const std::string scheme = scheme_of(url.str());
    if (scheme != "http" && scheme != "https") return blocked("Only http:// and https:// addresses can be opened.");
    std::string method = data["method"].is_string() ? to_upper_ascii(data["method"].str()) : std::string("GET");
    if (method.empty() || method.size() > 16) return blocked("Bad method.");
    if (std::ranges::find(policy_.allowed_methods, method) == policy_.allowed_methods.end())
        return blocked("That request method is not allowed.");

    netclient::Request req;
    req.method = method;
    req.url = url.str();
    if (const Json& h = data["headers"]; h.is_object()) {
        if (h.size() > kMaxRequestHeaders) return blocked("Too many request headers.");
        for (const auto& [k, v] : h.members()) {
            const std::string low = to_lower_ascii(k);
            if (!v.is_string()) continue;
            if (options_.guarded) {
                if (!in(kGuardedForward, low)) continue;
            } else if (in(kNoForward, low) || k.starts_with(":")) {
                continue;
            }
            req.headers.push_back({k, v.str()});
        }
    }
    if (const Json& bp = data["body_path"]; bp.is_string() && !bp.str().empty()) {
        if (method != "POST" && options_.guarded) return blocked("A request body is only sent with POST.");
        auto f = contained_file(options_.temp_dir, bp.str());
        if (!f) return blocked("The request body is not in the helper's folder.");
        auto body = read_file(*f, kMaxResponseBytes, false);
        if (!body) return blocked("The request body is too large.");
        req.body = std::move(*body);
    } else if (!bp.is_null() && !(bp.is_string() && bp.str().empty())) {
        return blocked("Bad request body.");
    }

    double t = options_.timeout;
    if (const Json& tj = data["timeout"]; tj.is_number()) t = std::min(t, tj.double_or(t));
    t = std::clamp(std::min(t, kRequestTimeout), 1.0, kRequestTimeout);
    netclient::Limits lim;
    lim.max_body = kMaxResponseBytes;
    lim.truncate_oversize = true;
    lim.max_redirects = kMaxRedirects;
    lim.follow_redirects = true;
    lim.connect_timeout = std::chrono::milliseconds(static_cast<std::int64_t>(std::min(t, 10.0) * 1000));
    lim.total_timeout = std::chrono::milliseconds(static_cast<std::int64_t>(t * 1000));
    netclient::ClientOptions co;
    co.user_agent = "Mozilla/5.0 (Macintosh) AstralaBrowser/1";
    co.resolver = options_.resolver;
    co.test = options_.test;
    const netclient::Client client(policy_, co);
    auto resp = client.fetch(req, lim, stop);
    if (!resp) {
        if (resp.error().code == "blocked") return blocked(resp.error().message);
        return std::unexpected<Error>(Error{resp.error().code, resp.error().message, 502});
    }
    if (bytes_.fetch_add(resp->body.size()) + resp->body.size() > kMaxTotalBytes)
        return blocked("The page loaded too much data.");

    // The body goes to a new file in the helper's own folder only.
    const fs::path dir = options_.temp_dir;
#if ASTRALA_WINDOWS
    std::error_code dec;
    if (dir.empty() || !fs::is_directory(fs::symlink_status(dir, dec))) return blocked("The helper has no folder.");
    const fs::path out = dir / std::format("fetch-{}-{}.body", ::_getpid(), counter_.fetch_add(1));
    {
        auto f = astrala::fs::open_beneath(dir, out.filename().string(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (!f) return blocked("The response could not be handed over.");
        if (!f->write_all(resp->body)) {
            f->reset();
            fs::remove(out, dec);
            return blocked("The response could not be handed over.");
        }
    }
#else
    struct stat ds {};
    if (dir.empty() || ::lstat(dir.c_str(), &ds) != 0 || !S_ISDIR(ds.st_mode)) return blocked("The helper has no folder.");
    const fs::path out = dir / std::format("fetch-{}-{}.body", ::getpid(), counter_.fetch_add(1));
    const int fd = ::open(out.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return blocked("The response could not be handed over.");
    std::string_view rest = resp->body;
    bool ok = true;
    while (!rest.empty()) {
        const ssize_t n = ::write(fd, rest.data(), rest.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ok = false;
            break;
        }
        rest.remove_prefix(static_cast<std::size_t>(n));
    }
    ::close(fd);
    if (!ok) {
        ::unlink(out.c_str());
        return blocked("The response could not be handed over.");
    }
#endif
    Json headers = Json::object();
    for (const auto& h : resp->headers) {
        const std::string low = to_lower_ascii(h.name);
        if (options_.guarded ? !in(kGuardedReturn, low) : in(kNoReturn, low)) continue;
        headers.set(low, h.value);
    }
    return Json::object({{"status", resp->status}, {"headers", headers}, {"body_path", out.string()}, {"final_url", resp->url}});
}

Result<RenderResult> render(app::HelperHost& host, const Json& url_in, bool guarded, double timeout, bool screenshot,
                            BrokerOptions base, std::stop_token stop) {
    auto url = check_url(url_in);
    if (!url) return std::unexpected(url.error());
    base.guarded = guarded;
    base.timeout = std::clamp(timeout > 0 ? timeout : kDefaultTimeout, 1.0, kMaxTimeout);
    if (auto why = url_refusal(*url, base)) return blocked(*why);
    app::HelperSpec spec;
    spec.name = "browser";
    spec.program = host.program("browser");
    auto helper = host.shared(spec);
    if (!helper) return std::unexpected(helper.error());
    base.temp_dir = (*helper)->temp_dir();
    if (base.temp_dir.empty()) {
        if (auto st = (*helper)->start(); !st) return std::unexpected(st.error());
        base.temp_dir = (*helper)->temp_dir();
    }
    FetchBroker broker(base);
    proc::CallOptions co;
    co.timeout = std::chrono::milliseconds(static_cast<std::int64_t>((base.timeout + 30) * 1000));
    co.stop = stop;
    co.on_ask = [&broker, stop](std::string_view q, const Json& d) { return broker.answer(q, d, stop); };
    auto res = (*helper)->call("render", Json::object({{"url", *url}, {"timeout", base.timeout}, {"screenshot", screenshot}}), co);
    if (!res) return std::unexpected(res.error());
    const Json& r = *res;
    RenderResult out;
    std::string text(trim(r["text"].is_string() ? r["text"].str() : std::string()));
    const bool truncated = utf8_length(text) > kMaxText;
    Json blocked_list = Json::array();
    for (const auto& b : r["blocked"].items()) {
        if (blocked_list.size() >= kMaxBlocked) break;
        if (b.is_string()) blocked_list.push_back(detail::cut_chars(b.str(), 500));
    }
    if (r["screenshot_path"].is_string() && !r["screenshot_path"].str().empty()) {
        if (auto f = contained_file(base.temp_dir, r["screenshot_path"].str())) {
            if (auto png = read_file(*f, kMaxScreenshotBytes, false)) out.screenshot = std::move(*png);
#if ASTRALA_WINDOWS
            std::error_code rec;
            fs::remove(*f, rec);
#else
            ::unlink(f->c_str());
#endif
        }
    }
    auto str = [](const Json& v, std::size_t n) { return v.is_string() ? Json(detail::cut_chars(v.str(), n)) : Json(); };
    out.info = Json::object({{"url", *url}, {"final_url", str(r["final_url"], kMaxUrl)}, {"title", str(r["title"], 300)},
                             {"text", detail::cut_chars(text, kMaxText)}, {"truncated", truncated}, {"blocked", blocked_list},
                             {"requests", static_cast<std::int64_t>(broker.requests())},
                             {"bytes", static_cast<std::int64_t>(broker.bytes())}, {"error", str(r["error"], 300)},
                             {"sandbox", r["sandbox"].bool_or(true)}});
    return out;
}

}   // namespace astrala::feat_devtools::browser
