// Port of astrala/netguard.py safe_fetch / open_fetch (redirects by hand, every hop re-checked, credentials dropped
// across origins, POST->GET on 301/302/303, body cut at max_bytes, x-astrala-truncated, Host and SNI of the real
// name while connecting to the checked address, no environment proxies), with the streaming needs of
// astrala/providers/openai_compat.py (POST + chunks as they arrive, error bodies readable), astrala/mcp_manager.py
// (POST + SSE responses) and astrala/hub.py (downloads: stall detection, cancel). libcurl from the macOS SDK.
#include "astrala/netclient/client.hpp"

#include "netsock.hpp"   // cpp/src/http: POSIX sockets / Winsock

#include <curl/curl.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <mutex>
#include <stop_token>

namespace astrala::netclient {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::chrono::milliseconds kPollSlice{50};   // upper bound of one wait; cancellation also wakes the poll

void global_init() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct EasyDeleter {
    void operator()(CURL* h) const noexcept { curl_easy_cleanup(h); }
};
struct MultiDeleter {
    void operator()(CURLM* m) const noexcept { curl_multi_cleanup(m); }
};
struct SlistDeleter {
    void operator()(curl_slist* l) const noexcept { curl_slist_free_all(l); }
};
using Easy = std::unique_ptr<CURL, EasyDeleter>;
using Multi = std::unique_ptr<CURLM, MultiDeleter>;

class Slist {
public:
    [[nodiscard]] bool append(const std::string& s) {
        curl_slist* n = curl_slist_append(list_.get(), s.c_str());
        if (n == nullptr) return false;
        static_cast<void>(list_.release());
        list_.reset(n);
        return true;
    }
    [[nodiscard]] curl_slist* get() const noexcept { return list_.get(); }

private:
    std::unique_ptr<curl_slist, SlistDeleter> list_;
};

// Removes the easy handle from the multi handle before either is destroyed.
class Attach {
public:
    Attach(CURLM* m, CURL* e) noexcept : m_(m), e_(e) { ok_ = curl_multi_add_handle(m, e) == CURLM_OK; }
    Attach(const Attach&) = delete;
    Attach& operator=(const Attach&) = delete;
    ~Attach() {
        if (ok_) curl_multi_remove_handle(m_, e_);
    }
    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    CURLM* m_;
    CURL* e_;
    bool ok_ = false;
};

bool is_tchar(char c) noexcept {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    return std::string_view("!#$%&'*+.^_`|~-").find(c) != std::string_view::npos;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}

std::string_view trim(std::string_view s) noexcept {
    constexpr std::string_view kWs = " \t\r\n";
    const auto b = s.find_first_not_of(kWs);
    if (b == std::string_view::npos) return {};
    return s.substr(b, s.find_last_not_of(kWs) - b + 1);
}

constexpr std::array<std::string_view, 10> kHopHeaders = {"accept-encoding", "host",  "content-length", "transfer-encoding",
                                                          "connection",      "proxy-authorization", "proxy-connection",
                                                          "upgrade",         "te",    "keep-alive"};
constexpr std::array<std::string_view, 3> kCredentialHeaders = {"authorization", "cookie", "proxy-authorization"};

bool is_redirect(int status) noexcept { return status == 301 || status == 302 || status == 303 || status == 307 || status == 308; }

enum class Abort : std::uint8_t { none, header_limit, body_limit, redirect, consumer_stop, peer_refused, reader_error };

struct Transfer {
    // configuration
    const HopPlan* plan = nullptr;
    const Policy* policy = nullptr;
    IpAddress pinned;          // the checked address this attempt is pinned to
    Endpoint expect;           // where the socket must connect (pinned, or the loopback test endpoint)
    bool seam = false;
    const StreamHandlers* handlers = nullptr;
    bool buffered = true;
    std::size_t max_body = 0;
    bool truncate = true;
    std::size_t max_header_bytes = 0;
    bool follow = true;
    std::string url;
    const std::function<Result<std::size_t>(std::span<char>)>* reader = nullptr;
    // state
    int status = 0;
    std::vector<Header> headers;
    std::size_t header_bytes = 0;
    bool head_done = false;
    std::string location;
    std::string body;
    bool truncated = false;
    Abort abort = Abort::none;
    Error error;               // for peer_refused / reader_error
    std::size_t received = 0;  // header + body bytes, for stall detection
    bool reader_used = false;
    bool connected = false;

