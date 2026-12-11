// Item 35 (2026-12-09): the server's own listening sockets are declared to the guarded clients' registry, so no
// guarded fetch (both policies) reaches this app's own API: directly under any spelling of this machine, through a
// redirect from an outside-looking site, or through a name that resolves to an outside address AND loopback. Real
// sockets throughout; the outside world is a fake resolver plus the client's connect seam (loopback only).
#include "http/tsock.hpp"   // POSIX sockets / Winsock

#if !ASTRALA_WINDOWS
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include <cstring>

#include <algorithm>
#include <atomic>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "astrala/app/pipeline.hpp"
#include "astrala/http/router.hpp"
#include "astrala/http/server.hpp"
#include "support.hpp"
#include "test.hpp"

#if ASTRALA_HAVE_NETCLIENT
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/guard.hpp"

using astrala::Json;
using astrala::app::Context;
using astrala::app::Feature;
using astrala::app::HandlerResult;
using astrala::app::JsonReply;
using astrala::app::Method;
using astrala::app::PolicyRule;
using astrala::app::Reply;
using astrala::app::Role;
using astrala::app::Routes;
using astrala::app::Services;
using astrala::app::methods;
using astrala::testing::TestApp;
namespace nc = astrala::netclient;

namespace {

std::atomic<int> g_own_hits{0};

constexpr PolicyRule kOwnPolicy[] = {{methods(Method::get), R"(^/api/own/probe$)", Role::public_}};
const Feature& own_probe_feature() {
    static const Feature f{.name = "ownprobe", .order = 100, .policy = kOwnPolicy, .schema = {},
                           .install = [](Routes& routes, Services&) -> astrala::Status {
                               return routes.get("/api/own/probe", [](Context&) -> HandlerResult {
                                   g_own_hits.fetch_add(1);
                                   return Reply(JsonReply{Json::object({{"owner_data", "conversations"}}), 200, {}});
                               });
                           },
                           .startup = {}, .shutdown = {}, .maintenance = {}};
    return f;
}

const nc::IpAddress kOutside = *nc::parse_ip("93.184.216.34");   // a public address; never really connected to

// Names the test controls; every other name goes to the system resolver (localhost, this machine's host name).
class FakeResolver final : public nc::Resolver {
public:
    std::map<std::string, std::vector<nc::IpAddress>> names;
    astrala::Result<std::vector<nc::IpAddress>> resolve(std::string_view host, std::uint16_t port, const nc::ResolveContext& ctx) override {
        if (auto it = names.find(std::string(host)); it != names.end()) return it->second;
        return system_.resolve(host, port, ctx);
    }

private:
    nc::SystemResolver system_;
};

// The "outside" site: answers /go?to=<url> with a 302 to that URL, and /v1/models like a local model server.
struct FakeSite {
    std::unique_ptr<astrala::http::Server> server;
    std::atomic<int> hits{0};
    FakeSite() {
        auto router = std::make_shared<astrala::http::Router>();
        (void)router->get("/go", [this](astrala::http::Request& r) -> astrala::Result<astrala::http::Response> {
            hits.fetch_add(1);
            const std::string q(r.raw_query());
            const auto at = q.find("to=");
            return astrala::http::Response::redirect(at == std::string::npos ? std::string("/") : q.substr(at + 3), 302);
        });
        (void)router->get("/v1/models", [this](astrala::http::Request&) -> astrala::Result<astrala::http::Response> {
            hits.fetch_add(1);
            return astrala::http::Response::json_text(R"({"data":[{"id":"local-model"}]})");
        });
        astrala::http::ServerOptions o;
        o.host = "127.0.0.1";
        o.port = 0;
        server = std::make_unique<astrala::http::Server>(router, std::move(o));
        if (!server->start()) std::abort();
    }
    ~FakeSite() { server->stop(std::chrono::milliseconds(0)); }
    [[nodiscard]] std::uint16_t port() const noexcept { return server->port(); }
};

// This machine's first non-loopback IPv4 address and its host name, when it has them.
std::optional<std::string> lan_address() {
#if ASTRALA_WINDOWS
    // The address a UDP socket "connected" to a private address would use (nothing is sent).
    const int s = tsock::socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return std::nullopt;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(1);
    ::inet_pton(AF_INET, "10.255.255.255", &to.sin_addr);
    sockaddr_in me{};
    tsock::socklen_type len = sizeof me;
    std::optional<std::string> out;
    if (tsock::connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof to) == 0 &&   // C API boundary
        tsock::getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0 && me.sin_addr.s_addr != htonl(INADDR_LOOPBACK) &&
        me.sin_addr.s_addr != 0) {
        char buf[INET_ADDRSTRLEN] = {};
        if (::inet_ntop(AF_INET, &me.sin_addr, buf, sizeof buf) != nullptr) out = std::string(buf);
    }
    tsock::close(s);
    return out;
#else
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return std::nullopt;
    std::optional<std::string> out;
    for (ifaddrs* i = list; i != nullptr && !out; i = i->ifa_next) {
        if (i->ifa_addr == nullptr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_UP) == 0 ||
            (i->ifa_flags & IFF_LOOPBACK) != 0)
            continue;
        sockaddr_in in{};
        std::memcpy(&in, i->ifa_addr, sizeof in);
        char buf[INET_ADDRSTRLEN] = {};
        if (::inet_ntop(AF_INET, &in.sin_addr, buf, sizeof buf) != nullptr) out = std::string(buf);
    }
    ::freeifaddrs(list);
    return out;
