// Python reference: astrala/crawler.py (Options, Report, normalize, site_of, same_site, _check_static, fetch,
// Crawler._polite/_robots/_in_scope/run, _charset) and CPython 3.14 urllib.robotparser / urllib.parse.urlsplit
// (the parts the crawler relies on). Fetching uses astrala::netclient (the netguard port) in both modes.
#include "astrala/feat_knowledge/crawler.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <thread>

#include "astrala/base/encoding.hpp"
#include "astrala/base/text.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/docs/html_text.hpp"
#include "astrala/feat_knowledge/retrieval.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "astrala/netclient/guard.hpp"
#include "astrala/netclient/url.hpp"

namespace astrala::feat_knowledge {

namespace {

constexpr std::string_view kPageTypes[] = {"text/html", "application/xhtml+xml", "text/plain", "text/markdown", "application/pdf"};
constexpr std::string_view kSkipExt[] = {".jpg", ".jpeg", ".png", ".gif", ".webp", ".svg", ".ico", ".css", ".js", ".mjs",
                                         ".zip", ".gz", ".tgz", ".tar", ".mp3", ".mp4", ".mov", ".avi", ".webm", ".wav",
                                         ".woff", ".woff2", ".ttf", ".exe", ".dmg", ".pkg", ".iso", ".bin"};
constexpr std::string_view kTracking[] = {"utm_", "fbclid", "gclid", "mc_cid", "mc_eid", "ref_src"};

// urllib.parse.urlsplit (no default scheme, fragments allowed).
struct Split {
    std::string scheme, netloc, path, query, fragment;
};

Result<Split> urlsplit(std::string_view raw) {
    std::string url;
    for (const char c : raw)
        if (c != '\t' && c != '\r' && c != '\n') url.push_back(c);
    std::size_t lead = 0;
    while (lead < url.size() && static_cast<unsigned char>(url[lead]) <= 0x20) ++lead;
    url.erase(0, lead);
    Split s;
    const std::size_t colon = url.find(':');
    if (colon != std::string::npos && colon > 0 && std::isalpha(static_cast<unsigned char>(url[0]))) {
        bool ok = true;
        for (std::size_t i = 0; i < colon; ++i) {
            const char c = url[i];
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '-' || c == '.')) ok = false;
        }
        if (ok) {
            s.scheme = text::to_lower_ascii(url.substr(0, colon));
            url = url.substr(colon + 1);
        }
    }
    if (url.starts_with("//")) {
        const std::size_t end = std::min(url.find_first_of("/?#", 2), url.size());
        s.netloc = url.substr(2, end - 2);
        url = url.substr(end);
        const bool lb = s.netloc.find('[') != std::string::npos, rb = s.netloc.find(']') != std::string::npos;
        if (lb != rb) return fail("invalid", "Invalid IPv6 URL");
    }
    if (const auto h = url.find('#'); h != std::string::npos) {
        s.fragment = url.substr(h + 1);
        url.resize(h);
    }
    if (const auto q = url.find('?'); q != std::string::npos) {
        s.query = url.substr(q + 1);
        url.resize(q);
    }
    s.path = std::move(url);
    return s;
}

struct NetlocParts {
    std::optional<std::string> username, password, hostname;
    std::optional<int> port;
};

Result<NetlocParts> netloc_parts(std::string_view netloc) {
    NetlocParts p;
    std::string_view hostport = netloc;
    if (const auto at = netloc.rfind('@'); at != std::string_view::npos) {
        const std::string_view userinfo = netloc.substr(0, at);
        hostport = netloc.substr(at + 1);
        const auto c = userinfo.find(':');
        p.username = std::string(userinfo.substr(0, c));
        if (c != std::string_view::npos) p.password = std::string(userinfo.substr(c + 1));
    }
    std::string_view host, port;
    if (hostport.starts_with('[')) {
        const auto rb = hostport.find(']');
        host = hostport.substr(1, rb == std::string_view::npos ? std::string_view::npos : rb - 1);
        if (rb != std::string_view::npos && rb + 1 < hostport.size() && hostport[rb + 1] == ':') port = hostport.substr(rb + 2);
    } else {
        const auto c = hostport.find(':');
        host = hostport.substr(0, c);
        if (c != std::string_view::npos) port = hostport.substr(c + 1);
    }
    if (!host.empty()) p.hostname = to_utf8(py_lower(to_u32(host)));
    if (!port.empty()) {
        int v = 0;
        for (const char c : port)
            if (c < '0' || c > '9') return fail("invalid", "Port could not be cast to integer value");
        const auto r = std::from_chars(port.data(), port.data() + port.size(), v);
        if (r.ec != std::errc() || v > 65535) return fail("invalid", "Port out of range 0-65535");
        p.port = v;
    }
    return p;
}

