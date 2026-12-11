// Port of test_v1_key_order.py (WP-21) to the test kit, run against the real astrala-server binary: on every /v1
// route the image package serves, a model-restricted personal key is refused (403 "may not use this model") before
// any availability answer (404 / 503), so it learns nothing about models outside its list.
// Built and registered by v1_key_order.cmake (target http_feat_imagegen_v1_key_order, ctest feat_imagegen.v1_key_order).
#include <zlib.h>

#include <cstdint>
#include <format>
#include <memory>
#include <string>
#include <vector>

#include "kit/kit.hpp"

using namespace astrala::kit;

namespace {

constexpr std::string_view MSG = "may not use this model";

struct SmFixture {
    Fakes fakes;
    std::unique_ptr<ServerMode> server;
    SmFixture() : fakes(start_fakes()) {
        server = std::make_unique<ServerMode>("wp21-key-order", fakes.ports);
        server->start();
    }
    ~SmFixture() {
        if (server) server->stop();
        fakes.shutdown();
    }
};

ServerMode& sm() {
    return *fixture<SmFixture>("sm", [] { return std::make_shared<SmFixture>(); }).server;
}

std::string be32(std::uint32_t v) {
    return {static_cast<char>(v >> 24), static_cast<char>((v >> 16) & 0xff), static_cast<char>((v >> 8) & 0xff), static_cast<char>(v & 0xff)};
}

std::string chunk(std::string_view type, std::string_view data) {
    const std::string td = std::string(type) + std::string(data);
    const auto crc = static_cast<std::uint32_t>(::crc32(0, reinterpret_cast<const Bytef*>(td.data()), static_cast<uInt>(td.size())));
    return be32(static_cast<std::uint32_t>(data.size())) + td + be32(crc);
}

// An 8x8 black RGB PNG (_png() of the Python file).
std::string png() {
    std::string raw;
    for (int y = 0; y < 8; ++y) raw += std::string(1, '\0') + std::string(24, '\0');
    uLongf n = compressBound(static_cast<uLong>(raw.size()));
    std::string z(n, '\0');
    if (::compress(reinterpret_cast<Bytef*>(z.data()), &n, reinterpret_cast<const Bytef*>(raw.data()), static_cast<uLong>(raw.size())) != Z_OK) return {};
    z.resize(n);
    const std::string ihdr = be32(8) + be32(8) + std::string("\x08\x02\x00\x00\x00", 5);
    return std::string("\x89PNG\r\n\x1a\n", 8) + chunk("IHDR", ihdr) + chunk("IDAT", z) + chunk("IEND", "");
}

std::shared_ptr<Api> key_for(ServerMode& s, const std::vector<std::string>& models) {
    Json list = Json::array();
    for (const auto& m : models) list.push_back(m);
    auto made = s.user_a->r("POST", "/api/apikeys", obj({{"name", std::format("k{}{}", models.size(), models[0].substr(0, 6))}, {"models", list}}));
    ASSERT_MSG(made.status_code == 200 || made.status_code == 201, made.text);
    return s.with_key(made.json()["key"].str());
}

Response edit(Api& api, const std::string& model = {}) {
    Params data{{"prompt", "a cat"}};
    if (!model.empty()) data.emplace_back("model", model);
    return api.http().post("/v1/images/edits", {.data = data, .files = {{"image", "a.png", png(), "image/png"}}});
}

bool refused(const Response& r) { return r.status_code == 403 && r.text.find(MSG) != std::string::npos; }

}   // namespace

TEST(test_restricted_key_is_refused_before_availability) {
    auto& s = sm();
    auto narrow = key_for(s, {"no-such-provider::*"});
    auto allowed = key_for(s, {"ollama::fake-img"});
    (void)s.admin->r("PUT", "/api/settings", obj({{"media_image_model", ""}}));
    // 1. nothing is set up: the narrow key gets 403, not 503; an unrestricted session still gets the 503
    const std::vector<std::pair<std::string, Response>> first{
        {"generations", narrow->r("POST", "/v1/images/generations", obj({{"prompt", "a cat"}}))},
        {"generations local", narrow->r("POST", "/v1/images/generations", obj({{"prompt", "a cat"}, {"model", "local::nope/nope"}}))},
        {"edits", edit(*narrow)},
        {"rerank", narrow->r("POST", "/v1/rerank", obj({{"query", "q"}, {"documents", arr({"a"})}}))},
        {"rerank model", narrow->r("POST", "/v1/rerank", obj({{"query", "q"}, {"documents", arr({"a"})}, {"model", "nope"}}))}};
    for (const auto& [what, r] : first) ASSERT_MSG(refused(r), std::format("({}, {}, {})", what, r.status_code, r.text.substr(0, 200)));
    CHECK_EQ(s.user_a->r("POST", "/v1/images/generations", obj({{"prompt", "a cat"}})).status_code, 503);
    CHECK_EQ(s.user_a->r("POST", "/v1/rerank", obj({{"query", "q"}, {"documents", arr({"a"})}, {"model", "nope"}})).status_code, 404);
    // the allowed key asking for something outside its list is refused too, before the 503
    auto r = allowed->r("POST", "/v1/images/generations", obj({{"prompt", "a cat"}, {"model", "local::nope/nope"}}));
    ASSERT_MSG(refused(r), r.text);
    // 2. an available model outside the list: 403; the allowed key passes authorisation and gets its image
    (void)s.admin->r("PUT", "/api/settings", obj({{"media_image_model", "ollama::fake-img"}}));
    r = narrow->r("POST", "/v1/images/generations", obj({{"prompt", "a cat"}}));
    ASSERT_MSG(refused(r), r.text);
    r = edit(*narrow);
    ASSERT_MSG(refused(r), r.text);
    r = allowed->r("POST", "/v1/images/generations", obj({{"prompt", "a lighthouse"}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    // editing through the endpoint is a model capability: answered only after authorisation (400, not 403)
    r = edit(*allowed);
    ASSERT_MSG(r.status_code == 400 && r.text.find(MSG) == std::string::npos, r.text);
    // 3. rerank naming a model on the key's list that is not downloaded: past authorisation, so Python's 404
    auto loc = key_for(s, {"local::*"});
    r = loc->r("POST", "/v1/rerank", obj({{"query", "q"}, {"documents", arr({"a"})}, {"model", "local::nope/reranker"}}));
    ASSERT_MSG(r.status_code == 404 && r.text.find("No such reranker") != std::string::npos, r.text);
    (void)s.admin->r("PUT", "/api/settings", obj({{"media_image_model", ""}}));
}

KIT_MAIN