    ResponseHead head() const {
        ResponseHead h;
        h.url = url;
        h.status = status;
        h.headers = headers;
        h.peer = pinned.to_string();
        return h;
    }
};

std::size_t on_header(char* buffer, std::size_t size, std::size_t count, void* user) {
    auto& t = *static_cast<Transfer*>(user);
    std::size_t total = 0;
    if (__builtin_mul_overflow(size, count, &total)) return 0;
    t.received += total;
    t.header_bytes += total;
    if (t.header_bytes > t.max_header_bytes) {
        t.abort = Abort::header_limit;
        return 0;
    }
    std::string_view line(buffer, total);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
    if (line.starts_with("HTTP/")) {
        const auto sp = line.find(' ');
        int status = 0;
        if (sp != std::string_view::npos && line.size() >= sp + 4) {
            for (std::size_t i = sp + 1; i < sp + 4; ++i) {
                const char c = line[i];
                if (c < '0' || c > '9') return 0;
                status = status * 10 + (c - '0');
            }
        } else {
            return 0;
        }
        t.status = status;
        t.headers.clear();
        t.location.clear();
        return total;
    }
    if (line.empty()) {
        if (t.status >= 100 && t.status < 200) return total;   // interim response; the real one follows
        t.head_done = true;
        if (t.follow && is_redirect(t.status) && !t.location.empty()) {
            t.abort = Abort::redirect;
            return 0;
        }
        if (t.handlers != nullptr && t.handlers->on_head && !t.handlers->on_head(t.head())) {
            t.abort = Abort::consumer_stop;
            return 0;
        }
        return total;
    }
    if (line.front() == ' ' || line.front() == '\t') {   // obsolete line folding
        if (!t.headers.empty()) t.headers.back().value += " " + std::string(trim(line));
        return total;
    }
    if (t.headers.size() >= kMaxHeaderCount) {
        t.abort = Abort::header_limit;
        return 0;
    }
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) return total;   // not a header line; ignored
    Header h{lower(trim(line.substr(0, colon))), std::string(trim(line.substr(colon + 1)))};
    if (h.name == "location" && t.location.empty()) t.location = h.value;
    t.headers.push_back(std::move(h));
    return total;
}

std::size_t on_write(char* buffer, std::size_t size, std::size_t count, void* user) {
    auto& t = *static_cast<Transfer*>(user);
    std::size_t total = 0;
    if (__builtin_mul_overflow(size, count, &total)) return 0;
    t.received += total;
    const std::span<const char> data(buffer, total);
    if (!t.buffered) {
        if (t.handlers != nullptr && t.handlers->on_data && !t.handlers->on_data(data)) {
            t.abort = Abort::consumer_stop;
            return 0;
        }
        return total;
    }
    const std::size_t room = t.max_body - std::min(t.max_body, t.body.size());
    if (total > room) {
        if (t.truncate) {
            t.body.append(buffer, room);
            t.truncated = true;
        }
        t.abort = Abort::body_limit;
        return 0;
    }
    t.body.append(buffer, total);
    return total;
}

std::size_t on_read(char* buffer, std::size_t size, std::size_t count, void* user) {
    auto& t = *static_cast<Transfer*>(user);
    std::size_t total = 0;
    if (__builtin_mul_overflow(size, count, &total) || t.reader == nullptr || !*t.reader) return CURL_READFUNC_ABORT;
    t.reader_used = true;
    auto n = (*t.reader)(std::span<char>(buffer, total));
    if (!n || *n > total) {
        t.error = n ? Error{"invalid", "The request body reader returned too much.", 0} : n.error();
        t.abort = Abort::reader_error;
        return CURL_READFUNC_ABORT;
    }
    return *n;
}

std::optional<Endpoint> endpoint_of(const curl_sockaddr* a) {
    sockaddr_storage ss{};
    if (a->addrlen > sizeof ss) return std::nullopt;
    // C API boundary: curl's curl_sockaddr carries `addrlen` bytes of sockaddr storage starting at `addr`.
    std::memcpy(&ss, &a->addr, a->addrlen);
    Endpoint e;
    if (ss.ss_family == AF_INET && a->addrlen >= sizeof(sockaddr_in)) {
        sockaddr_in sin{};
        std::memcpy(&sin, &ss, sizeof sin);
        e.ip = IpAddress::from_v4(ntohl(sin.sin_addr.s_addr));
        e.port = ntohs(sin.sin_port);
        return e;
    }
    if (ss.ss_family == AF_INET6 && a->addrlen >= sizeof(sockaddr_in6)) {
        sockaddr_in6 sin6{};
        std::memcpy(&sin6, &ss, sizeof sin6);
        e.ip.family = IpAddress::Family::v6;
        std::memcpy(e.ip.bytes.data(), &sin6.sin6_addr, 16);
        e.port = ntohs(sin6.sin6_port);
        return e;
    }
    return std::nullopt;
}