std::string lower(std::string_view s) { return to_utf8(py_lower(to_u32(s))); }

// str.splitlines()
std::vector<std::string> splitlines(std::string_view s8) {
    const std::u32string s = to_u32(s8);
    std::vector<std::string> out;
    std::size_t start = 0, i = 0;
    auto brk = [](char32_t c) {
        return c == U'\n' || c == U'\r' || c == U'\v' || c == U'\f' || c == 0x1C || c == 0x1D || c == 0x1E || c == 0x85 ||
               c == 0x2028 || c == 0x2029;
    };
    while (i < s.size()) {
        if (brk(s[i])) {
            out.push_back(to_utf8(std::u32string_view(s).substr(start, i - start)));
            if (s[i] == U'\r' && i + 1 < s.size() && s[i + 1] == U'\n') ++i;
            start = ++i;
        } else {
            ++i;
        }
    }
    if (start < s.size()) out.push_back(to_utf8(std::u32string_view(s).substr(start)));
    return out;
}

std::string strip(std::string_view s) { return to_utf8(py_strip(to_u32(s))); }

bool parse_number(const Json& v, double& out, bool integral) {
    if (v.is_bool()) {
        out = v.bool_or(false) ? 1 : 0;
        return true;
    }
    if (v.is_number()) {
        out = v.double_or(0);
        if (!std::isfinite(out)) return false;
        if (integral) out = std::trunc(out);
        return true;
    }
    if (v.is_string()) {
        const std::string s = strip(v.str());
        if (s.empty()) return false;
        if (integral) {
            long long x = 0;
            const char* b = s.data();
            if (*b == '+') ++b;
            const auto r = std::from_chars(b, s.data() + s.size(), x);
            if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return false;
            out = static_cast<double>(x);
            return true;
        }
        const auto r = std::from_chars(s.data() + (s[0] == '+' ? 1 : 0), s.data() + s.size(), out);
        return r.ec == std::errc() && r.ptr == s.data() + s.size() && std::isfinite(out);
    }
    return false;
}

}   // namespace

// ------------------------------------------------------------------------------------------------ options

