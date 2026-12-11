// Plain-HTTP redirect-only listener. Port of astrala/tlsredirect.py (tests: tests/unit/test_tlsredirect.py).
//
// Deliberate differences from the Python module (all make it stricter, none changes a tested answer):
// - The host and path checks match the whole string. Python's `$` also matches before a trailing "\n", so a bare
//   LF in the request target or the Host name could reach the Location header there; here it gives "/" or 400.
// - A public_url that urllib would reject (unbalanced brackets) is ignored (Host fallback) instead of raising; any
//   control character left in its authority is sent as '?' (Python sends non-ASCII as '?' too).
// - After the answer the socket is half-closed and up to kDrainBytes of an unread request body are read (at most
//   kDrainTime) before close, so the client is not sent a reset before it reads the 308.
#include "astrala/tls/redirect.hpp"

#include "netsock.hpp"   // cpp/src/http: POSIX sockets / Winsock

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <format>
#include <list>
#include <mutex>
#include <thread>
#include <vector>

#include "astrala/base/fs.hpp"

namespace astrala::tls {
namespace {

constexpr std::chrono::milliseconds kPollSlice{100};          // how often blocked threads look at the stop flag
constexpr std::chrono::milliseconds kWriteTimeout{5'000};
constexpr std::chrono::milliseconds kDrainTime{500};
constexpr std::size_t kDrainBytes = 64 * 1024;
constexpr int kBacklog = 128;
constexpr std::size_t kMaxLabel = 63;

bool is_alnum(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
bool is_hex(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// Python str.strip() for a latin-1 decoded string.
bool py_space(char ch) noexcept {
    const auto c = static_cast<unsigned char>(ch);
    return (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x20) || c == 0x85 || c == 0xa0;
}
std::string_view py_strip(std::string_view s) noexcept {
    while (!s.empty() && py_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && py_space(s.back())) s.remove_suffix(1);
    return s;
}

// _HOST_RE: dot-separated labels of letters/digits/hyphens, 1..63 characters, no hyphen at either end.
bool is_plain_host(std::string_view name) noexcept {
    if (name.empty() || name.size() > kRedirectMaxHostName) return false;
    std::size_t start = 0;
    while (true) {
        const auto dot = name.find('.', start);
        const std::string_view label = name.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        if (label.empty() || label.size() > kMaxLabel || !is_alnum(label.front()) || !is_alnum(label.back())) return false;
        if (!std::ranges::all_of(label, [](char c) { return is_alnum(c) || c == '-'; })) return false;
        if (dot == std::string_view::npos) return true;
        start = dot + 1;
    }
}

// _V6_RE: "[" + 2..45 of hex digits, ':' and '.' + "]".
bool is_bracketed_v6(std::string_view name) noexcept {
    if (name.size() < 4 || name.front() != '[' || name.back() != ']') return false;
    const auto inner = name.substr(1, name.size() - 2);
    return inner.size() >= 2 && inner.size() <= 45 &&
           std::ranges::all_of(inner, [](char c) { return is_hex(c) || c == ':' || c == '.'; });
}

// urllib.parse.urlsplit(public_url): the netloc when the scheme is https and the hostname is not empty.
std::optional<std::string> https_netloc(std::string_view url) {
    std::string u;
    for (char c : url)
        if (c != '\t' && c != '\r' && c != '\n') u.push_back(c);
    std::string_view s(u);
    while (!s.empty() && static_cast<unsigned char>(s.front()) <= 0x20) s.remove_prefix(1);
    const auto colon = s.find(':');
    if (colon == std::string_view::npos || colon == 0) return std::nullopt;
    const auto scheme = s.substr(0, colon);
    const bool alpha0 = (scheme[0] >= 'a' && scheme[0] <= 'z') || (scheme[0] >= 'A' && scheme[0] <= 'Z');
    if (!alpha0 || !std::ranges::all_of(scheme, [](char c) { return is_alnum(c) || c == '+' || c == '-' || c == '.'; }))
        return std::nullopt;
    std::string lower(scheme);
    std::ranges::transform(lower, lower.begin(), [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; });
    if (lower != "https") return std::nullopt;
    s.remove_prefix(colon + 1);
    if (!s.starts_with("//")) return std::nullopt;
    s.remove_prefix(2);
    const auto end = s.find_first_of("/?#");
    const std::string_view netloc = s.substr(0, end);
    const bool open = netloc.find('[') != std::string_view::npos, close = netloc.find(']') != std::string_view::npos;
    if (open != close) return std::nullopt;   // urllib raises "Invalid IPv6 URL"
    std::string_view hostinfo = netloc;
    if (const auto at = hostinfo.rfind('@'); at != std::string_view::npos) hostinfo.remove_prefix(at + 1);
    std::string_view hostname;
    if (const auto br = hostinfo.find('['); br != std::string_view::npos) {
        const auto rest = hostinfo.substr(br + 1);
        hostname = rest.substr(0, rest.find(']'));
    } else {
        hostname = hostinfo.substr(0, hostinfo.find(':'));
    }
    if (hostname.empty()) return std::nullopt;
    std::string out(netloc);
    for (char& c : out)
        if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7f) c = '?';
    return out;
}

std::string response(std::string_view status, std::string_view location = {}) {
    std::string r = std::format("HTTP/1.1 {}\r\nContent-Length: 0\r\nConnection: close\r\nCache-Control: no-store\r\n"
                                "X-Content-Type-Options: nosniff\r\n", status);
    if (!location.empty()) r += std::format("Location: {}\r\n", location);
    r += "\r\n";
    for (char& c : r)   // .encode("ascii", "replace")
        if (static_cast<unsigned char>(c) >= 0x80) c = '?';
    return r;
}

std::vector<std::string_view> split(std::string_view s, std::string_view sep) {
    std::vector<std::string_view> out;
    while (true) {
        const auto i = s.find(sep);
        if (i == std::string_view::npos) {
            out.push_back(s);
            return out;
        }
        out.push_back(s.substr(0, i));
        s.remove_prefix(i + sep.size());
    }
}

bool parse_numeric(const std::string& host, std::uint16_t port, sockaddr_storage& ss, std::size_t& len) noexcept {
    ss = {};
    if (!netsock::startup()) return false;
    sockaddr_in v4{};
    if (inet_pton(AF_INET, host.c_str(), &v4.sin_addr) == 1) {
        v4.sin_family = AF_INET;
#if ASTRALA_MACOS
        v4.sin_len = sizeof v4;
#endif
        v4.sin_port = htons(port);
        std::memcpy(&ss, &v4, sizeof v4);
        len = sizeof v4;
        return true;
    }
    sockaddr_in6 v6{};
    if (inet_pton(AF_INET6, host.c_str(), &v6.sin6_addr) == 1) {
        v6.sin6_family = AF_INET6;
#if ASTRALA_MACOS
        v6.sin6_len = sizeof v6;
#endif
        v6.sin6_port = htons(port);
        std::memcpy(&ss, &v6, sizeof v6);
        len = sizeof v6;
        return true;
    }
    return false;
}

using Clock = std::chrono::steady_clock;

int poll_ms(Clock::time_point deadline) noexcept {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    return static_cast<int>(std::clamp(left, std::chrono::milliseconds{0}, kPollSlice).count());
}

void send_all(netsock::sock_t fd, std::string_view data, const std::stop_token& stop) noexcept {
    const auto deadline = Clock::now() + kWriteTimeout;
    while (!data.empty() && !stop.stop_requested() && Clock::now() < deadline) {
        pollfd p{fd, POLLOUT, 0};
        if (netsock::poll(&p, 1, poll_ms(deadline)) <= 0) continue;
        const auto n = netsock::send_some(fd, data.data(), data.size());   // MSG_NOSIGNAL on Linux
        if (n < 0) {
            const int e = netsock::err();
            if (netsock::would_block(e) || e == EINTR) continue;
            return;
        }
        data.remove_prefix(static_cast<std::size_t>(n));
    }
}

// One connection: read the head (bounded in size and time), answer, half-close, drain briefly, close.
void serve_connection(netsock::Sock fd, const RedirectOptions& opt, bool over_limit, const std::stop_token& stop) noexcept {
    std::string answer;
    if (over_limit) {
        answer = response("503 Service Unavailable");
    } else {
        std::string buf;
        buf.reserve(kRedirectMaxHeadBytes + 4);
        const auto deadline = Clock::now() + kRedirectReadTimeout;
        bool done = false;
        while (!done) {
            if (stop.stop_requested()) return;
            if (Clock::now() >= deadline) break;   // slow client → 400
            pollfd p{fd.get(), POLLIN, 0};
            if (netsock::poll(&p, 1, poll_ms(deadline)) <= 0) continue;
            std::array<char, 4096> chunk{};
            const std::size_t room = std::min(chunk.size(), kRedirectMaxHeadBytes + 4 - buf.size());
            const auto n = netsock::recv_some(fd.get(), chunk.data(), room);
            if (n < 0 && (netsock::would_block(netsock::err()) || netsock::err() == EINTR)) continue;
            if (n <= 0) break;   // EOF or error before the head ended → 400
            const std::size_t from = buf.size() >= 3 ? buf.size() - 3 : 0;
            buf.append(chunk.data(), static_cast<std::size_t>(n));
            if (const auto sep = buf.find("\r\n\r\n", from); sep != std::string::npos) {
                if (sep <= kRedirectMaxHeadBytes) answer = redirect_response(std::string_view(buf).substr(0, sep + 4), opt.public_url, opt.https_port);
                done = true;
            } else if (buf.size() >= kRedirectMaxHeadBytes + 4) {
                done = true;   // oversized head → 400
            }
        }
        if (answer.empty()) answer = response("400 Bad Request");
    }
    send_all(fd.get(), answer, stop);
    (void)netsock::shutdown(fd.get(), netsock::shut_wr);
    const auto drain_deadline = Clock::now() + kDrainTime;
    std::size_t drained = 0;
    while (drained < kDrainBytes && !stop.stop_requested() && Clock::now() < drain_deadline) {
        pollfd p{fd.get(), POLLIN, 0};
        if (netsock::poll(&p, 1, poll_ms(drain_deadline)) <= 0) continue;
        std::array<char, 4096> sink{};
        const auto n = netsock::recv_some(fd.get(), sink.data(), sink.size());
        if (n < 0 && (netsock::would_block(netsock::err()) || netsock::err() == EINTR)) continue;
        if (n <= 0) break;
        drained += static_cast<std::size_t>(n);
    }
}

}   // namespace

std::optional<std::string> https_base(std::string_view public_url, std::string_view host_header, std::uint16_t https_port) {
    if (!public_url.empty()) {
        if (auto netloc = https_netloc(public_url)) return "https://" + *netloc;
    }
    // tlsredirect.https_base: the host argument is used as given (never stripped here); the name is followed by
    // nothing or by ":" and 1 to 5 ASCII digits, anything else is refused.
    const std::string_view host = host_header;
    std::string_view name, rest;
    bool ok = false;
    if (host.starts_with('[')) {
        const auto close = host.find(']');
        name = close == std::string_view::npos ? std::string_view{} : host.substr(0, close + 1);
        rest = close == std::string_view::npos ? std::string_view{} : host.substr(close + 1);
        ok = close != std::string_view::npos && is_bracketed_v6(name);
    } else {
        const auto colon = host.find(':');
        name = colon == std::string_view::npos ? host : host.substr(0, colon);
        rest = colon == std::string_view::npos ? std::string_view{} : host.substr(colon);
        ok = is_plain_host(name);
    }
    if (!rest.empty()) {
        const std::string_view digits = rest.substr(1);
        const bool port_ok = rest.front() == ':' && !digits.empty() && digits.size() <= 5 &&
                             std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; });
        if (!port_ok) ok = false;   // anything after the name must be a port number
    }
    if (!ok) return std::nullopt;
    std::string out = std::format("https://{}", name);
    if (https_port != 443) out += std::format(":{}", https_port);
    return out;
}

std::string location_for(std::string_view target, std::string_view base) {
    std::string_view path = target;
    const bool plain = !path.empty() && path.front() == '/' && path.size() <= kRedirectMaxPath && !path.starts_with("//") &&
                       std::ranges::all_of(path, [](char c) {
                           const auto u = static_cast<unsigned char>(c);
                           return u >= 0x21 && u <= 0x7e && c != '\\';
                       });
    if (!plain) path = "/";
    return std::format("{}{}", base, path);
}

std::string redirect_response(std::string_view head, std::string_view public_url, std::uint16_t https_port) {
    const auto lines = split(head, "\r\n");
    const auto parts = split(lines.front(), " ");
    if (parts.size() != 3 || !parts[2].starts_with("HTTP/1.")) return response("400 Bad Request");
    std::string_view host;
    for (std::size_t i = 1; i < lines.size(); ++i) {
        const std::string_view line = lines[i];
        if (line.size() >= 5) {
            std::string first(line.substr(0, 5));
            std::ranges::transform(first, first.begin(), [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; });
            if (first == "host:") {
                host = py_strip(line.substr(5));
                break;
            }
        }
    }
    const auto base = https_base(public_url, host, https_port);
    if (!base) return response("400 Bad Request");
    return response("308 Permanent Redirect", location_for(parts[1], *base));
}

struct RedirectListener::Impl {
    RedirectOptions options;
    netsock::Sock listen_fd;
    std::uint16_t port = 0;
    std::atomic<std::size_t> open{0};   // connections being served (the Python `_open`)
    struct Worker {
        std::shared_ptr<std::atomic<bool>> done;
        std::jthread thread;
    };
    std::mutex m;                 // guards workers
    std::list<Worker> workers;    // invariant: every started connection thread is here until joined
    std::jthread accept_thread;
    std::once_flag stopped;

