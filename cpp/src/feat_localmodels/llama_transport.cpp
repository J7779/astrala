// The built-in LlamaTransport: OpenAI-compatible HTTP to llama-server on 127.0.0.1 through netclient
// (Policy::local_owner, 127.0.0.1 only, the API key as a Bearer header). Chat goes through WP-04's openai_compat
// (to_openai_messages + build_payload("llamacpp") + chat_stream), exactly as llamacpp.py stream() does.
#include <chrono>
#include <format>
#include <map>

#include "astrala/base/text.hpp"
#include "astrala/feat_localmodels/llamacpp.hpp"
#include "astrala/netclient/client.hpp"
#include "astrala/netclient/guard.hpp"
#include "astrala/feat_providers/openai_compat.hpp"

namespace astrala::feat_localmodels {

namespace {

std::string base_url(std::uint16_t port) { return std::format("http://127.0.0.1:{}", port); }

class BuiltinTransport final : public LlamaTransport {
public:
    BuiltinTransport() {
        auto pol = netclient::Policy::local_owner();
        pol.allowed_hosts = {"127.0.0.1"};
        pol.allowed_methods = {"GET", "POST"};
        client_ = std::make_shared<const netclient::Client>(std::move(pol));
    }

    Result<int> health(std::uint16_t port, std::stop_token stop) override {
        netclient::Request r;
        r.url = base_url(port) + "/health";
        netclient::Limits l;
        l.total_timeout = kLlamaHealthTimeout;
        l.connect_timeout = kLlamaHealthTimeout;
        l.max_redirects = 0;
        auto resp = client_->fetch(r, l, stop);
        if (!resp) return std::unexpected(resp.error());
        return resp->status;
    }

    Result<Json> props(std::uint16_t port, std::string_view key, std::stop_token stop) override {
        netclient::Request r;
        r.url = base_url(port) + "/props";
        r.headers.push_back({"Authorization", std::format("Bearer {}", key)});
        netclient::Limits l;
        l.total_timeout = std::chrono::milliseconds(5000);
        l.max_redirects = 0;
        auto resp = client_->fetch(r, l, stop);
        r.headers.back().value.assign(r.headers.back().value.size(), '\0');
        if (!resp) return std::unexpected(resp.error());
        if (resp->status != 200) return fail("http", std::format("/props answered {}", resp->status));
        auto j = Json::parse(resp->body);
        if (!j) return std::unexpected(j.error());
        return *j;
    }

    void chat(std::uint16_t port, std::string_view key, std::string_view model, const app::ChatRequest& request, bool vision,
              const app::ProviderSink& sink, std::stop_token stop) override {
        // llamacpp.py stream(): to_openai_messages(vision, keep_reasoning=True) -> build_payload("llamacpp") -> chat_stream.
        const Json msgs = feat_providers::to_openai_messages(request.messages, vision, true);
        const Json payload = feat_providers::build_payload("llamacpp", model, msgs, request.tools, request.params);
        std::vector<netclient::Header> headers{{"Authorization", std::format("Bearer {}", key)}};
        feat_providers::StreamConfig cfg;
        cfg.client = client_;
        feat_providers::chat_stream(cfg, base_url(port) + "/v1/chat/completions", headers, payload, request.tools, sink, stop);
        headers.back().value.assign(headers.back().value.size(), '\0');
    }

    Result<std::vector<std::vector<float>>> embed(std::uint16_t port, std::string_view key, std::string_view model,
                                                  const std::vector<std::string>& texts, std::stop_token stop) override {
        Json input = Json::array();
        for (const auto& t : texts) input.push_back(Json(t));
        netclient::Request r;
        r.method = "POST";
        r.url = base_url(port) + "/v1/embeddings";
        r.headers.push_back({"Content-Type", "application/json"});
        r.headers.push_back({"Authorization", std::format("Bearer {}", key)});
        r.body = Json::object({{"model", Json(model)}, {"input", input}}).dump();
        netclient::Limits l;
        l.total_timeout = std::chrono::milliseconds(300'000);
        l.max_body = 512u << 20;
        l.truncate_oversize = false;
        l.max_redirects = 0;
        auto resp = client_->fetch(r, l, stop);
        r.headers.back().value.assign(r.headers.back().value.size(), '\0');
        if (!resp) return std::unexpected(resp.error());
        if (resp->status != 200) return fail("http", std::format("llama.cpp answered {}", resp->status), 502);
        auto j = Json::parse(resp->body);
        if (!j) return std::unexpected(j.error());
        std::vector<std::vector<float>> out(texts.size());
        for (const auto& d : (*j)["data"].items()) {
            const auto idx = d["index"].int_or(-1);
            if (idx < 0 || static_cast<std::size_t>(idx) >= out.size()) continue;
            for (const auto& x : d["embedding"].items()) out[static_cast<std::size_t>(idx)].push_back(static_cast<float>(x.double_or(0)));
        }
        return out;
    }

private:
    std::shared_ptr<const netclient::Client> client_;
};

}   // namespace

std::shared_ptr<LlamaTransport> builtin_llama_transport() { return std::make_shared<BuiltinTransport>(); }

}   // namespace astrala::feat_localmodels
