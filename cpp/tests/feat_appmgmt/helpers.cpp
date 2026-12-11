// Shared helpers of the appmgmt tests.
#include "helpers.hpp"

#include "http/testenv.hpp"
#include "http/tsock.hpp"

#include <cstdlib>
#include <format>
#include <fstream>

#include "astrala/crypto/hash.hpp"
#include "astrala/docs/zip.hpp"

namespace appmgmt_test {
namespace stdfs = std::filesystem;

stdfs::path scratch(std::string_view name) {
    const stdfs::path p = stdfs::path(ASTRALA_APP_SCRATCH) / std::string(name);
    std::error_code ec;
    stdfs::remove_all(p, ec);
    stdfs::create_directories(p, ec);
    return p;
}

void base_env() {
    static std::once_flag once;
    std::call_once(once, [] {
        const stdfs::path base = scratch("env");
        ::setenv("ASTRALA_LAUNCHAGENTS_DIR", (base / "LaunchAgents").string().c_str(), 1);
        ::setenv("ASTRALA_NO_LAUNCHCTL", "1", 1);
        ::setenv("ASTRALA_DATA", (base / "data").string().c_str(), 1);   // platform::data_dir(): engines, model cache
        // An empty engines folder: outside an app bundle ASTRALA_ENGINES_DIR is the only place an engine is looked
        // for, so no test can ever start the real astrala-engine of the dev build.
        std::error_code ec;
        stdfs::remove_all(base / "no-engines", ec);
        stdfs::create_directories(base / "no-engines", ec);
        ::setenv("ASTRALA_ENGINES_DIR", (base / "no-engines").string().c_str(), 1);
        ::unsetenv("ASTRALA_MAINTAINER");
        ::unsetenv("ASTRALA_BUNDLED");
        ::unsetenv("ASTRALA_ENGINES_FAKE_INDEX");
        ::unsetenv("ASTRALA_LICENSE_KEYS_FILE");
    });
}

// ---- tar

static void put_octal(std::string& h, std::size_t off, std::size_t len, std::uint64_t v) {
    const std::string s = std::format("{:0{}o}", v, len - 1);
    h.replace(off, len - 1, s);
    h[off + len - 1] = '\0';
}

std::string tar_header(const TarMember& m, std::uint64_t size) {
    std::string h(512, '\0');
    h.replace(0, std::min<std::size_t>(m.name.size(), 100), m.name.substr(0, 100));
    put_octal(h, 100, 8, m.mode);
    put_octal(h, 108, 8, 0);
    put_octal(h, 116, 8, 0);
    put_octal(h, 124, 12, size);
    put_octal(h, 136, 12, 0);
    h[156] = m.type;
    h.replace(157, std::min<std::size_t>(m.link.size(), 100), m.link.substr(0, 100));
    h.replace(257, 6, std::string("ustar\0", 6));
    h.replace(263, 2, "00");
    h.replace(148, 8, "        ");
    unsigned sum = 0;
    for (const char c : h) sum += static_cast<unsigned char>(c);
    put_octal(h, 148, 7, sum);
    h[155] = ' ';
    return h;
}

static void pad(std::string& out) { out.append((512 - out.size() % 512) % 512, '\0'); }

std::string tar_build(const std::vector<TarMember>& members, bool end_blocks) {
    std::string out;
    for (const auto& m : members) {
        out += tar_header(m, m.type == '0' ? m.data.size() : 0);
        if (m.type == '0') {
            out += m.data;
            pad(out);
        }
    }
    if (end_blocks) out.append(1024, '\0');
    return out;
}

std::string pax_member(std::string_view type, const std::vector<std::pair<std::string, std::string>>& kv) {
    std::string body;
    for (const auto& [k, v] : kv) {
        const std::string rec = " " + k + "=" + v + "\n";
        std::size_t len = rec.size() + 1;
        while (std::to_string(len).size() + rec.size() != len) ++len;
        body += std::to_string(len) + rec;
    }
    TarMember m;
    m.type = type[0];
    m.name = "PaxHeaders/x";
    std::string out = tar_header(m, body.size());
    out += body;
    pad(out);
    return out;
}

std::string gzip(std::string_view data) {
    auto r = astrala::docs::gzip_compress(std::as_bytes(std::span(data.data(), data.size())));
    return r ? *r : std::string();
}

void write_file(const stdfs::path& p, std::string_view data) {
    std::error_code ec;
    stdfs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
}

std::string sha256_hex(std::string_view data) {
    astrala::crypto::Sha256 h;
    h.update(data);
    std::string out;
    for (const auto b : h.finish()) out += std::format("{:02x}", static_cast<unsigned>(b));
    return out;
}

// ---- fake release server (ports 18650-18699 only)

FakeServer::FakeServer() {
    for (std::uint16_t port = 18650; port <= 18699; ++port) {
        const int fd = tsock::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return;
        int one = 1;
#if ASTRALA_WINDOWS
        (void)tsock::setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof one);   // a busy port is refused, as on POSIX
#else
        (void)tsock::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        // C API boundary: bind() takes the generic sockaddr view of sockaddr_in.
        if (tsock::bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0 && tsock::listen(fd, 16) == 0) {
            fd_ = fd;
            port_ = port;
            break;
        }
        tsock::close(fd);
    }
    if (fd_ >= 0) thread_ = std::jthread([this](std::stop_token st) { serve(st); });
}