    void reap(bool all) {
        std::list<Worker> finished;
        {
            std::lock_guard lock(m);
            for (auto it = workers.begin(); it != workers.end();) {
                if (all || it->done->load()) {
                    auto next = std::next(it);
                    finished.splice(finished.end(), workers, it);
                    it = next;
                } else {
                    ++it;
                }
            }
        }
        if (all)
            for (auto& w : finished) w.thread.request_stop();
        finished.clear();   // joins
    }

    void accept_loop(const std::stop_token& stop) {
        while (!stop.stop_requested()) {
            pollfd p{listen_fd.get(), POLLIN, 0};
            const int r = netsock::poll(&p, 1, static_cast<int>(kPollSlice.count()));
            reap(false);
            if (r <= 0) continue;
            sockaddr_storage peer{};
            netsock::Sock fd = netsock::accept_socket(listen_fd.get(), peer);   // not inherited, non-blocking, no SIGPIPE
            if (!fd.valid()) continue;
            const bool over = open.fetch_add(1) + 1 > kRedirectMaxConnections;
            auto done = std::make_shared<std::atomic<bool>>(false);
            std::lock_guard lock(m);
            workers.push_back(Worker{done, std::jthread([this, done, over, f = std::move(fd)](std::stop_token st) mutable {
                serve_connection(std::move(f), options, over, st);
                open.fetch_sub(1);
                done->store(true);
            })});
        }
    }
};

RedirectListener::RedirectListener(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
RedirectListener::~RedirectListener() { stop(); }
std::uint16_t RedirectListener::port() const noexcept { return impl_->port; }

void RedirectListener::stop() noexcept {
    std::call_once(impl_->stopped, [this] {
        if (impl_->accept_thread.joinable()) {
            impl_->accept_thread.request_stop();
            impl_->accept_thread.join();
        }
        impl_->reap(true);
        impl_->listen_fd.reset();
    });
}

Result<std::unique_ptr<RedirectListener>> RedirectListener::start(RedirectOptions options) {
    sockaddr_storage ss{};
    std::size_t len = 0;
    if (!parse_numeric(options.host, options.port, ss, len))
        return fail("invalid", std::format("The redirect listener host must be a numeric address: {}", options.host));
    auto impl = std::make_unique<Impl>();
    impl->options = std::move(options);
    impl->listen_fd = netsock::open_socket(ss.ss_family, SOCK_STREAM, 0);   // not inherited, non-blocking
    if (!impl->listen_fd.valid()) return fail("io", std::format("socket: {}", netsock::error_text(netsock::err())));
    const netsock::sock_t fd = impl->listen_fd.get();
    netsock::exclusive_bind(fd);   // POSIX SO_REUSEADDR; Windows SO_EXCLUSIVEADDRUSE (a busy port stays refused)
    if (netsock::bind_to(fd, reinterpret_cast<const sockaddr*>(&ss), len) != 0)   // C API boundary
        return fail("io", std::format("Cannot bind the redirect port {}: {}", impl->options.port, netsock::error_text(netsock::err())));
    if (::listen(fd, kBacklog) != 0) return fail("io", std::format("listen: {}", netsock::error_text(netsock::err())));
    sockaddr_storage bound{};
    if (!netsock::local_address(fd, bound)) return fail("io", "getsockname failed");
    impl->port = netsock::port_of(bound);
    Impl* raw = impl.get();
    impl->accept_thread = std::jthread([raw](std::stop_token st) { raw->accept_loop(st); });
    return std::make_unique<RedirectListener>(std::move(impl));
}

}   // namespace astrala::tls
