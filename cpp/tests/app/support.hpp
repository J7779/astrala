// Test support for the core and for feature packages: an Application on a scratch folder, reached over real HTTP.
#pragma once
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"

namespace astrala::testing {

struct HttpReply {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;   // names lower-cased
    std::string body;                                           // de-chunked, not decompressed
    [[nodiscard]] std::string header(std::string_view name) const;   // first value or ""
    [[nodiscard]] std::vector<std::string> headers_named(std::string_view name) const {   // every value, in order
        std::vector<std::string> out;
        for (const auto& [k, v] : headers) {
            if (k == name) out.push_back(v);
        }
        return out;
    }
    [[nodiscard]] Json json() const;                                  // parsed body (null on error)
    [[nodiscard]] std::string jstr(std::string_view key) const;      // json()[key] as a string copy ("" if absent)
};

// A raw HTTP/1.1 exchange with 127.0.0.1:port (Connection: close). `head_extra` is "Name: value\r\n" lines.
[[nodiscard]] HttpReply http_request(std::uint16_t port, std::string_view method, std::string_view target,
                                     std::string_view body = {}, std::string_view head_extra = {},
                                     bool add_host = true);

// Item 32: ids the stand-in auth (TestAppOptions::principal) treats as disabled accounts in AuthService::refresh.
// Lock disabled_mutex() around any use.
std::mutex& disabled_mutex();
std::vector<std::string>& disabled_ids();

struct TestAppOptions {
    std::vector<const app::Feature*> features;
    std::string mode = "local";                   // "local" | "server"
    Json config = Json::object();                 // astrala.toml as JSON (sections); merged over the mode
    std::optional<app::Principal> principal;      // server mode: who every request is (a stand-in AuthService)
    std::optional<std::string> token;             // local mode --token
    std::string scratch;                          // base folder; default .test-data/cpp-core/<build>/
    std::string name = "app";                     // sub-folder (fresh for each TestApp)
    bool listen = true;
};

class TestApp {
public:
    explicit TestApp(TestAppOptions options = {});
    ~TestApp();
    TestApp(const TestApp&) = delete;
    TestApp& operator=(const TestApp&) = delete;

    [[nodiscard]] bool ok() const noexcept { return app_ != nullptr; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] app::Application& app() noexcept { return *app_; }
    [[nodiscard]] app::Services& services() noexcept { return app_->services(); }
    [[nodiscard]] std::uint16_t port() const noexcept { return app_ ? app_->port() : 0; }
    [[nodiscard]] const std::string& folder() const noexcept { return folder_; }

    HttpReply get(std::string_view target, std::string_view head_extra = {});
    HttpReply post(std::string_view target, std::string_view json_body, std::string_view head_extra = {});
    HttpReply put(std::string_view target, std::string_view json_body, std::string_view head_extra = {});
    HttpReply del(std::string_view target, std::string_view head_extra = {});

private:
    std::unique_ptr<app::Feature> auth_feature_;   // outlives app_ (declared first)
    std::unique_ptr<app::Application> app_;
    std::string folder_, error_;
};

[[nodiscard]] std::string scratch_base();   // .test-data/cpp-core/<build> (ASTRALA_APP_SCRATCH)
[[nodiscard]] std::string repo_root();      // ASTRALA_APP_ROOT

}   // namespace astrala::testing
