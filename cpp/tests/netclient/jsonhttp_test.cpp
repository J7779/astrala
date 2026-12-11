// get_json / post_json against a loopback server, and openai_compat._error_text cases.
#include "astrala/netclient/jsonhttp.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace nt;

namespace {
constexpr std::uint16_t kPort = 18190;
}

TEST(json_round_trip) {
    Recorder rec;
    rec.respond = [](const SeenRequest& r) {
        if (r.target == "/bad") return http_response(200, {{"Content-Type", "application/json"}}, "{not json");
        if (r.target == "/err") return http_response(500, {}, R"({"error":{"message":"model not loaded"}})");
        return http_response(200, {{"Content-Type", "application/json"}}, R"({"echo":)" + (r.body.empty() ? std::string("null") : r.body) + "}");
    };
    RawServer server(kPort, rec.handler());
    const Client client(Policy::local_owner());
    const std::string base = std::format("http://127.0.0.1:{}", kPort);
    auto g = get_json(client, base + "/v1/models");
    REQUIRE(g.has_value());
    CHECK(g->parsed);
    CHECK(g->body["echo"].is_null());
    auto p = post_json(client, base + "/v1/chat", astrala::Json::object({{"model", "m"}, {"n", 2}}));
    REQUIRE(p.has_value());
    CHECK_EQ(p->body.at_path({"echo", "model"}).str(), std::string("m"));
    CHECK_EQ(p->body.at_path({"echo", "n"}).int_or(0), std::int64_t{2});
    const auto sent = rec.all();
    REQUIRE(sent.size() == 2);
    CHECK_EQ(sent[1].headers.at("content-type"), std::string("application/json"));
    auto bad = get_json(client, base + "/bad");
    REQUIRE(!bad.has_value());
    CHECK_EQ(bad.error().code, std::string("parse"));
    auto err = get_json(client, base + "/err");
    REQUIRE(err.has_value());
    CHECK_EQ(err->head.status, 500);
    CHECK_EQ(error_text(err->raw), std::string("model not loaded"));
}

TEST(error_text_like_openai_compat) {
    CHECK_EQ(error_text(R"({"error":{"message":"bad"}})"), std::string("bad"));
    CHECK_EQ(error_text(R"({"error":"plain"})"), std::string("plain"));
    CHECK_EQ(error_text(R"({"detail":"x"})"), std::string(R"({"detail":"x"})"));
    CHECK_EQ(error_text("not json"), std::string("not json"));
    CHECK_EQ(error_text(std::string(600, 'a')).size(), std::size_t{500});
    std::string u;
    for (int i = 0; i < 300; ++i) u += "\xC3\xA4";   // 600 bytes of 'ä'
    CHECK_EQ(error_text(u).size(), std::size_t{500});
    std::string odd = "a" + u;
    CHECK_EQ(error_text(odd).size(), std::size_t{499});   // never half a character
}
