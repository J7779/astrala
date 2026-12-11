// Shared helpers of the appmgmt tests: scratch folders, a small tar writer, the fake release server.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace appmgmt_test {

// A fresh scratch folder for one test (removed first if it exists).
[[nodiscard]] std::filesystem::path scratch(std::string_view name);
// Sets the process environment the features read (launch agents, runtimes, no launchctl) once.
void base_env();

// ---- tar writer (ustar), for fixtures and the mutation loop
struct TarMember {
    char type = '0';
    std::string name;
    std::string data;      // file data
    std::string link;      // symlink / hardlink target
    std::uint32_t mode = 0644;
};
[[nodiscard]] std::string tar_header(const TarMember& m, std::uint64_t size);
[[nodiscard]] std::string tar_build(const std::vector<TarMember>& members, bool end_blocks = true);
[[nodiscard]] std::string pax_member(std::string_view type, const std::vector<std::pair<std::string, std::string>>& kv);
[[nodiscard]] std::string gzip(std::string_view data);
void write_file(const std::filesystem::path& p, std::string_view data);
[[nodiscard]] std::string sha256_hex(std::string_view data);

// ---- fake release server
struct FakeResponse {
    int status = 200;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    std::optional<std::uint64_t> claimed_length;   // a Content-Length larger than the body: the transfer is cut
};
class FakeServer {
public:
    FakeServer();
    ~FakeServer();
    FakeServer(const FakeServer&) = delete;
    FakeServer& operator=(const FakeServer&) = delete;
    [[nodiscard]] bool ok() const noexcept { return fd_ >= 0; }
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    [[nodiscard]] std::string base() const;
    void route(std::string target, FakeResponse r);
    [[nodiscard]] int hits(std::string_view target);
private:
    void serve(std::stop_token stop);
    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::mutex mutex_;
    std::map<std::string, FakeResponse, std::less<>> routes_;
    std::map<std::string, int, std::less<>> hits_;
    std::jthread thread_;
};

}   // namespace appmgmt_test
