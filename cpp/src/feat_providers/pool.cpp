// Ports astrala/providers/pool.py (PoolProvider, _retryable).
#include "astrala/feat_providers/pool.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <format>

#include "astrala/base/clock.hpp"
#include "internal.hpp"

namespace astrala::feat_providers {

bool pool_retryable(std::string_view message) {
    std::string m(message);
    std::ranges::transform(m, m.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static constexpr std::array<std::string_view, 12> kSigns{"could not connect", "connecterror", "timeout", "dropped the connection",
                                                             "500 from", "502 from", "503 from", "504 from", "429 from",
                                                             "remoteprotocolerror", "readerror", "connecttimeout"};
    return std::ranges::any_of(kSigns, [&](std::string_view s) { return m.find(s) != std::string::npos; });
}

PoolProvider::PoolProvider(const std::vector<app::BackendConfig>& backends, Options options) : o_(std::move(options)) {
    if (!o_.clock) o_.clock = [] { return now_unix(); };
    if (!o_.env) o_.env = [](std::string_view name) {
        if (name.empty()) return std::string();
        const char* v = std::getenv(std::string(name).c_str());
        return v != nullptr ? std::string(v) : std::string();
    };
    for (const auto& b : backends) {
        Backend be;
        be.key_env = b.api_key_env;
        for (const auto& u : b.urls) {
            be.urls.push_back(normalize_base(u));
            auto c = endpoint_client(be.urls.back(), o_.client);
            be.clients.push_back(c ? *c : nullptr);
        }
        auto it = std::ranges::find_if(backends_, [&](const auto& p) { return p.first == b.model; });
        if (it != backends_.end()) it->second = std::move(be);   // dict comprehension: the last one wins
        else backends_.emplace_back(b.model, std::move(be));
    }
}

double PoolProvider::now() const { return o_.clock(); }

std::vector<netclient::Header> PoolProvider::headers(const Backend& b) const {
    const std::string key = o_.env(b.key_env);
    if (key.empty()) return {};
    return {netclient::Header{"Authorization", "Bearer " + key}};
}

Json PoolProvider::detect(std::stop_token) {
    std::size_t n = 0;
    for (const auto& [m, b] : backends_) n += b.urls.size();
    return Json::object({{"available", !backends_.empty()}, {"detail", std::format("{} backend(s)", n)}});
}

Result<Json> PoolProvider::list_models(std::stop_token) {
    Json out = Json::array();
    for (const auto& [m, b] : backends_)
        out.push_back(Json::object({{"name", m}, {"label", m}, {"type", "remote"}, {"size", Json()}, {"vision", false}, {"loaded", true},
                                    {"embedding", false}, {"backends", static_cast<long long>(b.urls.size())}}));
    return out;
}

Json PoolProvider::status(std::string_view name) const {
    const bool ok = name.empty() ? !backends_.empty()
                                 : std::ranges::any_of(backends_, [&](const auto& p) { return p.first == name; });
    return Json::object({{"state", ok ? "ready" : "idle"}, {"model", ok && !name.empty() ? Json(std::string(name)) : Json()},
                         {"error", Json()}, {"progress", Json()}});
}

std::optional<int> PoolProvider::concurrency(std::string_view name) const {
    std::size_t urls = 0;
    for (const auto& [m, b] : backends_)
        if (m == name) urls = b.urls.size();
    return static_cast<int>(std::max<std::size_t>(1, urls)) * kPoolPerBackend;
}

std::set<std::string> PoolProvider::request_features(std::string_view) const { return {"seed", "stop", "json", "json_schema"}; }

std::vector<std::string> PoolProvider::order(std::string_view name) const {
    const auto it = std::ranges::find_if(backends_, [&](const auto& p) { return p.first == name; });
    if (it == backends_.end()) return {};
    std::vector<std::string> urls = it->second.urls;
    const double t = now();
    std::lock_guard lock(mu_);
    auto key = [&](const std::string& u) {
        const auto d = down_until_.find(u);
        const auto i = inflight_.find(u);
        const auto s = served_.find(u);
        return std::tuple{d != down_until_.end() && d->second > t, i != inflight_.end() ? i->second : 0, s != served_.end() ? s->second : 0};
    };
    std::ranges::stable_sort(urls, [&](const std::string& a, const std::string& b) { return key(a) < key(b); });
    return urls;
}

void PoolProvider::stream(std::string_view name, const app::ChatRequest& request, const app::ProviderSink& sink, std::stop_token stop) {
    const auto it = std::ranges::find_if(backends_, [&](const auto& p) { return p.first == name; });
    if (it == backends_.end()) {
        app::ProviderEvent ev;
        ev.kind = app::ProviderEvent::Kind::error;
        ev.text = std::format("No backend is configured for {}.", name);
        (void)sink(ev);
        return;
    }
    const Backend& b = it->second;
    const Json msgs = to_openai_messages(request.messages, true, false);
    const Json payload = build_payload("custom", name, msgs, request.tools, request.params.is_object() ? request.params : Json::object());
    std::string last_error = "No inference backend is available.";
    for (const auto& url : order(name)) {
        const auto idx = static_cast<std::size_t>(std::ranges::find(b.urls, url) - b.urls.begin());
        {
            std::lock_guard lock(mu_);
            ++inflight_[url];
        }
        bool sent = false;
        std::optional<std::string> retry;
        const app::ProviderSink wrap = [&](const app::ProviderEvent& ev) {
            if (ev.kind == app::ProviderEvent::Kind::error && !sent && pool_retryable(ev.text)) {
                retry = ev.text;
                return false;
            }
            sent = true;
            return sink(ev);
        };
        StreamConfig cfg;
        cfg.client = idx < b.clients.size() ? b.clients[idx] : nullptr;
        chat_stream(cfg, url + "/v1/chat/completions", headers(b), payload, request.tools, wrap, stop);
        std::lock_guard lock(mu_);
        inflight_[url] = std::max(0, inflight_[url] - 1);
        if (retry) {
            last_error = *retry;
            down_until_[url] = now() + kPoolCooldown;
            ++failovers_;
            continue;
        }
        ++served_[url];
        down_until_.erase(url);
        return;
    }
    app::ProviderEvent ev;
    ev.kind = app::ProviderEvent::Kind::error;
    ev.text = std::format("Every inference backend for {} failed. Last error: {}", name, last_error);
    (void)sink(ev);
}

Json PoolProvider::health(std::stop_token stop) const {
    Json out = Json::array();
    for (const auto& [name, b] : backends_) {
        for (std::size_t i = 0; i < b.urls.size(); ++i) {
            const std::string& url = b.urls[i];
            bool ok = false;
            if (b.clients[i]) {
                netclient::Limits l;
                l.follow_redirects = false;
                l.max_redirects = 0;
                l.total_timeout = std::chrono::milliseconds{3000};
                l.connect_timeout = std::chrono::milliseconds{3000};
                l.max_body = 1024 * 1024;
                auto r = b.clients[i]->fetch({.method = "GET", .url = url + "/v1/models", .headers = headers(b)}, l, stop);
                ok = r && r->status < 500;
            }
            std::lock_guard lock(mu_);
            const auto in = inflight_.find(url);
            const auto sv = served_.find(url);
            const auto dn = down_until_.find(url);
            out.push_back(Json::object({{"model", name}, {"url", url}, {"ok", ok}, {"inflight", in != inflight_.end() ? in->second : 0},
                                        {"served", sv != served_.end() ? sv->second : 0},
                                        {"cooling_down", dn != down_until_.end() && dn->second > now()}}));
        }
    }
    return out;
}

int PoolProvider::failovers() const {
    std::lock_guard lock(mu_);
    return failovers_;
}

std::map<std::string, int> PoolProvider::served() const {
    std::lock_guard lock(mu_);
    return {served_.begin(), served_.end()};
}

Json PoolProvider::public_json() const {
    return Json::object({{"id", "pool"}, {"kind", "pool"}, {"label", "Inference pool"}, {"url", Json()}, {"enabled", true},
                         {"available", !backends_.empty()},
                         {"detail", std::format("{} model(s) from astrala.toml", backends_.size())}, {"has_key", false},
                         {"managed", false}, {"models", static_cast<long long>(backends_.size())}});
}

}   // namespace astrala::feat_providers
