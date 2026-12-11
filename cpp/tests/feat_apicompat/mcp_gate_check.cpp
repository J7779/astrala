// /v1/mcp through this package's feat_mcp::V1Gate (built only with feat_mcp): the same per-key answer as
// /v1/chat/completions for a key over its daily token limit, and the access-token rule in --token mode.
#include "astrala/db/json.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "astrala/feat_mcp/mcp.hpp"
#include "fakes.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_auth();
astrala::app::FeatureSet astrala_features_apicompat();
astrala::app::FeatureSet astrala_features_mcp();

using namespace astrala;
using namespace apitest;

namespace {

constexpr std::string_view kInit =
    R"({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}}})";
constexpr std::string_view kChat = R"({"model": "fake::m", "messages": [{"role": "user", "content": "hi"}]})";

std::unique_ptr<testing::TestApp> make(std::optional<std::string> token, const std::shared_ptr<FakeModels>& models) {
    testing::TestAppOptions o;
    o.name = "apicompat-mcp";
    o.scratch = ASTRALA_APP_SCRATCH;
    o.token = std::move(token);
    o.features.push_back(&astrala_feature_auth());
    for (const auto* f : astrala_features_apicompat()) o.features.push_back(f);
    for (const auto* f : astrala_features_mcp()) o.features.push_back(f);
    auto app = std::make_unique<testing::TestApp>(std::move(o));
    if (app->ok()) {
        (void)app->services().provide<feat_apicompat::Models>(models);
        (void)feat_mcp::save_serve_settings(app->services().db(), "owner", Json(true), Json());   // the account turns it on
    }
    return app;
}

testing::HttpReply post(testing::TestApp& a, std::string_view path, std::string_view body, std::string head) {
    head += "Content-Type: application/json\r\nAccept: application/json, text/event-stream\r\n";
    return testing::http_request(a.port(), "POST", path, body, head);
}

}   // namespace

TEST(mcp_gate_daily_token_limit_matches_chat) {
    auto models = std::make_shared<FakeModels>();
    auto app = make(std::nullopt, models);
    REQUIRE(app->ok());
    REQUIRE(app->services().find<feat_mcp::V1Gate>() != nullptr);
    auto core = app->services().find<feat_auth::AuthCore>();
    REQUIRE(core);
    auto made = core->users().create_api_key("owner", Json("mcp"), Json(), Json::parse(R"({"tokens_day": 5})").value_or(Json()));
    REQUIRE(made.has_value());
    const std::string h = "x-api-key: " + made->first + "\r\n";
    CHECK_EQ(post(*app, "/v1/mcp", kInit, h).status, 200);              // under the limit
    CHECK_EQ(post(*app, "/v1/chat/completions", kChat, h).status, 200);  // spends 8 tokens
    const auto chat = post(*app, "/v1/chat/completions", kChat, h);
    const auto mcp = post(*app, "/v1/mcp", kInit, h);
    CHECK_EQ(chat.status, 429);
    CHECK_EQ(mcp.status, chat.status);
    CHECK_EQ(mcp.json()["detail"].str(), chat.json()["detail"].str());
    CHECK_EQ(mcp.json()["detail"].str(), std::string("This API key's daily token limit is used up."));
    CHECK(!mcp.header("retry-after").empty());
    // usage recorded through the gate lands in the request log under the mcp surface
    feat_mcp::V1Gate& gate = *app->services().find<feat_mcp::V1Gate>();
    app::Principal p;
    p.id = "owner";
    gate.record(p, "fake::m", Json::object({{"prompt_tokens", 2}, {"output_tokens", 1}}), 0);
    auto rows = app->services().db().query("SELECT COUNT(*) AS n FROM api_requests WHERE surface='mcp' AND prompt_tokens=2");
    REQUIRE(rows && rows->size() == 1);
    CHECK_EQ(db::to_json((*rows)[0], db::BlobPolicy::null).value_or(Json())["n"].int_or(0), 1);
}

TEST(mcp_gate_access_token_mode) {
    auto models = std::make_shared<FakeModels>();
    auto app = make(std::string("tok-mcp-gate-123456789"), models);
    REQUIRE(app->ok());
    auto core = app->services().find<feat_auth::AuthCore>();
    REQUIRE(core);
    auto made = core->users().create_api_key("owner", Json("mcp"), Json(), Json::object());
    REQUIRE(made.has_value());
    // /v1/mcp needs a key; in --token mode the key alone is refused by the gate, key + token passes
    auto r = post(*app, "/v1/mcp", kInit, "Authorization: Bearer " + made->first + "\r\n");
    CHECK(r.status == 401 && r.json()["detail"].str() == "Send the access token as a Bearer token.");
    r = post(*app, "/v1/mcp", kInit, "Authorization: Bearer " + made->first + "\r\nx-api-key: tok-mcp-gate-123456789\r\n");
    CHECK_EQ(r.status, 200);
}