FakeServer::~FakeServer() {
    thread_.request_stop();
    if (thread_.joinable()) thread_.join();
    if (fd_ >= 0) tsock::close(fd_);
}

std::string FakeServer::base() const { return std::format("http://127.0.0.1:{}", port_); }

void FakeServer::route(std::string target, FakeResponse r) {
    std::lock_guard lock(mutex_);
    routes_[std::move(target)] = std::move(r);
}

int FakeServer::hits(std::string_view target) {
    std::lock_guard lock(mutex_);
    auto it = hits_.find(target);
    return it == hits_.end() ? 0 : it->second;
}

static void send_all(int fd, std::string_view s) {
    while (!s.empty()) {
        const auto n = tsock::send(fd, s.data(), s.size(), 0);
        if (n <= 0) return;
        s.remove_prefix(static_cast<std::size_t>(n));
    }
}

void FakeServer::serve(std::stop_token stop) {
    while (!stop.stop_requested()) {
        tsock::PollFd p{fd_, POLLIN, 0};
        if (tsock::poll(&p, 1, 100) <= 0) continue;
        const int c = tsock::accept(fd_, nullptr, nullptr);
        if (c < 0) continue;
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos && req.size() < 65536) {
            tsock::PollFd q{c, POLLIN, 0};
            if (tsock::poll(&q, 1, 2000) <= 0) break;
            const auto n = tsock::recv(c, buf, sizeof buf, 0);
            if (n <= 0) break;
            req.append(buf, static_cast<std::size_t>(n));
        }
        const auto sp1 = req.find(' ');
        const auto sp2 = req.find(' ', sp1 + 1);
        const std::string target = sp1 == std::string::npos || sp2 == std::string::npos ? "" : req.substr(sp1 + 1, sp2 - sp1 - 1);
        FakeResponse r{404, "{\"message\":\"Not Found\"}", {}, {}};
        {
            std::lock_guard lock(mutex_);
            ++hits_[target];
            if (auto it = routes_.find(target); it != routes_.end()) r = it->second;
        }
        std::string head = std::format("HTTP/1.1 {} X\r\nConnection: close\r\nContent-Length: {}\r\n", r.status,
                                       r.claimed_length.value_or(r.body.size()));
        for (const auto& [k, v] : r.headers) head += k + ": " + v + "\r\n";
        head += "\r\n";
        send_all(c, head);
        send_all(c, r.body);
        tsock::shutdown(c, tsock::shut_rdwr);
        tsock::close(c);
    }
}

}   // namespace appmgmt_test