curl_socket_t on_open_socket(void* user, curlsocktype purpose, curl_sockaddr* address) {
    auto& t = *static_cast<Transfer*>(user);
    if (purpose != CURLSOCKTYPE_IPCXN || address == nullptr) return CURL_SOCKET_BAD;
    const auto peer = endpoint_of(address);
    if (!peer || !peer->ip.same_address(t.expect.ip) || peer->port != t.expect.port) {
        t.abort = Abort::peer_refused;
        t.error = Error{"blocked", "The connection went to an address that was not checked.", 403};
        return CURL_SOCKET_BAD;
    }
    // The address the socket really reaches, checked again (with the seam: the checked address it stands for).
    const Status ok = t.seam ? check_peer(*t.plan, *t.policy, t.pinned, t.plan->url.port)
                             : check_peer(*t.plan, *t.policy, peer->ip, peer->port);
    if (!ok) {
        t.abort = Abort::peer_refused;
        t.error = ok.error();
        return CURL_SOCKET_BAD;
    }
    // Not inherited by child processes (FD_CLOEXEC / WSA_FLAG_NO_HANDLE_INHERIT); SO_NOSIGPIPE on macOS (elsewhere
    // libcurl sends with MSG_NOSIGNAL; Winsock never raises SIGPIPE). libcurl makes it non-blocking itself.
    netsock::Sock s = netsock::open_socket(address->family, address->socktype, address->protocol, false);
    if (!s.valid()) return CURL_SOCKET_BAD;
    t.connected = true;
    return static_cast<curl_socket_t>(s.release());
}

struct RunOutcome {
    CURLcode code = CURLE_OK;
    bool cancelled = false, timed_out = false, stalled = false;
};

RunOutcome run_transfer(CURL* easy, Transfer& t, Clock::time_point deadline, const Stall& stall, const std::stop_token& stop) {
    RunOutcome out;
    Multi multi(curl_multi_init());
    if (!multi) {
        out.code = CURLE_OUT_OF_MEMORY;
        return out;
    }
    const Attach attach(multi.get(), easy);
    if (!attach.ok()) {
        out.code = CURLE_FAILED_INIT;
        return out;
    }
    CURLM* m = multi.get();
    const std::stop_callback wake(stop, [m] { curl_multi_wakeup(m); });
    auto window_start = Clock::now();
    std::size_t window_bytes = t.received;
    while (true) {
        int running = 0;
        if (curl_multi_perform(m, &running) != CURLM_OK) {
            out.code = CURLE_FAILED_INIT;
            break;
        }
        if (running == 0) {
            int left = 0;
            while (CURLMsg* msg = curl_multi_info_read(m, &left)) {
                if (msg->msg == CURLMSG_DONE) out.code = msg->data.result;
            }
            break;
        }
        if (stop.stop_requested()) {
            out.cancelled = true;
            break;
        }
        const auto now = Clock::now();
        if (now >= deadline) {
            out.timed_out = true;
            break;
        }
        auto wait = kPollSlice;
        if (stall.min_bytes > 0) {
            if (now - window_start >= stall.window) {
                if (t.received - window_bytes < stall.min_bytes) {
                    out.stalled = true;
                    break;
                }
                window_start = now;
                window_bytes = t.received;
            }
            wait = std::min(wait, std::chrono::ceil<std::chrono::milliseconds>(window_start + stall.window - now));
        }
        if (deadline != Clock::time_point::max())
            wait = std::min(wait, std::chrono::ceil<std::chrono::milliseconds>(deadline - now));
        wait = std::max(wait, std::chrono::milliseconds(1));
        curl_multi_poll(m, nullptr, 0, static_cast<int>(wait.count()), nullptr);
    }
    return out;
}

