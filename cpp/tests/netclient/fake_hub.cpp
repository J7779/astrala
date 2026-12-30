// Loopback fake of a file host and of the Hugging Face Hub, for the netclient download tests (never the internet;
// C++ port of the former fake_hub.py).
//
// Usage: astrala-test-netclient-hub PORT DATA_DIR [RATE_BYTES_PER_S] [SALT]      (binds 127.0.0.1 only)
//   GET/HEAD /files/<name>                       DATA_DIR/files/<name>; strong ETag (sha256 + SALT); Range and If-Range
//   HEAD/GET /<org>/<name>/resolve/<rev>/<path>  DATA_DIR/repos/<org>--<name>/<path>; rev = main or the commit
//            large files (>= 1024 bytes): 302 to http://cdn.<Host>/cdn/<sha256> (Host itself for 127.0.0.1) with
//            X-Linked-Etag / X-Linked-Size
//            small files: 200 with the git blob sha1 as ETag
//   GET /cdn/<sha256>                            the blob; refuses requests that carry Authorization
//   repo org/gated needs "Authorization: Bearer hf_test" on resolve.
// Every request is appended to DATA_DIR/requests.log as "METHOD PATH range=<Range> ifrange=<If-Range> auth=<yes|no>"
// (None for a header that is absent).
#if ASTRALA_MACOS
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/sha.h>
#endif
#if !ASTRALA_WINDOWS
#include <signal.h>
#endif

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if !ASTRALA_WINDOWS
#include <sys/socket.h>
#endif
#if !ASTRALA_MACOS && !ASTRALA_WINDOWS && !defined(SO_NOSIGPIPE)
// Shim until cpp/tests/mini_http.hpp (shared, not this folder's) guards its macOS-only SO_NOSIGPIPE: an option number no
// system has, so that setsockopt fails with ENOPROTOOPT and changes nothing. This program ignores SIGPIPE (main).
#define SO_NOSIGPIPE (-1)
#define ASTRALA_FAKE_HUB_NOSIGPIPE_SHIM 1
#endif
#include "mini_http.hpp"   // cpp/tests/mini_http.hpp
#if ASTRALA_FAKE_HUB_NOSIGPIPE_SHIM
#undef SO_NOSIGPIPE
#endif

namespace stdfs = std::filesystem;
using Headers = std::vector<std::pair<std::string, std::string>>;

