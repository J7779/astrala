// json_response / json_body (needs the base library's Json).
#include "astrala/http/http.hpp"
#include "astrala/http/json_helpers.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::http;

TEST(json_helpers_roundtrip) {
    Response r = json_response(Json::object({{"ok", true}, {"name", "caf\xC3\xA9"}}), 201);
    CHECK_EQ(r.status(), 201);
    CHECK_EQ(r.headers().get_or("content-type", ""), std::string_view("application/json"));
    CHECK_EQ(r.body(), std::string("{\"ok\":true,\"name\":\"caf\xC3\xA9\"}"));
    Headers h;
    h.add("Content-Type", "application/json");
    auto q = Request::synthetic("POST", "/x", h, R"({"a":[1,2,{"b":null}]})");
    REQUIRE(q.has_value());
    auto j = json_body(*q);
    REQUIRE(j.has_value());
    CHECK(*j == Json::object({{"a", Json(Json::Array{1, 2, Json::object({{"b", nullptr}})})}}));
    for (std::string_view bad : {"", "{", "[1,]", "nul", "{\"a\":1} x"}) {
        auto b = Request::synthetic("POST", "/x", {}, std::string(bad));
        auto e = json_body(*b);
        REQUIRE(!e.has_value());
        CHECK_EQ(e.error().status, 422);
    }
    auto deep = Request::synthetic("POST", "/x", {}, std::string(200, '[') + std::string(200, ']'));
    CHECK(!json_body(*deep).has_value());
    auto big = Request::synthetic("POST", "/x", {}, "[" + std::string(100, '1') + "]");
    big->set_body_limit(10);
    auto e = json_body(*big);
    REQUIRE(!e.has_value());
    CHECK_EQ(e.error().status, 413);
}
