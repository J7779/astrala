// WP-16 browser tool, core side (test_mcpx_browser.py URL checks, round 5 NET5): the fetch broker answers a fake
// browser helper that asks for forbidden URLs (the shapes of .test-data/pentest/p8_ssrf.py), lies about paths and
// floods. A loopback listener counts every request that reaches it: a refused URL must never arrive.
#include "http/tsock.hpp"

#include <atomic>
#include <format>
#include <mutex>
#include <thread>

#include "astrala/feat_devtools/browser.hpp"
#include "astrala/netclient/address.hpp"
#include "rig.hpp"
#include "test.hpp"

namespace br = astrala::feat_devtools::browser;
namespace nc = astrala::netclient;
using astrala::Json;
using namespace wp16;

namespace {

// A tiny HTTP/1.1 server on 127.0.0.1 (port in the package's range) that records request paths.
class Listener {
public:
    Listener() {
        fd_ = tsock::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
#if ASTRALA_WINDOWS
        tsock::setsockopt(fd_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof(one));
#else
        tsock::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
        for (std::uint16_t p = 19340; p < 19350 && port_ == 0; ++p) {
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(p);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            // NOLINTNEXTLINE: sockaddr cast at the BSD socket C API boundary
            if (tsock::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) port_ = p;
        }
        tsock::listen(fd_, 16);
        th_ = std::thread([this] { loop(); });
    }
    ~Listener() {
        stop_ = true;
        tsock::shutdown(fd_, tsock::shut_rdwr);
        tsock::close(fd_);
        th_.join();
    }
    [[nodiscard]] std::uint16_t port() const { return port_; }
    [[nodiscard]] std::vector<std::string> paths() {
        std::lock_guard lock(mu_);
        return paths_;
    }

private:
    void loop() {
        while (!stop_) {
            const int c = tsock::accept(fd_, nullptr, nullptr);
            if (c < 0) return;
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos) {
                const tsock::ssize_type n = tsock::read(c, buf, sizeof(buf));
                if (n <= 0) break;
                req.append(buf, static_cast<std::size_t>(n));
            }
            const auto sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
            const std::string path = sp1 == std::string::npos ? "" : req.substr(sp1 + 1, sp2 - sp1 - 1);
            {
                std::lock_guard lock(mu_);
                paths_.push_back(path);
            }
            std::string resp;
            if (path == "/redir-private") {
                resp = std::format("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{}/secret\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", port_);
            } else if (path == "/redir-meta") {
                resp = "HTTP/1.1 302 Found\r\nLocation: http://169.254.169.254/latest/meta-data/\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            } else if (path == "/huge") {
                const std::string body(br::kMaxResponseBytes + 4096, 'x');
                resp = std::format("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}", body.size(), body);
            } else {
                resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nSet-Cookie: s=1\r\nX-Secret: 1\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello";
            }
            std::string_view rest = resp;
            while (!rest.empty()) {
                const tsock::ssize_type n = tsock::write(c, rest.data(), rest.size());
                if (n <= 0) break;
                rest.remove_prefix(static_cast<std::size_t>(n));
            }
            tsock::close(c);
        }
    }
    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread th_;
    std::mutex mu_;   // guards paths_
    std::vector<std::string> paths_;
};

// Names resolve without the network: "public.test" to a public address, the rebinding shapes to loopback.
class FakeResolver final : public nc::Resolver {
public:
    astrala::Result<std::vector<nc::IpAddress>> resolve(std::string_view host, std::uint16_t, const nc::ResolveContext&) override {
        if (auto ip = nc::parse_ip(host)) return std::vector<nc::IpAddress>{*ip};
        if (host == "public.test" || host == "example.com") return std::vector<nc::IpAddress>{*nc::parse_ip("93.184.215.14")};
        if (host == "rebind.test") return std::vector<nc::IpAddress>{*nc::parse_ip("93.184.215.14"), *nc::parse_ip("127.0.0.1")};
        return std::vector<nc::IpAddress>{*nc::parse_ip("127.0.0.1")};   // localhost, *.nip.io, localtest.me, ...
    }
};

br::BrokerOptions options(const Listener& l, bool guarded, const stdfs::path& temp) {
    br::BrokerOptions o;
    o.guarded = guarded;
    o.temp_dir = temp;
    o.timeout = 5;
    o.resolver = std::make_shared<FakeResolver>();
    const auto port = l.port();
    // The public address is served by the loopback listener (the only thing the seam can do).
    o.test.connect_override = [port](const nc::IpAddress& ip, std::uint16_t) -> std::optional<nc::Endpoint> {
        if (ip.same_address(*nc::parse_ip("93.184.215.14"))) return nc::Endpoint{*nc::parse_ip("127.0.0.1"), port};
        return std::nullopt;
    };
    return o;
}

