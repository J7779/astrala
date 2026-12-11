// A fake web site on a loopback port and a netclient set-up that sends every public name to it (shared by the
// crawler tests and the concurrency test).
#pragma once

#include <atomic>
#include <format>
#include <map>
#include <mutex>
#include <thread>

#include "astrala/feat_knowledge/crawler.hpp"
#include "astrala/netclient/guard.hpp"
#include "sock.hpp"

namespace kbtest {

using namespace astrala;
using namespace astrala::feat_knowledge;


inline constexpr std::uint16_t kSitePort = 18852;
inline constexpr std::uint16_t kInnerPort = 18853;   // "inside the server's network": must never be reached in server mode

struct Reply {
    int status = 200;
    std::string type = "text/html", body, extra;
};

// A minimal HTTP/1.1 server: one request per connection.
class FakeSite {
public:
    FakeSite(std::uint16_t port, std::map<std::string, Reply> pages) : pages_(std::move(pages)) {
        fd_ = testsock::listen_loopback(port, 16, ok_);
        thread_ = std::jthread([this](std::stop_token st) { loop(st); });
    }
    ~FakeSite() {
        thread_.request_stop();
        thread_.join();
        testsock::close(fd_);
    }
    [[nodiscard]] bool ok() const { return ok_; }
    [[nodiscard]] std::vector<std::string> hits() {
        const std::lock_guard l(mu_);
        return hits_;
    }

private:
    void loop(std::stop_token st) {
        while (!st.stop_requested()) {
            if (!testsock::readable(fd_, 50)) continue;
            const testsock::Sock c = testsock::accept(fd_);
            if (c == testsock::kNone) continue;
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const long n = testsock::recv(c, buf, sizeof buf);
                if (n <= 0) break;
                req.append(buf, static_cast<std::size_t>(n));
            }
            const auto sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
            const std::string path = sp1 == std::string::npos || sp2 == std::string::npos ? "/" : req.substr(sp1 + 1, sp2 - sp1 - 1);
            {
                const std::lock_guard l(mu_);
                hits_.push_back(path);
            }
            Reply r;
            if (auto it = pages_.find(path); it != pages_.end()) r = it->second;
            else r = Reply{404, "text/plain", "missing", ""};
            const std::string head = std::format("HTTP/1.1 {} X\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\n{}\r\n", r.status, r.type,
                                                 r.body.size(), r.extra);
            const std::string all = head + r.body;
            std::size_t off = 0;
            while (off < all.size()) {
                const long n = testsock::send(c, all.data() + off, all.size() - off);
                if (n <= 0) break;
                off += static_cast<std::size_t>(n);
            }
            testsock::close(c);
        }
    }
    testsock::Sock fd_ = testsock::kNone;
    bool ok_ = false;
    std::map<std::string, Reply> pages_;
    std::mutex mu_;
    std::vector<std::string> hits_;
    std::jthread thread_;
};

class PublicResolver final : public netclient::Resolver {
public:
    Result<std::vector<netclient::IpAddress>> resolve(std::string_view host, std::uint16_t, const netclient::ResolveContext&) override {
        if (host == "localhost" || host.ends_with(".localhost")) return std::vector<netclient::IpAddress>{*netclient::parse_ip("127.0.0.1")};
        return std::vector<netclient::IpAddress>{*netclient::parse_ip("93.184.216.34")};
    }
};

inline netclient::ClientOptions client_to(std::uint16_t port) {
    netclient::ClientOptions o;
    o.resolver = std::make_shared<PublicResolver>();
    o.test.connect_override = [port](const netclient::IpAddress& ip, std::uint16_t) -> std::optional<netclient::Endpoint> {
        if (ip.to_string() == "93.184.216.34") return netclient::Endpoint{*netclient::parse_ip("127.0.0.1"), port};
        return std::nullopt;
    };
    return o;
}

inline std::string html(std::string_view title, std::string_view body, std::string_view links) {
    return std::format("<html><head><title>{}</title></head><body><p>{}</p>{}</body></html>", title, body, links);
}

inline std::map<std::string, Reply> site() {
    std::map<std::string, Reply> p;
    p["/robots.txt"] = {200, "text/plain", "User-agent: *\nDisallow: /secret\n", ""};
    p["/"] = {200, "text/html", html("Home", "Welcome to the home page of the site.",
                                     "<a href='/a'>a</a><a href='/secret/x'>s</a><a href='/big'>big</a><a href='/img.png'>i</a>"
                                     "<a href='http://other.test/'>o</a><a href='/redir'>r</a><a href='/text'>t</a><a href='/dup'>d</a>"
                                     "<a href='/bin'>b</a><a href='http://127.0.0.1:18853/inner'>inner</a><a href='/a?utm_source=x#frag'>again</a>"),
              ""};
    p["/a"] = {200, "text/html", html("Page A", "Alpha page text about telescopes.", "<a href='/b'>b</a>"), ""};
    p["/dup"] = {200, "text/html", html("Page A", "Alpha page text about telescopes.", "<a href='/b'>b</a>"), ""};
    p["/b"] = {200, "text/html", html("Page B", "Beta page text about domes.", "<a href='/c'>c</a>"), ""};
    p["/c"] = {200, "text/html", html("Page C", "Too deep.", ""), ""};
    p["/big"] = {200, "text/html", html("Big", std::string(20000, 'x'), ""), ""};
    p["/text"] = {200, "text/plain; charset=utf-8", "Plain text page.", ""};
    p["/bin"] = {200, "application/octet-stream", "\x01\x02", ""};
    p["/redir"] = {302, "text/plain", "", "Location: http://127.0.0.1:18853/inner\r\n"};
    p["/secret/x"] = {200, "text/html", html("Secret", "Hidden.", ""), ""};
    return p;
}

inline PageExtractor plain() {
    return [](std::string_view, std::string_view body, std::stop_token) -> Result<std::string> { return std::string(body); };
}

}   // namespace kbtest