Result<CrawlOptions> CrawlOptions::from_json(const Json& d, bool server) {
    CrawlOptions o;
    const auto bad = [] { return fail("invalid", "Crawl options must be numbers.", 400); };
    auto get = [&](std::string_view key, double fallback, bool integral) -> std::optional<double> {
        const Json* v = d.find(key);
        if (v == nullptr) return fallback;
        double x = 0;
        if (!parse_number(*v, x, integral)) return std::nullopt;
        return x;
    };
    const auto depth = get("depth", 2, true), pages = get("max_pages", 50, true), delay = get("delay", 1.0, false),
               bytes = get("max_bytes", 5 * 1024 * 1024, true);
    if (!depth || !pages || !delay || !bytes) return bad();
    o.depth = static_cast<std::int64_t>(std::clamp(*depth, 0.0, 5.0));
    o.max_pages = static_cast<std::int64_t>(std::clamp(*pages, 1.0, 500.0));
    o.delay = std::min(std::max(*delay, server ? 0.5 : 0.0), 30.0);
    o.max_bytes = static_cast<std::int64_t>(std::clamp(*bytes, 10'000.0, 20.0 * 1024 * 1024));
    o.same_site = server ? true : (d.contains("same_site") ? d["same_site"].truthy() : true);
    const std::string p = to_utf8(std::u32string_view(py_strip(to_u32(d["path_prefix"].truthy() ? py_str(d["path_prefix"]) : std::string()))).substr(0, 200));
    o.path_prefix = p.empty() || p.starts_with('/') ? p : "/" + p;
    return o;
}

Json CrawlOptions::to_json() const {
    return Json::object({{"depth", depth}, {"max_pages", max_pages}, {"same_site", same_site}, {"delay", delay},
                         {"max_bytes", max_bytes}, {"path_prefix", path_prefix}});
}

// ------------------------------------------------------------------------------------------------ URLs

std::optional<std::string> normalize_url(std::string_view url) {
    auto u = urlsplit(strip(url));
    if (!u) return std::nullopt;
    auto np = netloc_parts(u->netloc);
    if (!np) return std::nullopt;
    if ((u->scheme != "http" && u->scheme != "https") || !np->hostname || np->hostname->empty()) return std::nullopt;
    if ((np->username && !np->username->empty()) || (np->password && !np->password->empty())) return std::nullopt;
    std::string host = *np->hostname;
    while (host.ends_with('.')) host.pop_back();
    if (host.find(':') != std::string::npos) host = "[" + host + "]";
    if (np->port && *np->port != 0 && *np->port != (u->scheme == "https" ? 443 : 80)) host += ":" + std::to_string(*np->port);
    auto pairs = encoding::parse_query(u->query, true);
    encoding::Pairs keep;
    if (pairs) {
        for (auto& [k, v] : *pairs) {
            const std::string lk = lower(k);
            bool tracking = false;
            for (const auto t : kTracking)
                if (lk.starts_with(t)) tracking = true;
            if (!tracking) keep.emplace_back(std::move(k), std::move(v));
        }
    }
    std::sort(keep.begin(), keep.end());
    const std::string query = encoding::build_query(keep);
    std::string out = u->scheme + "://" + host + (u->path.empty() ? std::string("/") : (u->path.starts_with('/') ? u->path : "/" + u->path));
    if (!query.empty()) out += "?" + query;
    return out;
}

std::string url_hostname(std::string_view url) {
    auto u = urlsplit(url);
    if (!u) return {};
    auto np = netloc_parts(u->netloc);
    return np && np->hostname ? *np->hostname : std::string();
}

std::string site_of(std::string_view url) {
    auto u = urlsplit(url);
    if (!u) return {};
    auto np = netloc_parts(u->netloc);
    std::string h = np && np->hostname ? *np->hostname : std::string();
    return h.starts_with("www.") ? h.substr(4) : h;
}

bool same_site(std::string_view a, std::string_view b) {
    const std::string sa = site_of(a), sb = site_of(b);
    return !sa.empty() && (sa == sb || sb.ends_with("." + sa));
}

std::string page_charset(std::string_view content_type, std::string_view body) {
    std::optional<std::string> cs = docs::charset_from_content_type(content_type);
    if (!cs) cs = docs::charset_from_meta(std::as_bytes(std::span<const char>(body.data(), std::min<std::size_t>(body.size(), 4096))));
    if (!cs || cs->empty()) return "utf-8";
    return *cs;
}

// ------------------------------------------------------------------------------------------------ robots.txt

void RobotsTxt::parse(std::string_view body) {
    parsed_ = true;
    int state = 0;
    Entry entry;
    auto add = [&](Entry e) {
        if (std::find(e.agents.begin(), e.agents.end(), "*") != e.agents.end()) {
            if (!default_) default_ = std::move(e);
        } else {
            entries_.push_back(std::move(e));
        }
    };
    for (std::string line : splitlines(body)) {
        if (line.empty()) {
            if (state == 1) {
                entry = Entry();
                state = 0;
            } else if (state == 2) {
                add(std::move(entry));
                entry = Entry();
                state = 0;
            }
        }
        if (const auto h = line.find('#'); h != std::string::npos) line.resize(h);
        line = strip(line);
        if (line.empty()) continue;
        const auto c = line.find(':');
        if (c == std::string::npos) continue;
        const std::string key = lower(strip(line.substr(0, c)));
        const std::string value = encoding::percent_decode_text(strip(line.substr(c + 1)));
        if (key == "user-agent") {
            if (state == 2) {
                add(std::move(entry));
                entry = Entry();
            }
            entry.agents.push_back(value);
            state = 1;
        } else if (key == "disallow" || key == "allow") {
            if (state != 0) {
                Rule r{value, key == "allow"};
                if (r.path.empty() && !r.allowance) r.allowance = true;
                r.path = encoding::percent_encode(r.path, "/");
                entry.rules.push_back(std::move(r));
                state = 2;
            }
        } else if (key == "crawl-delay") {
            if (state != 0) {
                const std::u32string v = py_strip(to_u32(value)).data() ? std::u32string(py_strip(to_u32(value))) : std::u32string();
                bool digits = !v.empty();
                for (const char32_t ch : v) digits = digits && py_isdigit(ch);
                if (digits) {
                    std::int64_t d = 0;
                    const std::string a = to_utf8(v);
                    if (std::from_chars(a.data(), a.data() + a.size(), d).ec == std::errc()) entry.delay = d;
                    state = 2;
                }
            }
        } else if (key == "request-rate") {
            if (state != 0) {
                const auto slash = value.find('/');
                if (slash != std::string::npos) {
                    auto isd = [](std::string_view x) {
                        const std::string s = strip(x);
                        return !s.empty() && std::all_of(s.begin(), s.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
                    };
                    if (isd(std::string_view(value).substr(0, slash)) && isd(std::string_view(value).substr(slash + 1))) state = 2;
                }
            }
        }
    }
    if (state == 2) add(std::move(entry));
}

bool RobotsTxt::Entry::applies_to(std::string_view ua) const {
    const std::string u = lower(ua.substr(0, ua.find('/')));
    for (const auto& a : agents) {
        if (a == "*") return true;
        if (u.find(lower(a)) != std::string::npos) return true;
    }
    return false;
}

bool RobotsTxt::Entry::allowance(std::string_view path) const {
    for (const auto& r : rules)
        if (r.path == "*" || path.starts_with(r.path)) return r.allowance;
    return true;
}

bool RobotsTxt::can_fetch(std::string_view useragent, std::string_view url) const {
    if (disallow_all) return false;
    if (allow_all) return true;
    if (!parsed_) return false;
    const std::string un = encoding::percent_decode_text(url);
    auto s = urlsplit(un);
    std::string rest;
    if (s) {
        rest = s->path;
        if (!s->query.empty()) rest += "?" + s->query;
        if (!s->fragment.empty()) rest += "#" + s->fragment;
    }
    std::string q = encoding::percent_encode(rest, "/");
    if (q.empty()) q = "/";
    for (const auto& e : entries_)
        if (e.applies_to(useragent)) return e.allowance(q);
    if (default_) return default_->allowance(q);
    return true;
}

std::optional<double> RobotsTxt::crawl_delay(std::string_view useragent) const {
    if (!parsed_) return std::nullopt;
    for (const auto& e : entries_)
        if (e.applies_to(useragent)) return e.delay ? std::optional<double>(static_cast<double>(*e.delay)) : std::nullopt;
    if (default_ && default_->delay) return static_cast<double>(*default_->delay);
    return std::nullopt;
}

// ------------------------------------------------------------------------------------------------ crawler

void CrawlReport::skip(const std::string& why) {
    for (auto& [k, n] : skipped)
        if (k == why) {
            ++n;
            return;
        }
    skipped.emplace_back(why, 1);
}

Result<Crawler> Crawler::make(std::string_view start, CrawlOptions opts, bool guard, netclient::ClientOptions client,
                              PreviousPages previous) {
    auto s = normalize_url(start);
    if (!s) return fail("invalid", "Enter a full http(s) URL to crawl.", 400);
    Crawler c;
    c.start_ = *s;
    c.opts_ = std::move(opts);
    c.guard_ = guard;
    c.client_ = std::move(client);
    c.client_.user_agent = std::string(kCrawlerUserAgent);
    c.previous_ = std::move(previous);
    return c;
}

namespace {
std::string origin_of(std::string_view url) {
    auto u = urlsplit(url);
    return u ? u->scheme + "://" + u->netloc : std::string();
}
}   // namespace

Result<Crawler::Fetched> Crawler::fetch(const std::string& url, const std::vector<netclient::Header>& headers, std::size_t max_bytes,
                                        std::stop_token stop) const {
    // _check_static (both modes; netclient repeats it on every hop)
    auto u = urlsplit(url);
    if (!u || (u->scheme != "http" && u->scheme != "https")) return fail("blocked", "Only http:// and https:// addresses can be crawled.");
    auto np = netloc_parts(u->netloc);
    if (!np || !np->hostname) return fail("blocked", "Only http:// and https:// addresses can be crawled.");
    if (np->username || np->password) return fail("blocked", "Addresses with embedded credentials are not allowed.");
    const netclient::Client client(guard_ ? netclient::Policy::public_only() : netclient::Policy::local_owner(), client_);
    netclient::Limits lim;
    lim.max_body = max_bytes;
    lim.truncate_oversize = false;
    lim.max_redirects = kCrawlMaxRedirects;
    lim.total_timeout = std::chrono::duration_cast<std::chrono::milliseconds>(kCrawlFetchTimeout);
    auto r = client.fetch(netclient::Request{.method = "GET", .url = url, .headers = headers, .body = {}, .body_reader = {}, .body_size = {}}, lim, stop);
    if (!r) return std::unexpected(r.error());
    Fetched f;
    f.final_url = r->url;
    f.status = r->status;
    for (const auto& h : r->headers) {
        auto [it, fresh] = f.headers.try_emplace(h.name, h.value);
        if (!fresh) it->second += ", " + h.value;
    }
    f.body = std::move(r->body);
    return f;
}

void Crawler::polite(const std::string& origin, std::stop_token stop) {
    const double delay = delays_.contains(origin) ? delays_[origin] : opts_.delay;
    if (auto it = last_.find(origin); it != last_.end()) {
        const auto due = it->second + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(delay));
        while (std::chrono::steady_clock::now() < due && !stop.stop_requested())
            std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(due - std::chrono::steady_clock::now(), std::chrono::milliseconds(50)));
    }
    last_[origin] = std::chrono::steady_clock::now();
}

const RobotsTxt* Crawler::robots(const std::string& url, std::stop_token stop) {
    const std::string origin = origin_of(url);
    if (auto it = robots_.find(origin); it != robots_.end()) return it->second ? &*it->second : nullptr;
    std::optional<RobotsTxt> rp = RobotsTxt{};
    polite(origin, stop);
    auto f = fetch(origin + "/robots.txt", {{"user-agent", std::string(kCrawlerUserAgent)}}, kRobotsMaxBytes, stop);
    if (!f) {
        rp.reset();   // the site cannot be reached / is refused: decided per page
    } else if (f->status >= 500) {
        rp->disallow_all = true;
    } else if (f->status >= 400) {
        rp->allow_all = true;
    } else {
        rp->parse(text::repair_utf8(f->body));
    }
    if (rp) {
        if (auto d = rp->crawl_delay(kCrawlerUaToken); d && *d != 0) delays_[origin] = std::max(opts_.delay, std::min(*d, 30.0));
    }
    auto [it, _] = robots_.emplace(origin, std::move(rp));
    return it->second ? &*it->second : nullptr;
}

bool Crawler::in_scope(std::string_view url) const {
    if (opts_.same_site && !same_site(start_, url)) return false;
    auto u = urlsplit(url);
    const std::string path = u ? u->path : std::string();
    if (!opts_.path_prefix.empty() && !path.starts_with(opts_.path_prefix)) return false;
    const std::string low = lower(path);
    for (const auto e : kSkipExt)
        if (low.ends_with(e)) return false;
    return true;
}

CrawlReport Crawler::run(std::stop_token stop, const std::function<void(std::int64_t, std::int64_t, std::string_view)>& progress,
                         const PageExtractor& extract) {
    CrawlReport rep;
    std::vector<std::pair<std::string, std::int64_t>> queue{{start_, 0}};
    std::size_t head = 0;
    std::set<std::string> seen{start_}, hashes, canon_done;
    auto ns = [](std::string_view s) { return std::string(s); };
    while (head < queue.size() && std::cmp_less(rep.pages.size(), opts_.max_pages) && !stop.stop_requested()) {
        const auto [url, depth] = queue[head++];
        if (progress) progress(static_cast<std::int64_t>(rep.pages.size()), opts_.max_pages, url);
        const RobotsTxt* rp = robots(url, stop);
        if (rp != nullptr && !rp->can_fetch(kCrawlerUaToken, url)) {
            rep.skip("robots.txt");
            continue;
        }
        const CrawledPage* prev = nullptr;   // previous.get(url)
        if (auto it = previous_.find(url); it != previous_.end()) prev = &it->second;
        std::vector<netclient::Header> headers = {{"user-agent", ns(kCrawlerUserAgent)},
                                                  {"accept", "text/html,application/xhtml+xml,text/plain;q=0.9,application/pdf;q=0.8"}};
        if (prev != nullptr && prev->etag && !prev->etag->empty()) headers.push_back({"if-none-match", *prev->etag});
        if (prev != nullptr && prev->modified && !prev->modified->empty()) headers.push_back({"if-modified-since", *prev->modified});
        polite(origin_of(url), stop);
        if (stop.stop_requested()) break;
        auto f = fetch(url, headers, static_cast<std::size_t>(opts_.max_bytes), stop);
        if (!f) {
            if (f.error().code == "cancelled") break;
            rep.errors.push_back(url + ": " + f.error().message);
            rep.skip("refused or unreachable");
            continue;
        }
        std::string final = normalize_url(f->final_url).value_or(url);
        if (final != url) {
            if (!in_scope(final)) {
                rep.skip("redirected off site");
                continue;
            }
            if (seen.contains(final) && canon_done.contains(final)) {
                rep.skip("duplicate");
                continue;
            }
            seen.insert(final);
        }
        auto header = [&](std::string_view n) -> std::optional<std::string> {
            if (auto it = f->headers.find(n); it != f->headers.end()) return it->second;
            return std::nullopt;
        };
        if (f->status == 304 && prev != nullptr) {
            CrawledPage page = *prev;
            page.url = url;
            if (page.title.empty()) page.title = url;
            page.status = "unchanged";
            rep.pages.push_back(page);
            canon_done.insert(url);
            hashes.insert(prev->hash);
            for (const auto& link : page.links)
                if (depth < opts_.depth && !seen.contains(link) && in_scope(link)) {
                    seen.insert(link);
                    queue.emplace_back(link, depth + 1);
                }
            continue;
        }
        if (f->status >= 400) {
            rep.errors.push_back(url + ": HTTP " + std::to_string(f->status));
            rep.skip("HTTP " + std::to_string(f->status));
            continue;
        }
        const std::string ctype_full = header("content-type").value_or("");
        const std::string ctype = lower(strip(std::string_view(ctype_full).substr(0, ctype_full.find(';'))));
        if (std::find(std::begin(kPageTypes), std::end(kPageTypes), ctype) == std::end(kPageTypes)) {
            rep.skip("content type");
            continue;
        }
        std::vector<std::string> links;
        std::string title = final, body_text;
        bool follow = true, index = true;
        if (ctype == "text/html" || ctype == "application/xhtml+xml") {
            const std::string cs = page_charset(ctype_full, f->body);
            const auto bytes = std::as_bytes(std::span<const char>(f->body.data(), f->body.size()));
            const std::string decoded = docs::decode_charset(bytes, cs).value_or(text::repair_utf8(f->body));
            auto r = docs::readable_html(decoded);
            if (!r) {
                rep.skip("unreadable");
                continue;
            }
            title = r->title.empty() ? final : r->title;
            body_text = r->text;
            follow = r->robots.find("nofollow") == std::string::npos;
            index = r->robots.find("noindex") == std::string::npos;
            const auto canon = r->canonical.empty() ? std::nullopt : normalize_url(netclient::url_join(final, r->canonical));
            if (canon && *canon != final && same_site(final, *canon)) {
                if (canon_done.contains(*canon)) {
                    rep.skip("duplicate");
                    continue;
                }
                canon_done.insert(*canon);
            }
            for (const auto& href : r->links) {
                auto n = normalize_url(netclient::url_join(final, href));
                if (n && std::find(links.begin(), links.end(), *n) == links.end()) links.push_back(*n);
            }
        } else {
            const std::string name = ctype == "application/pdf" ? "page.pdf" : ctype == "text/markdown" ? "page.md" : "page.txt";
            auto t = extract(name, f->body, stop);
            if (!t) {
                rep.skip("unreadable");
                continue;
            }
            body_text = std::move(*t);
        }
        canon_done.insert(final);
        const std::string digest = encoding::hex_encode(crypto::to_string(crypto::ByteView(crypto::sha1(body_text))));
        if (index && !py_strip(to_u32(body_text)).empty()) {
            if (hashes.contains(digest)) {
                rep.skip("duplicate");
            } else {
                hashes.insert(digest);
                CrawledPage p;
                p.url = final;
                p.title = prefix_chars(title, 300);
                p.text = body_text;
                p.etag = header("etag");
                p.modified = header("last-modified");
                p.hash = digest;
                p.links.assign(links.begin(), links.begin() + static_cast<std::ptrdiff_t>(std::min(links.size(), kCrawlMaxLinks)));
                p.status = prev != nullptr && prev->hash == digest ? "unchanged" : prev != nullptr ? "changed" : "new";
                rep.pages.push_back(std::move(p));
            }
        }
        if (follow && depth < opts_.depth)
            for (const auto& link : links)
                if (!seen.contains(link) && in_scope(link)) {
                    seen.insert(link);
                    queue.emplace_back(link, depth + 1);
                }
    }
    if (progress) progress(static_cast<std::int64_t>(rep.pages.size()), static_cast<std::int64_t>(rep.pages.size()), "");
    return rep;
}

}   // namespace astrala::feat_knowledge