Status set(CURL* e, CURLoption o, long v) {
    if (curl_easy_setopt(e, o, v) != CURLE_OK) return fail("io", "The HTTP client could not be configured.");
    return {};
}
Status set(CURL* e, CURLoption o, const char* v) {
    if (curl_easy_setopt(e, o, v) != CURLE_OK) return fail("io", "The HTTP client could not be configured.");
    return {};
}

std::string reason_of(CURLcode code) { return curl_easy_strerror(code); }

}   // namespace

CurlInfo curl_info() {
    global_init();
    const curl_version_info_data* d = curl_version_info(CURLVERSION_NOW);
    CurlInfo info;
    if (d != nullptr) {
        info.version = d->version != nullptr ? d->version : "";
        info.ssl_backend = d->ssl_version != nullptr ? d->ssl_version : "";
        info.http2 = (d->features & CURL_VERSION_HTTP2) != 0;
    }
    return info;
}

std::optional<std::string> ResponseHead::header(std::string_view name) const {
    const std::string key = lower(name);
    std::optional<std::string> out;
    for (const auto& h : headers) {
        if (h.name != key) continue;
        if (out) {
            *out += ", " + h.value;
        } else {
            out = h.value;
        }
    }
    return out;
}

Client::Client(Policy policy, ClientOptions options) : policy_(std::move(policy)), options_(std::move(options)) {
    global_init();
    if (!options_.resolver) options_.resolver = system_resolver();
}

