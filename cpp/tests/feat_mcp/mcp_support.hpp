// Shared helpers for the feat_mcp tests: fake servers (the C++ programs of fixtures/fake_http.cpp and fake_stdio.cpp),
// scratch folders under .test-data/cpp-wp11/, a database with the mcpx schema, a settings store, polling.
#pragma once

#include "http/testenv.hpp"
#include "http/tsock.hpp"

#include <map>
#include <optional>

#include <chrono>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "astrala/app/services.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_mcp/mcp.hpp"
#include "astrala/proc/process.hpp"

namespace mcp_test {

namespace stdfs = std::filesystem;
using astrala::Json;

#include "schema.sql.inc"

inline std::string repo() { return ASTRALA_REPO_ROOT; }
inline std::string fixtures() { return ASTRALA_MCP_FIXTURES; }
// The fake stdio MCP server program (fixtures/fake_stdio.cpp); its first argument is the mode.
inline std::string fake_stdio() { return ASTRALA_MCP_FAKE_STDIO; }
// The fake HTTP MCP server program (fixtures/fake_http.cpp); its argument is the port.
inline std::string fake_http() { return ASTRALA_MCP_FAKE_HTTP; }

// A fresh scratch folder: .test-data/cpp-wp11/<build>/<name>-<pid>.
inline stdfs::path scratch(std::string_view name) {
    stdfs::path p = stdfs::path(ASTRALA_APP_SCRATCH) / std::format("{}-{}", name, test_pid());
    std::error_code ec;
    stdfs::remove_all(p, ec);
    stdfs::create_directories(p, ec);
    return p;
}

inline bool wait_until(const std::function<bool()>& pred, std::chrono::milliseconds timeout = std::chrono::seconds(20)) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return pred();
}

// The fake HTTP MCP server on `port` (19050..19099), stopped with the object.
class FakeHttp {
public:
    explicit FakeHttp(std::uint16_t port) : port_(port) {
        astrala::proc::SpawnOptions o;
        o.argv = {fake_http(), std::to_string(port)};
        o.env = astrala::proc::Environment::from_parent({"PATH", "HOME"});
        o.out = astrala::proc::Stdio::null();
        auto p = astrala::proc::Process::spawn(o);
        if (p) proc_.emplace(std::move(*p));
        // Ready when it accepts a connection.
        ok_ = proc_.has_value() && wait_until([&] { return probe(); }, std::chrono::seconds(15));
    }
    ~FakeHttp() {
        if (proc_) (void)proc_->stop(std::chrono::milliseconds(500));
    }
    FakeHttp(const FakeHttp&) = delete;
    FakeHttp& operator=(const FakeHttp&) = delete;
    [[nodiscard]] bool ok() const { return ok_; }
    [[nodiscard]] std::string url(std::string_view mode, std::string_view what = "mcp") const {
        return std::format("http://127.0.0.1:{}/m/{}/{}", port_, mode, what);
    }
    [[nodiscard]] std::uint16_t port() const { return port_; }

private:
    bool probe() const {
        const int fd = tsock::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return false;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port_);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const bool ok = tsock::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0;   // C socket API boundary
        tsock::close(fd);
        return ok;
    }
    std::uint16_t port_;
    std::optional<astrala::proc::Process> proc_;
    bool ok_ = false;
};

// A database with the mcpx schema in a scratch folder.
inline std::unique_ptr<astrala::db::Database> open_db(const stdfs::path& dir) {
    auto d = astrala::db::Database::open(dir / "m.db");
    if (!d) return nullptr;
    auto p = std::make_unique<astrala::db::Database>(std::move(*d));
    (void)p->script(kSchemaSql);
    (void)p->script("CREATE TABLE IF NOT EXISTS kv (k TEXT PRIMARY KEY, v TEXT NOT NULL, updated REAL)");
    return p;
}

// config.json stand-in for UrlManager.
class MemorySettings final : public astrala::app::SettingsStore {
public:
    Json settings() const override { return Json::object(); }
    Json config() const override {
        std::lock_guard lock(mu_);
        return config_;
    }
    astrala::Result<Json> update_settings(const Json& p) override { return p; }
    astrala::Status set_config(std::string_view key, Json value) override {
        std::lock_guard lock(mu_);
        config_.set(key, std::move(value));
        return {};
    }
    Json public_settings() const override { return Json::object(); }

private:
    mutable std::mutex mu_;
    Json config_ = Json::object();
};

// A vault stand-in: values in memory, keyed by scope/owner/name.
class MemoryVault final : public astrala::feat_mcp::SecretVault {
public:
    astrala::Status put(std::string_view scope, std::string_view owner, std::string_view name, std::string_view value,
                        std::string_view) override {
        std::lock_guard lock(mu_);
        values_[std::format("{}/{}/{}", scope, owner, name)] = std::string(value);
        return {};
    }
    astrala::Result<std::string> get(std::string_view scope, std::string_view owner, std::string_view name,
                                     std::string_view) override {
        std::lock_guard lock(mu_);
        auto it = values_.find(std::format("{}/{}/{}", scope, owner, name));
        if (it == values_.end()) return astrala::fail("not_found", std::format("No secret named {}.", name), 404);
        return it->second;
    }
    std::size_t size() const {
        std::lock_guard lock(mu_);
        return values_.size();
    }

private:
    mutable std::mutex mu_;
    std::map<std::string, std::string> values_;
};

}   // namespace mcp_test