namespace {

std::string g_data;
long long g_rate = 0;
std::string g_salt;
std::mutex g_log;

std::string hex(const unsigned char* d, std::size_t n) {
    std::string out;
    for (std::size_t i = 0; i < n; ++i) out += std::format("{:02x}", d[i]);
    return out;
}
std::string sha256(std::string_view s) {
#if ASTRALA_MACOS
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(s.data(), static_cast<CC_LONG>(s.size()), d);
#else
    unsigned char d[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(s.data()), s.size(), d);
#endif
    return hex(d, sizeof d);
}
std::string sha1(std::string_view s) {
#if ASTRALA_MACOS
    unsigned char d[CC_SHA1_DIGEST_LENGTH];
    CC_SHA1(s.data(), static_cast<CC_LONG>(s.size()), d);
#else
    unsigned char d[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(s.data()), s.size(), d);
#endif
    return hex(d, sizeof d);
}
std::string commit_of(const std::string& repo) { return sha1(repo + g_salt); }

std::optional<std::string> read_file(const stdfs::path& p) {
    std::error_code ec;
    if (!stdfs::is_regular_file(p, ec)) return std::nullopt;
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::optional<std::string> blob_by_sha(const std::string& sha) {
    std::error_code ec;
    const stdfs::path root = stdfs::path(g_data) / "repos";
    for (auto it = stdfs::recursive_directory_iterator(root, ec); !ec && it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file()) continue;
        auto body = read_file(it->path());
        if (body && sha256(*body) == sha) return body;
    }
    return std::nullopt;
}

std::string header_or_none(const mini_http::Request& q, const std::string& name) {
    return q.has_header(name) ? q.header(name) : std::string("None");
}

void send_body(mini_http::Conn& c, std::string_view body, bool head_only) {
    if (head_only) return;
    constexpr std::size_t step = 16384;
    for (std::size_t i = 0; i < body.size(); i += step) {
        if (!c.write(body.substr(i, step))) return;
        if (g_rate > 0) std::this_thread::sleep_for(std::chrono::microseconds(static_cast<long long>(step) * 1'000'000 / g_rate));
    }
}

void serve_bytes(const mini_http::Request& q, mini_http::Conn& c, const std::string& body, const std::string& etag, bool head_only,
                 const Headers& extra = {}) {
    int status = 200;
    std::size_t start = 0;
    const bool has_range = q.has_header("range") && !q.header("range").empty();
    if (has_range && (!q.has_header("if-range") || q.header("if-range") == etag)) {
        static const std::regex re(R"(bytes=(\d+)-)");
        std::smatch m;
        const std::string rng = q.header("range");
        if (std::regex_match(rng, m, re)) {
            start = static_cast<std::size_t>(std::stoull(m[1].str()));
            if (start >= body.size()) {
                c.head(416, {{"Content-Range", std::format("bytes */{}", body.size())}}, 0);
                return;
            }
            status = 206;
        }
    }
    Headers h{{"ETag", etag}, {"Accept-Ranges", "bytes"}};
    for (const auto& e : extra) h.push_back(e);
    if (status == 206) h.emplace_back("Content-Range", std::format("bytes {}-{}/{}", start, body.size() - 1, body.size()));
    c.head(status, h, body.size() - start);
    send_body(c, std::string_view(body).substr(start), head_only);
}

void not_found(mini_http::Conn& c) { c.head(404, {}, 0); }

void handle(const mini_http::Request& q, mini_http::Conn& c) {
    const bool head_only = q.method == "HEAD";
    {
        std::lock_guard lock(g_log);
        std::ofstream(stdfs::path(g_data) / "requests.log", std::ios::app | std::ios::binary)
            << std::format("{} {} range={} ifrange={} auth={}\n", q.method, q.target, header_or_none(q, "range"), header_or_none(q, "if-range"),
                           q.header("authorization").empty() ? "no" : "yes");
    }
    if (q.method != "GET" && !head_only) return (void)c.head(501, {}, 0);
    const std::string path = q.target.substr(0, q.target.find('?'));
    if (path.starts_with("/files/")) {
        auto body = read_file(stdfs::path(g_data) / "files" / stdfs::path(path).filename());
        if (!body) return not_found(c);
        return serve_bytes(q, c, *body, "\"" + sha256(*body).substr(0, 16) + g_salt + "\"", head_only);
    }
    if (path.starts_with("/cdn/")) {
        if (!q.header("authorization").empty()) return (void)c.head(403, {}, 0);
        auto body = blob_by_sha(path.substr(5));
        if (!body) return not_found(c);
        return serve_bytes(q, c, *body, "\"" + sha256(*body) + "\"", head_only);
    }
    static const std::regex re(R"(/([^/]+)/([^/]+)/resolve/([^/]+)/(.+))");
    std::smatch m;
    if (!std::regex_match(path, m, re)) return not_found(c);
    const std::string org = m[1], name = m[2], rev = m[3], rel = m[4];
    const std::string repo = org + "/" + name;
    if (repo == "org/gated" && q.header("authorization") != "Bearer hf_test") return (void)c.head(401, {}, 0);
    const std::string commit = commit_of(repo);
    const stdfs::path p = stdfs::path(g_data) / "repos" / (org + "--" + name) / rel;
    auto body = (rev == "main" || rev == commit) ? read_file(p) : std::nullopt;
    if (!body) return not_found(c);
    if (body->size() >= 1024) {
        const std::string host = q.header("host");
        const std::string cdn = host.starts_with("127.0.0.1") ? host : "cdn." + host;   // a different origin, like the real Hub
        c.head(302, {{"Location", std::format("http://{}/cdn/{}", cdn, sha256(*body))}, {"X-Repo-Commit", commit},
                     {"X-Linked-Etag", "\"" + sha256(*body) + "\""}, {"X-Linked-Size", std::to_string(body->size())},
                     {"ETag", "\"pointer-file-etag\""}},
               0);
        return;
    }
    const std::string git = sha1(std::format("blob {}", body->size()) + std::string(1, '\0') + *body);
    serve_bytes(q, c, *body, "\"" + git + "\"", head_only, {{"X-Repo-Commit", commit}});
}

}   // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s PORT DATA_DIR [RATE_BYTES_PER_S] [SALT]\n", argv[0]);
        return 2;
    }
#if !ASTRALA_WINDOWS
    ::signal(SIGPIPE, SIG_IGN);
#endif
    g_data = argv[2];
    g_rate = argc > 3 ? std::atoll(argv[3]) : 0;
    g_salt = argc > 4 ? argv[4] : "";
    mini_http::Server srv(static_cast<std::uint16_t>(std::atoi(argv[1])), handle);
    if (!srv.ok()) {
        std::fprintf(stderr, "cannot listen on %s\n", argv[1]);
        return 1;
    }
    srv.start();
    for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
}