#endif
}
std::optional<std::string> host_name() {
    tsock::startup();
    char buf[256] = {};
    if (::gethostname(buf, sizeof buf - 1) != 0 || buf[0] == '\0') return std::nullopt;
    return std::string(buf);
}

struct Harness {
    std::shared_ptr<FakeResolver> resolver = std::make_shared<FakeResolver>();
    FakeSite site;
    std::mutex mutex;
    std::vector<std::uint16_t> connects;   // every port the client really connected to (guarded by mutex)

    nc::Client client(nc::Policy policy) {
        nc::ClientOptions o;
        o.resolver = resolver;
        const std::uint16_t site_port = site.port();
        o.test.connect_override = [this, site_port](const nc::IpAddress& ip, std::uint16_t port) -> std::optional<nc::Endpoint> {
            std::lock_guard lock(mutex);
            connects.push_back(port);
            if (ip.same_address(kOutside)) return nc::Endpoint{*nc::parse_ip("127.0.0.1"), site_port};
            return std::nullopt;
        };
        return nc::Client(std::move(policy), std::move(o));
    }
    [[nodiscard]] bool connected_to(std::uint16_t port) {
        std::lock_guard lock(mutex);
        return std::ranges::find(connects, port) != connects.end();
    }
};

nc::Limits quick() {
    nc::Limits l;
    l.connect_timeout = std::chrono::milliseconds(2000);
    l.total_timeout = std::chrono::milliseconds(4000);
    return l;
}

}   // namespace

TEST(guarded_clients_never_reach_the_servers_own_listener) {
    g_own_hits = 0;
    Harness h;
    h.resolver->names["outside.example"] = {kOutside};
    h.resolver->names["mixed.example"] = {kOutside, *nc::parse_ip("127.0.0.1")};
    h.resolver->names["rebind.example"] = {*nc::parse_ip("127.0.0.1")};
    {
        TestApp app({.features = {&own_probe_feature()}, .mode = "local", .name = "own-listener"});
        REQUIRE(app.ok());
        const std::uint16_t P = app.port();   // an ephemeral port: declared after the bind
        REQUIRE(P != 0);
        // The ephemeral port is declared, and it is a port this process really listens on.
        const auto declared = astrala::app::own_listener_list();
        CHECK(std::ranges::any_of(declared, [&](const auto& l) { return l.second == P; }));
        const auto ports = astrala::app::listening_ports_of_this_process();
        CHECK(std::ranges::find(ports, P) != ports.end());
        // The route answers a plain (unguarded) request: the refusals below are the guard's, not a missing route.
        CHECK_EQ(app.get("/api/own/probe").status, 200);
        g_own_hits = 0;

        std::vector<std::string> hosts = {"127.0.0.1", "localhost", "0.0.0.0", "[::1]", "127.1", "2130706433",
                                          "[::ffff:127.0.0.1]", "LOCALHOST", "rebind.example", "mixed.example"};
        if (auto ip = lan_address()) hosts.push_back(*ip);
        if (auto name = host_name()) hosts.push_back(*name);
        std::string seen;
        for (const auto& [label, policy] : {std::pair{"public_only", nc::Policy::public_only()},
                                            std::pair{"local_owner", nc::Policy::local_owner()}}) {
            auto client = h.client(policy);
            for (const auto& host : hosts) {
                const std::string target = std::format("http://{}:{}/api/own/probe", host, P);
                // directly
                auto direct = client.fetch({.url = target}, quick());
                if (direct || direct.error().code != "blocked")
                    ::astrala::test::report("reached", std::format("{} direct {} -> {}", label, target,
                                                                   direct ? std::to_string(direct->status) : direct.error().code + ": " + direct.error().message),
                                            std::source_location::current());
                // as the target of a redirect from an outside-looking site
                auto via = client.fetch({.url = std::format("http://outside.example/go?to={}", target)}, quick());
                if (via || via.error().code != "blocked")
                    ::astrala::test::report("reached", std::format("{} redirect {} -> {}", label, target,
                                                                   via ? std::to_string(via->status) : via.error().code + ": " + via.error().message),
                                            std::source_location::current());
                if (std::string_view(label) == "local_owner" && !direct)
                    seen += std::format("  {} -> {}\n", host, direct.error().message);
            }
        }
        std::fputs(std::format("  local_owner refusals:\n{}", seen).c_str(), stderr);
        CHECK(h.site.hits.load() > 0);   // the redirects really came from the fake site
        CHECK_EQ(g_own_hits.load(), 0);  // no request reached the app's own route
        CHECK(!h.connected_to(P));       // not one connection was even attempted to P

        // Another port on loopback is still allowed for the owner (LM Studio, Ollama), directly and redirected.
        auto local = h.client(nc::Policy::local_owner());
        auto models = local.fetch({.url = std::format("http://127.0.0.1:{}/v1/models", h.site.port())}, quick());
        REQUIRE(models.has_value());
        CHECK_EQ(models->status, 200);
        auto models2 = local.fetch({.url = std::format("http://localhost:{}/v1/models", h.site.port())}, quick());
        CHECK(models2.has_value() && models2->status == 200);
        auto public_models = h.client(nc::Policy::public_only()).fetch({.url = std::format("http://127.0.0.1:{}/v1/models", h.site.port())}, quick());
        CHECK(!public_models && public_models.error().code == "blocked");   // public_only: no loopback at all

        // After shutdown nothing of this server is declared any more.
        app.app().shutdown();
        CHECK(!std::ranges::any_of(astrala::app::own_listener_list(), [&](const auto& l) { return l.second == P; }));
    }
    CHECK(astrala::app::own_listener_list().empty());
}

