// Test kit: HTTP client over libcurl (macOS SDK), the stand-in for httpx in the Python tests (tests/helpers.py,
// tests/client.py). Redirects are followed here (not by libcurl) so cookies of every hop land in the jar.
#include "kit/http.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <mutex>

#include "astrala/ws/socket.hpp"
#include "kit/env.hpp"

namespace astrala::kit {

namespace {

constexpr int kMaxRedirects = 20;   // httpx default max_redirects

bool iequal(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) ==
                                                                                  std::tolower(static_cast<unsigned char>(y)); });
}

std::string trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return std::string(s);
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

void curl_init_once() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct Easy {
    CURL* h = nullptr;
    curl_slist* headers = nullptr;
    Easy() : h(curl_easy_init()) {}
    Easy(const Easy&) = delete;
    Easy& operator=(const Easy&) = delete;
    ~Easy() {
        if (headers != nullptr) curl_slist_free_all(headers);
        if (h != nullptr) curl_easy_cleanup(h);
    }
    void add_header(const std::string& line) { headers = curl_slist_append(headers, line.c_str()); }
};

// State of one transfer (one hop).
struct Transfer {
    Response resp;
    bool head_done = false, head_reported = false, stopped = false, follow = false, keep_body = true;
    std::size_t body_bytes = 0;
    const ChunkFn* on_chunk = nullptr;
    const HeadFn* on_head = nullptr;
    CookieJar* jar = nullptr;
    bool store_cookies = true;

    [[nodiscard]] bool redirecting() const {
        return follow && (resp.status_code == 301 || resp.status_code == 302 || resp.status_code == 303 ||
                          resp.status_code == 307 || resp.status_code == 308) &&
               resp.headers.contains("location");
    }
};

std::size_t on_header(char* data, std::size_t size, std::size_t n, void* ud) {
    auto* t = static_cast<Transfer*>(ud);
    const std::size_t len = size * n;
    const std::string_view line(data, len);
    if (line.starts_with("HTTP/")) {   // a new response head (1xx, or the final one)
        t->resp.headers = {};
        t->head_done = false;
        const auto sp = line.find(' ');
        t->resp.http_version = std::string(line.substr(0, sp));
        if (sp != std::string_view::npos) t->resp.status_code = std::atoi(std::string(line.substr(sp + 1, 3)).c_str());
        return len;
    }
    const std::string l = trim(line);
    if (l.empty()) {
        if (t->resp.status_code >= 200) t->head_done = true;
        return len;
    }
    const auto colon = l.find(':');
    if (colon == std::string::npos) return len;
    const std::string name = lower(trim(std::string_view(l).substr(0, colon)));
    const std::string value = trim(std::string_view(l).substr(colon + 1));
    t->resp.headers.add(name, value);
    if (name == "set-cookie" && t->store_cookies && t->jar != nullptr) t->jar->store(value);
    return len;
}

std::size_t on_write(char* data, std::size_t size, std::size_t n, void* ud) {
    auto* t = static_cast<Transfer*>(ud);
    const std::size_t len = size * n;
    if (t->redirecting()) return len;   // the body of a hop that is followed is dropped
    if (!t->head_reported && t->on_head != nullptr && *t->on_head) {
        t->head_reported = true;
        (*t->on_head)(t->resp);
    }
    t->head_reported = true;
    t->body_bytes += len;
    if (t->body_bytes > kMaxResponseBody) return 0;
    const std::string_view chunk(data, len);
    if (t->keep_body) t->resp.text.append(chunk);
    if (t->on_chunk != nullptr && *t->on_chunk && !(*t->on_chunk)(chunk)) {
        t->stopped = true;
        return 0;
    }
    return len;
}

bool is_absolute(std::string_view p) { return p.starts_with("http://") || p.starts_with("https://"); }

std::string url_path(std::string_view url) {
    auto s = url.find("://");
    if (s == std::string_view::npos) return std::string(url);
    auto p = url.find('/', s + 3);
    if (p == std::string_view::npos) return "/";
    auto q = url.find_first_of("?#", p);
    return std::string(url.substr(p, q == std::string_view::npos ? std::string_view::npos : q - p));
}