namespace {

struct Shared {
    const Policy& policy;
    const ClientOptions& options;
};

Result<ResponseHead> perform(const Shared& sh, const Request& request, const Limits& limits, const StreamHandlers* handlers,
                             Response* buffered, const std::stop_token& stop) {
    std::string verb = request.method.empty() ? "GET" : request.method;
    for (auto& c : verb) c = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
    if (std::ranges::find(sh.policy.allowed_methods, verb) == sh.policy.allowed_methods.end())
        return fail("blocked", std::format("Method {} is not allowed.", std::string_view(verb).substr(0, 32)), 403);
    if (limits.max_redirects < 0 || limits.max_redirects > kMaxRedirectsCeiling)
        return fail("invalid", "The redirect limit is out of range.");
    if (request.body_reader && !request.body.empty()) return fail("invalid", "A request has either a body or a body reader.");

    std::vector<Header> send = {{"user-agent", sh.options.user_agent}, {"accept", "*/*"}, {"accept-encoding", "identity"}};
    std::size_t header_bytes = 0;
    for (const auto& h : request.headers) {
        const std::string name = lower(trim(h.name));
        if (name.empty() || !std::ranges::all_of(name, is_tchar) || std::ranges::find(kHopHeaders, name) != kHopHeaders.end())
            continue;   // like netguard: dropped silently
        if (h.value.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos)
            return fail("invalid", "Invalid header value.", 400);
        header_bytes += name.size() + h.value.size() + 4;
        if (header_bytes > kMaxRequestHeaderBytes) return fail("limit", "The request headers are too large.");
        auto it = std::ranges::find(send, name, &Header::name);
        if (it != send.end()) {
            it->value = h.value;
        } else {
            send.push_back({name, h.value});
        }
    }

    const auto start = Clock::now();
    const auto deadline = limits.total_timeout.count() > 0 ? start + limits.total_timeout : Clock::time_point::max();
    std::string current = request.url;
    std::string body = request.body;
    bool use_reader = static_cast<bool>(request.body_reader);
    std::optional<Origin> origin;
    Resolver& resolver = *sh.options.resolver;

    for (int hop = 0; hop <= limits.max_redirects; ++hop) {
        auto plan = plan_hop(current, sh.policy, resolver, ResolveContext{deadline, stop});
        if (!plan) {
            if (plan.error().code == "timeout") return fail("timeout", "The request timed out.", 504);
            return std::unexpected(plan.error());
        }
        if (origin && !(plan->origin == *origin)) {
            std::erase_if(send, [](const Header& h) { return std::ranges::find(kCredentialHeaders, h.name) != kCredentialHeaders.end(); });
        }
        origin = plan->origin;
        const std::string url = plan->request_url();

        Transfer t;
        std::optional<Error> last_error;
        bool done = false;
        const std::size_t tries = std::min(plan->addresses.size(), kAddressesTried);
        for (std::size_t i = 0; i < tries && !done; ++i) {
            t = Transfer{};
            t.plan = &*plan;
            t.policy = &sh.policy;
            t.pinned = plan->addresses[i];
            t.expect = Endpoint{t.pinned, plan->url.port};
            if (sh.options.test.connect_override) {
                if (auto ep = sh.options.test.connect_override(t.pinned, plan->url.port)) {
                    if (classify(unmap_v4(ep->ip)) != AddressClass::loopback)
                        return fail("blocked", "The test connection override must stay on loopback.", 403);
                    t.expect = *ep;
                    t.seam = true;
                }
            }
            t.handlers = handlers;
            t.buffered = buffered != nullptr;
            t.max_body = limits.max_body;
            t.truncate = limits.truncate_oversize;
            t.max_header_bytes = limits.max_header_bytes;
            t.follow = limits.follow_redirects;
            t.url = current;
            t.reader = use_reader ? &request.body_reader : nullptr;

            Easy easy(curl_easy_init());
            if (!easy) return fail("io", "The HTTP client could not be created.");
            CURL* e = easy.get();
            Slist headers, connect_to;
            const std::string target_host = plan->host.literal && plan->host.name.find(':') != std::string::npos
                                                ? "[" + plan->host.name + "]"
                                                : plan->host.name;
            if (!connect_to.append(std::format("{}:{}:{}:{}", target_host, plan->url.port, t.expect.ip.url_host(), t.expect.port)))
                return fail("io", "Out of memory.");
            bool has_content_type = false;
            for (const auto& h : send) {
                has_content_type = has_content_type || h.name == "content-type";
                if (!headers.append(h.value.empty() ? h.name + ";" : h.name + ": " + h.value)) return fail("io", "Out of memory.");
            }
            if (!headers.append("Expect:")) return fail("io", "Out of memory.");
            if (!has_content_type && !headers.append("Content-Type:")) return fail("io", "Out of memory.");

            Status st = set(e, CURLOPT_URL, url.c_str());
            if (st) st = set(e, CURLOPT_PROTOCOLS_STR, "http,https");
            if (st) st = set(e, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
            if (st) st = set(e, CURLOPT_FOLLOWLOCATION, 0L);
            if (st) st = set(e, CURLOPT_MAXREDIRS, 0L);
            if (st) st = set(e, CURLOPT_NOSIGNAL, 1L);
            if (st) st = set(e, CURLOPT_PROXY, "");   // never a proxy: it would defeat the address pinning
            if (st) st = set(e, CURLOPT_NETRC, static_cast<long>(CURL_NETRC_IGNORED));
            if (st) st = set(e, CURLOPT_SSL_VERIFYPEER, 1L);
            if (st) st = set(e, CURLOPT_SSL_VERIFYHOST, 2L);
            if (st) st = set(e, CURLOPT_PATH_AS_IS, 1L);
            if (st && t.seam && !sh.options.test.ca_file.empty()) st = set(e, CURLOPT_CAINFO, sh.options.test.ca_file.c_str());
            if (!st) return std::unexpected(st.error());
            const auto now = Clock::now();
            auto connect_ms = limits.connect_timeout;
            if (deadline != Clock::time_point::max())
                connect_ms = std::min(connect_ms, std::chrono::ceil<std::chrono::milliseconds>(deadline - now));
            connect_ms = std::max(connect_ms, std::chrono::milliseconds(1));
            if (curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(connect_ms.count())) != CURLE_OK ||
                curl_easy_setopt(e, CURLOPT_CONNECT_TO, connect_to.get()) != CURLE_OK ||
                curl_easy_setopt(e, CURLOPT_HTTPHEADER, headers.get()) != CURLE_OK ||
                curl_easy_setopt(e, CURLOPT_OPENSOCKETFUNCTION, &on_open_socket) != CURLE_OK ||
                curl_easy_setopt(e, CURLOPT_OPENSOCKETDATA, &t) != CURLE_OK ||
                curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, &on_header) != CURLE_OK ||
                curl_easy_setopt(e, CURLOPT_HEADERDATA, &t) != CURLE_OK ||
                curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, &on_write) != CURLE_OK ||
                curl_easy_setopt(e, CURLOPT_WRITEDATA, &t) != CURLE_OK)
                return fail("io", "The HTTP client could not be configured.");
            CURLcode mc = CURLE_OK;
            if (verb == "GET") {
                mc = curl_easy_setopt(e, CURLOPT_HTTPGET, 1L);
            } else if (verb == "HEAD") {
                mc = curl_easy_setopt(e, CURLOPT_NOBODY, 1L);
            } else {
                if (verb != "POST") mc = curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, verb.c_str());
                if (use_reader) {
                    const auto size = request.body_size ? static_cast<curl_off_t>(*request.body_size) : curl_off_t{-1};
                    if (verb == "POST") {
                        if (mc == CURLE_OK) mc = curl_easy_setopt(e, CURLOPT_POST, 1L);
                        if (mc == CURLE_OK) mc = curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, size);
                    } else {
                        if (mc == CURLE_OK) mc = curl_easy_setopt(e, CURLOPT_UPLOAD, 1L);
                        if (mc == CURLE_OK) mc = curl_easy_setopt(e, CURLOPT_INFILESIZE_LARGE, size);
                    }
                    if (mc == CURLE_OK) mc = curl_easy_setopt(e, CURLOPT_READFUNCTION, &on_read);
                    if (mc == CURLE_OK) mc = curl_easy_setopt(e, CURLOPT_READDATA, &t);
                } else if (verb == "POST" || !body.empty()) {
                    if (mc == CURLE_OK) mc = curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
                    if (mc == CURLE_OK) mc = curl_easy_setopt(e, CURLOPT_POSTFIELDS, body.data());
                }
            }
            if (mc != CURLE_OK) return fail("io", "The HTTP client could not be configured.");

            const RunOutcome r = run_transfer(e, t, deadline, limits.stall, stop);
            if (r.cancelled) return fail("cancelled", "The request was cancelled.", 499);
            if (r.timed_out) return fail("timeout", "The request timed out.", 504);
            if (r.stalled)
                return fail("stalled", std::format("The transfer stalled: fewer than {} bytes arrived in {} s.", limits.stall.min_bytes,
                                                   std::chrono::duration<double>(limits.stall.window).count()), 504);
            if (t.abort == Abort::peer_refused) return std::unexpected(t.error);
            if (t.abort == Abort::reader_error) return std::unexpected(t.error);
            if (t.abort == Abort::header_limit) return fail("limit", "The response headers are too large.", 502);
            if (t.abort == Abort::body_limit && !limits.truncate_oversize) return fail("limit", "The response is too large.", 502);
            if (t.abort != Abort::none || r.code == CURLE_OK) {
                done = true;
                break;
            }
            if (t.received == 0) {
                last_error = Error{"io", std::format("The host could not be reached ({}).", reason_of(r.code)), 502};
                if (t.reader_used) break;
                continue;
            }
            return fail("io", std::format("The response could not be read ({}).", reason_of(r.code)), 502);
        }
        if (!done) return std::unexpected(last_error.value_or(Error{"io", "The host could not be reached.", 502}));

        if (t.abort == Abort::redirect) {
            if (std::ranges::any_of(t.location, [](char c) { return static_cast<unsigned char>(c) < 32 || c == 127; }))
                return fail("blocked", "The redirect address is not valid.", 403);
            if (t.status == 303 || ((t.status == 301 || t.status == 302) && verb == "POST")) {
                verb = "GET";
                body.clear();
                use_reader = false;
                std::erase_if(send, [](const Header& h) { return h.name == "content-type"; });
            } else if (use_reader) {
                return fail("invalid", "The request body cannot be sent again for the redirect.");
            }
            current = url_join(current, trim(t.location));
            continue;
        }
        if (buffered != nullptr) {
            static_cast<ResponseHead&>(*buffered) = t.head();
            buffered->body = std::move(t.body);
            buffered->truncated = t.truncated;
            if (t.truncated) buffered->headers.push_back({"x-astrala-truncated", "1"});
            return static_cast<ResponseHead&>(*buffered);
        }
        return t.head();
    }
    return fail("limit", "Too many redirects.", 502);
}

}   // namespace

Result<Response> Client::fetch(const Request& request, const Limits& limits, std::stop_token stop) const {
    Response out;
    auto r = perform(Shared{policy_, options_}, request, limits, nullptr, &out, stop);
    if (!r) return std::unexpected(r.error());
    return out;
}

Result<ResponseHead> Client::stream(const Request& request, const Limits& limits, const StreamHandlers& handlers,
                                    std::stop_token stop) const {
    return perform(Shared{policy_, options_}, request, limits, &handlers, nullptr, stop);
}

}   // namespace astrala::netclient
