// OIDC object-level rig: AuthCore on a scratch database + OIDC with a controllable clock, against the fake provider.
#pragma once

#include <memory>

#include "astrala/db/database.hpp"
#include "harness.hpp"

namespace astrala::app {
[[nodiscard]] Result<Config> config_from_json(Json data, std::string path);
}

namespace axtest {

struct Rig {
    double now = 0;   // 0 = real time; otherwise the clock of both AuthCore and OIDC
    astrala::app::Config cfg;
    std::optional<astrala::db::Database> db;
    std::unique_ptr<astrala::feat_auth::AuthCore> core;
    std::unique_ptr<astrala::feat_authx::OIDC> oidc;
    std::vector<std::string> logs;
    std::string error;

    explicit Rig(Json auth, astrala::feat_authx::OIDC::Options options = {}, bool fixed_clock = false);
    [[nodiscard]] double clock() const;
    // start -> fake /authorize -> (params, state).
    struct Begun {
        std::string authorize_url, state;
        astrala::feat_authx::OIDC::CallbackParams params;
    };
    [[nodiscard]] std::optional<Begun> begin(std::string_view provider = "mock", std::string_view next = "/");
    // The whole round trip; the error code on failure ("" on success).
    [[nodiscard]] std::string run(std::string_view provider = "mock", Json* user = nullptr, std::string* next = nullptr,
                                  std::string_view next_in = "/");
    [[nodiscard]] std::int64_t count(std::string_view sql);
};

}   // namespace axtest