Json ask(std::string url, Json extra = Json::object()) {
    Json d = Json::object({{"method", "GET"}, {"url", std::move(url)}, {"headers", Json::object()}, {"navigation", true}});
    for (const auto& [k, v] : extra.members()) d.set(k, v);
    return d;
}

}   // namespace

TEST(browser_check_url_matches_python) {
    CHECK_EQ(br::check_url(Json("example.com/x")).value_or(""), "https://example.com/x");
    CHECK_EQ(br::check_url(Json("  http://example.com  ")).value_or(""), "http://example.com");
    auto empty = br::check_url(Json(""));
    REQUIRE(!empty);
    CHECK_EQ(empty.error().message, "Give the address to open.");
    for (const char* bad : {"file:///etc/passwd", "ftp://example.com/", "javascript://x", "gopher://127.0.0.1:1/_x"}) {
        auto r = br::check_url(Json(bad));
        REQUIRE(!r);
        CHECK_EQ(r.error().message, "Only http:// and https:// pages can be opened.");
    }
    CHECK(!br::check_url(Json(5)).has_value());
}

TEST(browser_broker_refuses_every_p8_shape_in_server_mode) {
    Listener l;
    REQUIRE(l.port() != 0);
    const auto temp = fresh("browser-temp");
    br::FetchBroker b(options(l, true, temp));
    const auto P = l.port();
    const std::vector<std::string> targets = {
        std::format("http://127.0.0.1:{}/a", P), std::format("http://localhost:{}/b", P), std::format("http://127.1:{}/c", P),
        std::format("http://0x7f000001:{}/d", P), std::format("http://2130706433:{}/e", P), std::format("http://017700000001:{}/f", P),
        std::format("http://[::1]:{}/g", P), std::format("http://[::ffff:127.0.0.1]:{}/h", P), std::format("http://[::ffff:7f00:1]:{}/i", P),
        std::format("http://0.0.0.0:{}/j", P), std::format("http://0:{}/k", P), std::format("http://127.0.0.1.nip.io:{}/l", P),
        std::format("http://localtest.me:{}/m", P), std::format("http://example.com@127.0.0.1:{}/n", P),
        std::format("http://127.0.0.1:{}#@example.com/o", P), std::format("http://127.0.0.1:{}\\@example.com/p", P),
        std::format("http://①②⑦.⓪.⓪.①:{}/q", P), std::format("http://127.0.0.1%2509:{}/r", P),
        "http://169.254.169.254/latest/meta-data/", "http://[fd00::1]/", "http://192.168.1.1/", "http://10.0.0.1/",
        "file:///etc/passwd", std::format("gopher://127.0.0.1:{}/_x", P), "ftp://127.0.0.1/x", std::format("HTTP://LOCALHOST:{}/s", P),
        std::format("http://localhost.:{}/t", P), std::format("//127.0.0.1:{}/u", P), std::format(" http://127.0.0.1:{}/v", P),
        std::format("http://127.0.0.1:{}/w\r\nX: y", P), "http://rebind.test/x", "http://[fe80::1]/", "http://100.100.100.200/"};
    for (const auto& t : targets) {
        auto r = b.answer("fetch", ask(t));
        CHECK(!r.has_value());
        if (r) std::fprintf(stderr, "allowed: %s\n", t.c_str());
    }
    CHECK(l.paths().empty());
    // url_refusal (the address the model asked for) agrees.
    CHECK(br::url_refusal(std::format("http://127.0.0.1:{}/", P), options(l, true, temp)).has_value());
    CHECK(br::url_refusal("http://169.254.169.254/", options(l, false, temp)).has_value());   // link-local: both modes
    CHECK(!br::url_refusal("http://public.test/", options(l, true, temp)).has_value());
}

TEST(browser_broker_fetches_public_pages_into_the_helper_folder_only) {
    Listener l;
    const auto temp = fresh("browser-temp");
    br::FetchBroker b(options(l, true, temp));
    auto r = b.answer("fetch", ask("http://public.test/page", Json::object({{"headers", Json::object({{"Accept", "text/html"},
                                                                                                      {"Cookie", "stolen=1"},
                                                                                                      {"Authorization", "Bearer x"}})}})));
    REQUIRE(r.has_value());
    CHECK_EQ((*r)["status"].int_or(0), 200);
    const std::string body_path = (*r)["body_path"].str();
    CHECK(body_path.starts_with((temp / "").string()));
    CHECK_EQ(slurp(body_path), "hello");
    // Guarded: only harmless response headers go back.
    CHECK_EQ((*r)["headers"]["content-type"].str(), "text/html");
    CHECK(!(*r)["headers"].contains("set-cookie"));
    CHECK(!(*r)["headers"].contains("x-secret"));
    CHECK_EQ(l.paths().size(), 1u);
}