std::string resolve_location(std::string_view current, std::string_view loc) {
    if (is_absolute(loc)) return std::string(loc);
    const auto s = current.find("://");
    const auto host_end = current.find('/', s + 3);
    const std::string origin(current.substr(0, host_end));
    if (loc.starts_with("//")) return std::string(current.substr(0, s + 1)) + std::string(loc);
    if (loc.starts_with("/")) return origin + std::string(loc);
    std::string path = url_path(current);
    path = path.substr(0, path.rfind('/') + 1);
    return origin + path + std::string(loc);
}

}   // namespace

HttpStatusError::HttpStatusError(int s, std::string b)
    : std::runtime_error(std::format("HTTP {}: {}", s, b.substr(0, 600))), status(s), body(std::move(b)) {}

// ------------------------------------------------------------------------------------------------------ headers
std::optional<std::string> Headers::get(std::string_view name) const {
    std::optional<std::string> out;
    for (const auto& h : list_)
        if (iequal(h.name, name)) out = out ? *out + ", " + h.value : h.value;
    return out;
}
std::vector<std::string> Headers::get_all(std::string_view name) const {
    std::vector<std::string> out;
    for (const auto& h : list_)
        if (iequal(h.name, name)) out.push_back(h.value);
    return out;
}
void Headers::set(std::string_view name, std::string_view value) {
    remove(name);
    list_.push_back({std::string(name), std::string(value)});
}
void Headers::add(std::string_view name, std::string_view value) { list_.push_back({std::string(name), std::string(value)}); }
void Headers::remove(std::string_view name) {
    std::erase_if(list_, [&](const Header& h) { return iequal(h.name, name); });
}

