#include "rig.hpp"

#include <chrono>

namespace axtest {

using namespace astrala;

Rig::Rig(Json auth, feat_authx::OIDC::Options options, bool fixed_clock) {
    if (fixed_clock) now = 1'800'000'000.0;
    Json data = Json::object({{"mode", Json("server")},
                              {"server", Json::object({{"allow_insecure_http", Json(true)}, {"public_url", Json("http://localhost")}})},
                              {"auth", auth}});
    auto c = app::config_from_json(std::move(data), "");
    if (!c) {
        error = c.error().message;
        return;
    }
    cfg = std::move(*c);
    auto d = db::Database::open(scratch("rig") + "/astrala.db");
    if (!d) {
        error = d.error().message;
        return;
    }
    db.emplace(std::move(*d));
    feat_auth::AuthCore::Options o;
    o.scrypt = crypto::ScryptParams{1U << 4, 8, 1};
    if (fixed_clock) o.clock = [this] { return now; };
    auto made = feat_auth::AuthCore::create(cfg, *db, o);
    if (!made) {
        error = made.error().message;
        return;
    }
    core = std::move(*made);
    if (fixed_clock) options.clock = [this] { return now; };
    oidc = std::make_unique<feat_authx::OIDC>(cfg, *db, core->users(), std::move(options));
    oidc->set_logger([this](app::LogLevel, std::string_view m) { logs.emplace_back(m); });
}

double Rig::clock() const {
    return now != 0 ? now : std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::optional<Rig::Begun> Rig::begin(std::string_view provider, std::string_view next) {
    auto s = oidc->start(provider, next);
    if (!s) return std::nullopt;
    Begun b;
    b.authorize_url = s->first;
    b.state = s->second;
    auto r = idp_get(path_of(s->first));
    const std::string loc = r.header("location");
    auto field = [&](std::string_view k) -> std::optional<std::string> {
        if (loc.find(std::string(k) + "=") == std::string::npos) return std::nullopt;
        return query_param(loc, k);
    };
    b.params.state = field("state");
    b.params.code = field("code");
    b.params.error = field("error");
    return b;
}

std::string Rig::run(std::string_view provider, Json* user, std::string* next, std::string_view next_in) {
    auto b = begin(provider, next_in);
    if (!b) {
        auto s = oidc->start(provider, next_in);
        return s ? std::string("?") : s.error().code;
    }
    auto r = oidc->callback(provider, b->params, b->state);
    if (!r) return r.error().code;
    if (user) *user = r->first;
    if (next) *next = r->second;
    return {};
}

std::int64_t Rig::count(std::string_view sql) {
    auto r = db->one(sql);
    if (!r || !*r) return -1;
    return (*r)->at(0).as_int().value_or(-1);
}

}   // namespace axtest