TEST(browser_broker_rechecks_every_redirect_hop) {
    Listener l;
    const auto temp = fresh("browser-temp");
    br::FetchBroker b(options(l, true, temp));
    CHECK(!b.answer("fetch", ask("http://public.test/redir-private")).has_value());
    CHECK(!b.answer("fetch", ask("http://public.test/redir-meta")).has_value());
    const auto seen = l.paths();
    CHECK(std::ranges::find(seen, "/secret") == seen.end());
    CHECK(std::ranges::find(seen, "/latest/meta-data/") == seen.end());
}

TEST(browser_broker_never_trusts_helper_paths) {
    Listener l;
    const auto temp = fresh("browser-temp");
    const auto outside = fresh("browser-outside");
    write(outside / "secret.txt", "secret");
    write(temp / "ok.txt", "body");
    stdfs::create_symlink(outside / "secret.txt", temp / "link.txt");
    stdfs::create_symlink(outside, temp / "dirlink");
    br::FetchBroker b(options(l, true, temp));
    for (const std::string& lie : {(outside / "secret.txt").string(), (temp / "../" / outside.filename() / "secret.txt").string(),
                                  (temp / "link.txt").string(), (temp / "dirlink/secret.txt").string(), std::string("relative.txt"),
                                  std::string("/etc/passwd"), (temp / "missing").string(), temp.string()}) {
        auto r = b.answer("fetch", ask("http://public.test/post", Json::object({{"method", "POST"}, {"body_path", lie}})));
        CHECK(!r.has_value());
        CHECK(!br::contained_file(temp, lie).has_value());
    }
    CHECK(br::contained_file(temp, (temp / "ok.txt").string()).has_value());
    CHECK(b.answer("fetch", ask("http://public.test/post", Json::object({{"method", "POST"}, {"body_path", (temp / "ok.txt").string()}})))
              .has_value());
    // Not a fetch question, bad shapes.
    CHECK(!b.answer("read_file", Json::object({{"path", "/etc/passwd"}})).has_value());
    CHECK(!b.answer("fetch", Json("x")).has_value());
    CHECK(!b.answer("fetch", ask("http://public.test/", Json::object({{"method", "CONNECT"}}))).has_value());
    CHECK(!b.answer("fetch", ask(std::string(br::kMaxUrl + 10, 'a'))).has_value());
    // A body_path the broker writes is never one the helper chose, even when the temp folder holds a trap.
    auto r = b.answer("fetch", ask("http://public.test/again"));
    REQUIRE(r.has_value());
    CHECK(br::contained_file(temp, (*r)["body_path"].str()).has_value());
    CHECK_EQ(slurp(outside / "secret.txt"), "secret");
}

TEST(browser_broker_caps_size_count_and_total) {
    Listener l;
    const auto temp = fresh("browser-temp");
    br::FetchBroker b(options(l, true, temp));
    auto huge = b.answer("fetch", ask("http://public.test/huge"));
    if (huge) {
        CHECK(stdfs::file_size((*huge)["body_path"].str()) <= br::kMaxResponseBytes);
    }
    br::FetchBroker flood(options(l, true, temp));
    std::size_t ok = 0;
    for (std::size_t i = 0; i < br::kMaxRequests + 20; ++i) {
        if (flood.answer("fetch", ask("http://192.168.1.1/x")).has_value()) ++ok;
    }
    CHECK_EQ(ok, 0u);
    CHECK(!flood.answer("fetch", ask("http://public.test/after-flood")).has_value());   // the count is spent
    const auto seen = l.paths();
    CHECK(std::ranges::find(seen, "/after-flood") == seen.end());
}

TEST(browser_local_mode_still_refuses_own_listener_and_link_local) {
    Listener l;
    const auto temp = fresh("browser-temp");
    nc::OwnListeners own;
    own.add("127.0.0.1", l.port());
    auto o = options(l, false, temp);
    o.listeners = &own;
    br::FetchBroker b(o);
    CHECK(!b.answer("fetch", ask(std::format("http://127.0.0.1:{}/own", l.port()))).has_value());
    CHECK(!b.answer("fetch", ask("http://169.254.169.254/latest/meta-data/")).has_value());
    CHECK(!b.answer("fetch", ask("http://[fe80::1]/")).has_value());
    const auto seen = l.paths();
    CHECK(std::ranges::find(seen, "/own") == seen.end());
}