// The registration API: a port 0 cannot be declared (the server then refuses to serve); register / remove pairs.
TEST(own_listener_registration_rules) {
    CHECK(!astrala::app::register_own_listener("127.0.0.1", 0).has_value());
    REQUIRE(astrala::app::register_own_listener("127.0.0.1", 18340).has_value());
    CHECK(nc::own_listeners().has_port(18340));
    astrala::app::unregister_own_listener("127.0.0.1", 18340);
    CHECK(!nc::own_listeners().has_port(18340));
}

namespace {
// A ByteStream over one end of a socketpair (blocking), to hand the server a connection the way the TLS listener does.
class PairStream final : public astrala::ByteStream {
public:
    explicit PairStream(int fd) : fd_(fd) {}
    ~PairStream() override { close(); }
    astrala::Result<std::size_t> read(std::span<std::byte> into) override {
        const auto n = tsock::read(fd_.load(), into.data(), into.size());
        if (n < 0) return std::unexpected(astrala::Error{"io", "read", 500});
        return static_cast<std::size_t>(n);
    }
    astrala::Status write(std::span<const std::byte> data) override {
        std::size_t done = 0;
        while (done < data.size()) {
            const auto n = tsock::write(fd_.load(), data.data() + done, data.size() - done);
            if (n <= 0) return std::unexpected(astrala::Error{"io", "write", 500});
            done += static_cast<std::size_t>(n);
        }
        return {};
    }
    void close() noexcept override {
        const int fd = fd_.exchange(-1);
        if (fd >= 0) {
            (void)tsock::shutdown(fd, tsock::shut_rdwr);
            (void)tsock::close(fd);
        }
    }
    void set_timeouts(std::chrono::milliseconds, std::chrono::milliseconds) noexcept override {}

private:
    std::atomic<int> fd_;
};
}   // namespace

// TLS mode (listen_streams_only): a connection the TLS listener hands over before add_own_listener waits; it is
// served only once the listener is declared. And the declared TLS port is removed at shutdown.
TEST(no_request_is_served_before_the_listener_is_declared) {
    g_own_hits = 0;
    TestApp app({.features = {&own_probe_feature()}, .mode = "local", .name = "own-gate", .listen = false});
    REQUIRE(app.ok());
    REQUIRE(app.app().listen_streams_only().has_value());
    int fds[2] = {-1, -1};
    REQUIRE(tsock::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    REQUIRE(app.app().serve_stream(std::make_unique<PairStream>(fds[0]), "127.0.0.1", 50000, true).has_value());
    const std::string req = "GET /api/own/probe HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    REQUIRE(tsock::write(fds[1], req.data(), req.size()) == static_cast<tsock::ssize_type>(req.size()));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK_EQ(g_own_hits.load(), 0);   // still waiting: nothing is served before the declaration
    REQUIRE(app.app().add_own_listener("127.0.0.1", 18341).has_value());
    std::string got;
    char buf[4096];
    for (tsock::ssize_type n; (n = tsock::read(fds[1], buf, sizeof buf)) > 0;) got.append(buf, static_cast<std::size_t>(n));
    tsock::close(fds[1]);
    CHECK(got.starts_with("HTTP/1.1 200"));
    CHECK_EQ(g_own_hits.load(), 1);
    CHECK(nc::own_listeners().has_port(18341));
    app.app().shutdown();
    CHECK(!nc::own_listeners().has_port(18341));
}
#endif