// ------------------------------------------------------------------------------------------------------ cookies
CookieJar::CookieJar(const CookieJar& o) {
    std::scoped_lock lock(o.mu_);
    cookies_ = o.cookies_;
}
CookieJar& CookieJar::operator=(const CookieJar& o) {
    if (this == &o) return *this;
    auto copy = o.all();
    std::scoped_lock lock(mu_);
    cookies_ = std::move(copy);
    return *this;
}
std::optional<std::string> CookieJar::get(std::string_view name) const {
    std::scoped_lock lock(mu_);
    for (const auto& c : cookies_)
        if (c.name == name) return c.value;
    return std::nullopt;
}
void CookieJar::set(std::string_view name, std::string_view value, std::string_view path) {
    std::scoped_lock lock(mu_);
    std::erase_if(cookies_, [&](const Cookie& c) { return c.name == name && c.path == path; });
    Cookie c;
    c.name = std::string(name);
    c.value = std::string(value);
    c.path = std::string(path);
    cookies_.push_back(std::move(c));
}
void CookieJar::remove(std::string_view name) {
    std::scoped_lock lock(mu_);
    std::erase_if(cookies_, [&](const Cookie& c) { return c.name == name; });
}
void CookieJar::clear() {
    std::scoped_lock lock(mu_);
    cookies_.clear();
}
std::vector<Cookie> CookieJar::all() const {
    std::scoped_lock lock(mu_);
    return cookies_;
}
void CookieJar::store(std::string_view header) {
    Cookie c;
    bool first = true, remove_it = false;
    std::size_t pos = 0;
    while (pos <= header.size()) {
        auto semi = header.find(';', pos);
        const std::string_view part = header.substr(pos, semi == std::string_view::npos ? std::string_view::npos : semi - pos);
        const auto eq = part.find('=');
        const std::string k = trim(part.substr(0, eq));
        const std::string v = eq == std::string_view::npos ? "" : trim(part.substr(eq + 1));
        if (first) {
            if (k.empty()) return;
            c.name = k;
            c.value = v;
            if (c.value.size() >= 2 && c.value.front() == '"' && c.value.back() == '"') c.value = c.value.substr(1, c.value.size() - 2);
            first = false;
        } else {
            const std::string kl = lower(k);
            if (kl == "path" && !v.empty()) c.path = v;
            else if (kl == "domain") c.domain = v;
            else if (kl == "secure") c.secure = true;
            else if (kl == "httponly") c.http_only = true;
            else if (kl == "samesite") c.same_site = v;
            else if (kl == "max-age") {
                const long age = std::atol(v.c_str());
                if (age <= 0) remove_it = true;
                else c.expires = wall_s() + static_cast<double>(age);
            } else if (kl == "expires" && !c.expires) {
                // Only "in the past" matters for tests: a deletion cookie uses 1970 or an old date.
                if (v.find("1970") != std::string::npos) remove_it = true;
            }
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    std::scoped_lock lock(mu_);
    std::erase_if(cookies_, [&](const Cookie& x) { return x.name == c.name && x.path == c.path; });
    if (!remove_it) cookies_.push_back(std::move(c));
}
std::string CookieJar::header_for(std::string_view path, bool https) const {
    std::scoped_lock lock(mu_);
    std::string out;
    const double now = wall_s();
    for (const auto& c : cookies_) {
        if (c.secure && !https) continue;
        if (c.expires && *c.expires < now) continue;
        if (!path.starts_with(c.path) && !(c.path.ends_with('/') && std::string(path) + "/" == c.path)) continue;
        if (!out.empty()) out += "; ";
        out += c.name + "=" + c.value;
    }
    return out;
}

// ----------------------------------------------------------------------------------------------------- response
Json Response::json() const { return J(text); }

void Response::raise_for_status() const {
    if (status_code >= 400) throw HttpStatusError(status_code, text);
}

// --------------------------------------------------------------------------------------------------------- Http
Http::Http(std::string base_url, HttpOptions options) : base_(std::move(base_url)), options_(std::move(options)) {
    while (base_.ends_with('/')) base_.pop_back();
    for (const auto& h : options_.headers) headers_.set(h.name, h.value);
}
Http::Http(const Http& other) : base_(other.base_), options_(other.options_), headers_(other.headers_), cookies_(other.cookies_) {}
Http::~Http() = default;

std::string Http::url_for(std::string_view path, const Params& params) const {
    std::string url = is_absolute(path) ? std::string(path) : base_ + std::string(path);
    if (!params.empty()) url += (url.find('?') == std::string::npos ? "?" : "&") + urlencode(params);
    return url;
}

Response Http::request(std::string_view method, std::string_view path, const RequestOptions& o) {
    return perform(method, path, o, nullptr, nullptr, true);
}

Response Http::stream(std::string_view method, std::string_view path, const RequestOptions& o, const ChunkFn& on_chunk,
                      const HeadFn& on_head, bool keep_body) {
    return perform(method, path, o, &on_chunk, &on_head, keep_body);
}

Response Http::stream_lines(std::string_view method, std::string_view path, const RequestOptions& o,
                            const std::function<bool(std::string_view)>& on_line, const HeadFn& on_head) {
    std::string pending;
    bool go = true;
    ChunkFn chunk = [&](std::string_view c) {
        pending.append(c);
        std::size_t start = 0;
        for (auto nl = pending.find('\n', start); nl != std::string::npos; nl = pending.find('\n', start)) {
            std::string_view line(pending.data() + start, nl - start);
            if (line.ends_with('\r')) line.remove_suffix(1);
            start = nl + 1;
            if (!on_line(line)) {
                go = false;
                break;
            }
        }
        pending.erase(0, start);
        return go;
    };
    auto r = perform(method, path, o, &chunk, &on_head, false);
    if (go && !pending.empty()) {
        std::string_view line(pending);
        if (line.ends_with('\r')) line.remove_suffix(1);
        (void)on_line(line);
    }
    return r;
}

Response Http::perform(std::string_view method_in, std::string_view path, const RequestOptions& o, const ChunkFn* on_chunk,
                       const HeadFn* on_head, bool keep_body) {
    curl_init_once();
    std::string method(method_in);
    std::string url = url_for(path, o.params);
    // Body
    std::optional<std::string> body;
    std::string ctype;
    if (o.json) {
        body = python_json_dumps(*o.json);
        ctype = "application/json";
    } else if (o.content) {
        body = *o.content;
    } else if (!o.files.empty()) {
        auto [ct, b] = multipart_body(o.data, o.files);
        ctype = std::move(ct);
        body = std::move(b);
    } else if (!o.data.empty()) {
        body = urlencode(o.data);
        ctype = "application/x-www-form-urlencoded";
    }
    const bool follow = o.follow_redirects.value_or(options_.follow_redirects);
    const double timeout = o.timeout.value_or(options_.timeout);
    std::vector<int> history;
    const auto t0 = std::chrono::steady_clock::now();
    for (int hop = 0;; ++hop) {
        Easy e;
        if (e.h == nullptr) throw TransportError("curl_easy_init failed");
        Transfer t;
        t.follow = follow;
        t.on_chunk = on_chunk;
        t.on_head = on_head;
        t.keep_body = keep_body || on_chunk == nullptr;
        t.jar = &cookies_;
        t.store_cookies = !o.no_cookies;
        curl_easy_setopt(e.h, CURLOPT_URL, url.c_str());
        curl_easy_setopt(e.h, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
        curl_easy_setopt(e.h, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(e.h, CURLOPT_ACCEPT_ENCODING, "gzip, deflate");
        curl_easy_setopt(e.h, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
        curl_easy_setopt(e.h, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(e.h, CURLOPT_LOW_SPEED_TIME, std::max(1L, static_cast<long>(timeout + 0.999)));
        curl_easy_setopt(e.h, CURLOPT_HEADERFUNCTION, &on_header);
        curl_easy_setopt(e.h, CURLOPT_HEADERDATA, &t);
        curl_easy_setopt(e.h, CURLOPT_WRITEFUNCTION, &on_write);
        curl_easy_setopt(e.h, CURLOPT_WRITEDATA, &t);
        curl_easy_setopt(e.h, CURLOPT_PROTOCOLS_STR, "http,https");
        if (!options_.verify) {
            curl_easy_setopt(e.h, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(e.h, CURLOPT_SSL_VERIFYHOST, 0L);
        }
        if (!options_.ca_file.empty()) curl_easy_setopt(e.h, CURLOPT_CAINFO, options_.ca_file.c_str());
        if (method == "HEAD") curl_easy_setopt(e.h, CURLOPT_NOBODY, 1L);
        else curl_easy_setopt(e.h, CURLOPT_CUSTOMREQUEST, method.c_str());
        const bool send_body = body.has_value() || method == "POST" || method == "PUT" || method == "PATCH";
        if (send_body && method != "HEAD") {
            const std::string& b = body ? *body : std::string();
            curl_easy_setopt(e.h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(b.size()));
            curl_easy_setopt(e.h, CURLOPT_COPYPOSTFIELDS, b.c_str());
            if (method != "POST") curl_easy_setopt(e.h, CURLOPT_CUSTOMREQUEST, method.c_str());
        }
        // Headers: client defaults, then per-request ones (which win), then Content-Type / Cookie.
        Headers send = headers_;
        for (const auto& n : o.remove_headers) send.remove(n);
        for (const auto& h : o.headers) send.set(h.name, h.value);
        if (!send.contains("accept")) send.set("Accept", "*/*");
        if (!send.contains("user-agent")) send.set("User-Agent", options_.user_agent);
        if (!ctype.empty() && !send.contains("content-type")) send.set("Content-Type", ctype);
        if (!send.contains("content-type")) e.add_header("Content-Type:");   // libcurl would add a form type
        e.add_header("Expect:");
        if (!o.no_cookies) {
            const std::string ck = cookies_.header_for(url_path(url), url.starts_with("https://"));
            if (!ck.empty() && !send.contains("cookie")) send.set("Cookie", ck);
        }
        for (const auto& h : send.list()) e.add_header(h.value.empty() ? h.name + ";" : h.name + ": " + h.value);
        curl_easy_setopt(e.h, CURLOPT_HTTPHEADER, e.headers);

        const CURLcode rc = curl_easy_perform(e.h);
        if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && t.stopped)) {
            if (rc == CURLE_WRITE_ERROR && t.body_bytes > kMaxResponseBody) throw TransportError("response body too large");
            throw TransportError(std::format("{} {}: {}", method, url, curl_easy_strerror(rc)));
        }
        if (!t.head_reported && on_head != nullptr && *on_head && !t.redirecting()) (*on_head)(t.resp);
        t.resp.url = url;
        if (t.redirecting() && hop < kMaxRedirects) {
            history.push_back(t.resp.status_code);
            const std::string loc = t.resp.headers.value("location");
            url = resolve_location(url, loc);
            if (t.resp.status_code == 303 || ((t.resp.status_code == 301 || t.resp.status_code == 302) && method == "POST")) {
                if (method != "HEAD") method = "GET";
                body.reset();
                ctype.clear();
            }
            continue;
        }
        t.resp.history = std::move(history);
        t.resp.elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return std::move(t.resp);
    }
}

Response http_request(std::string_view method, std::string_view url, const RequestOptions& o) {
    Http c;
    return c.request(method, url, o);
}
Response http_get(std::string_view url, const RequestOptions& o) { return http_request("GET", url, o); }
Response http_post(std::string_view url, const RequestOptions& o) { return http_request("POST", url, o); }

std::string urlencode(const Params& params) {
    std::string out;
    for (const auto& [k, v] : params) {
        if (!out.empty()) out += '&';
        out += url_quote(k) + "=" + url_quote(v);
    }
    return out;
}

std::pair<std::string, std::string> multipart_body(const Params& data, const std::vector<File>& files) {
    const std::string boundary = random_hex(16);
    std::string body;
    for (const auto& [k, v] : data)
        body += std::format("--{}\r\nContent-Disposition: form-data; name=\"{}\"\r\n\r\n{}\r\n", boundary, k, v);
    for (const auto& f : files)
        body += std::format("--{}\r\nContent-Disposition: form-data; name=\"{}\"; filename=\"{}\"\r\nContent-Type: {}\r\n\r\n",
                            boundary, f.field, f.filename, f.content_type) +
                f.content + "\r\n";
    body += std::format("--{}--\r\n", boundary);
    return {"multipart/form-data; boundary=" + boundary, std::move(body)};
}

// ---------------------------------------------------------------------------------------------------------- raw
std::string raw_request(std::uint16_t port, std::string_view bytes, double timeout) {
    auto s = ws::connect_tcp("127.0.0.1", port, std::chrono::milliseconds(static_cast<long long>(timeout * 1000)));
    if (!s) throw TransportError(std::format("connect 127.0.0.1:{}: {}", port, s.error().message));
    const auto ms = std::chrono::milliseconds(static_cast<long long>(timeout * 1000));
    (*s)->set_timeouts(ms, ms);
    if (auto st = (*s)->write(std::as_bytes(std::span(bytes.data(), bytes.size()))); !st)
        return {};   // the server may close before reading everything; the caller looks at what came back
    std::string out;
    std::array<std::byte, 16384> buf{};
    while (out.size() < kMaxResponseBody) {
        auto n = (*s)->read(buf);
        if (!n || *n == 0) break;
        for (std::size_t i = 0; i < *n; ++i) out.push_back(static_cast<char>(buf[i]));
    }
    (*s)->close();
    return out;
}

Response parse_raw_response(std::string_view raw) {
    Response r;
    const auto end = raw.find("\r\n\r\n");
    const std::string_view head = raw.substr(0, end);
    std::string_view body = end == std::string_view::npos ? std::string_view() : raw.substr(end + 4);
    std::size_t pos = 0;
    bool first = true;
    while (pos < head.size()) {
        auto nl = head.find("\r\n", pos);
        const std::string_view line = head.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        if (first) {
            const auto sp = line.find(' ');
            r.http_version = std::string(line.substr(0, sp));
            if (sp != std::string_view::npos && line.size() >= sp + 4) r.status_code = std::atoi(std::string(line.substr(sp + 1, 3)).c_str());
            first = false;
        } else if (auto c = line.find(':'); c != std::string_view::npos) {
            r.headers.add(lower(trim(line.substr(0, c))), trim(line.substr(c + 1)));
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 2;
    }
    if (lower(r.headers.value("transfer-encoding")).find("chunked") != std::string::npos) {
        std::string out;
        while (!body.empty()) {
            const auto nl = body.find("\r\n");
            if (nl == std::string_view::npos) break;
            const unsigned long n = std::strtoul(std::string(body.substr(0, nl)).c_str(), nullptr, 16);
            if (n == 0 || nl + 2 + n > body.size()) break;
            out.append(body.substr(nl + 2, n));
            body.remove_prefix(std::min(body.size(), nl + 2 + n + 2));
        }
        r.text = std::move(out);
    } else {
        r.text = std::string(body);
    }
    return r;
}

}   // namespace astrala::kit
