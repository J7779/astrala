// Test harness for WP-18: the real Application (pipeline, policy table, router) in server mode on a scratch folder
// with the sign-in package's AuthCore (low scrypt cost) and feature "authx"; a cookie-keeping browser; the fake
// identity provider process (fake_idp.cpp, ports 18550/18551 on 127.0.0.1).
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/base/json.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "oidc.hpp"
#include "support.hpp"

const astrala::app::Feature& astrala_feature_auth();
const astrala::app::Feature& astrala_feature_authx();

namespace axtest {

using astrala::Json;
using astrala::testing::HttpReply;

inline constexpr std::uint16_t kIdpPort = 18550;   // + 18551 (the untrusted second origin)
inline constexpr std::string_view kClientId = "astrala-test-client";
inline constexpr std::string_view kClientSecret = "mock-client-secret-not-a-real-secret";   // fixed TEST value (mock_oidc.py)
inline constexpr std::string_view kPw = "a perfectly fine passphrase";

// <repo>/.test-data/cpp-wp18/<build>/<name>-<pid>-<n>, fresh.
std::string scratch(std::string_view name);
std::string repo_root();

// Runs a program (absolute path, argument vector; PATH=/usr/bin:/bin) and returns its exit code and stdout.
struct ProgramRun {
    int rc = -1;
    std::string out;
};
ProgramRun run_program(const std::vector<std::string>& args);
// The checked-in goldens of the Python reference (tests/feat_authx/fixtures/).
inline std::string fixtures() { return ASTRALA_AX_FIXTURES; }
// Copies fixtures/<name> (a folder) to `dest`; every *.gz in it is replaced by its gunzipped content.
void install_fixture(std::string_view name, const std::string& dest);
// What Python's 3.0 code checked on an upgraded Orrery folder (removed py_migrate.py `verify`), done with the C++
// database library: the core migrations applied (user_version_ok), the 2.x chat / replies owned by "owner"
// (chat_ok, replies_ok), the knowledge source kept (kb_ok), and the first backup holding the originals
// (backups, backup_names_ok, backup_db_ok).
Json upgraded_folder_checks(const std::string& folder);

// The fake provider (one process for the whole test run, stopped at exit).
class Idp {
public:
    static Idp& get();
    [[nodiscard]] bool ok() const noexcept { return pid_ > 0; }
    [[nodiscard]] std::string issuer() const;
    void knobs(const Json& changes, bool reset = true);   // POST /_knobs
    [[nodiscard]] Json stats();
    ~Idp();

private:
    Idp();
    int pid_ = -1;
#if ASTRALA_WINDOWS
    std::shared_ptr<void> process_;   // the provider process and its stdin pipe (harness.cpp, Windows)
#else
    int stdin_fd_ = -1;
#endif
};

struct AppOptions {
    Json auth = Json::object();                 // [auth] section (oidc list included)
    Json server = Json::object();               // merged over {allow_insecure_http, public_url}
    std::string name = "app";
    std::string folder;                         // an existing scratch folder (its data/ is reused); "" = a fresh one
    bool models = false;                        // also the providers + local-models features (when built)
};

// A server-mode Application with feat_auth (test scrypt) and authx.
class App {
public:
    explicit App(AppOptions options = {});
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;
    [[nodiscard]] bool ok() const noexcept { return app_ != nullptr; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] std::uint16_t port() const noexcept { return app_->port(); }
    [[nodiscard]] astrala::feat_auth::AuthCore& core() { return *core_; }
    [[nodiscard]] astrala::feat_authx::OIDC& oidc();
    [[nodiscard]] astrala::app::Services& services() { return app_->services(); }
    [[nodiscard]] const std::string& folder() const noexcept { return folder_; }
    // The precise reason of the last "single sign-on failed (...)" log line ("" if none).
    [[nodiscard]] std::string last_failure();
    [[nodiscard]] std::vector<std::string> log_lines();
    // A user with a password (role user|builder|admin) and the raw row id.
    std::string make_user(std::string_view email, std::string_view role = "user", bool verified = true);
    [[nodiscard]] std::int64_t count(std::string_view sql);

private:
    std::unique_ptr<astrala::app::Feature> auth_feature_;
    std::shared_ptr<astrala::feat_auth::AuthCore> core_;
    std::unique_ptr<astrala::app::Application> app_;
    std::string folder_, error_;
    std::mutex log_mutex_;              // guards logs_
    std::vector<std::string> logs_;
};

// A browser: keeps cookies (Max-Age=0 deletes), sends X-CSRF-Token when it knows one.
class Browser {
public:
    explicit Browser(App& app) : app_(&app) {}
    HttpReply get(std::string_view target, std::string_view extra = {});
    HttpReply post_json(std::string_view target, const Json& body, std::string_view extra = {});
    HttpReply post_form(std::string_view target, std::string_view body, std::string_view extra = {});
    HttpReply post_raw(std::string_view target, std::string_view body, std::string_view ctype, std::string_view extra = {});
    HttpReply del(std::string_view target, const Json& body = Json(), std::string_view extra = {});
    // POST /auth/login (JSON); true on 200 (keeps the CSRF token).
    bool sign_in(std::string_view email, std::string_view password = kPw);
    [[nodiscard]] std::optional<std::string> cookie(std::string_view name) const;
    void set_cookie(std::string name, std::string value) { cookies_[std::move(name)] = std::move(value); }
    void forget(std::string_view name) { cookies_.erase(std::string(name)); }
    std::string csrf;

    HttpReply send(std::string_view method, std::string_view target, std::string_view body, std::string_view headers);

private:
    void absorb(const HttpReply& r);
    App* app_;
    std::map<std::string, std::string> cookies_;
};

// Raw GET to the fake provider (no redirects followed).
HttpReply idp_get(std::string_view path_and_query);
// "http://host:port/path?q" -> "/path?q" (and the port).
std::string path_of(std::string_view url, std::uint16_t* port = nullptr);
// The value of `name` in a query string / URL ("" if absent), percent-decoded.
std::string query_param(std::string_view url, std::string_view name);
std::string urlenc(std::string_view s);
std::string form_token_of(const std::string& html);

// The whole SSO round trip with a browser: /start -> fake /authorize -> callback. Returns the callback's answer.
HttpReply sso(Browser& b, std::string_view provider = "mock", std::string_view next = {});
// An [auth] section with one provider "mock" at the fake provider (generic preset, secret via env).
Json mock_provider(Json overrides = Json::object());
Json auth_with(Json provider, Json extra = Json::object());

}   // namespace axtest
