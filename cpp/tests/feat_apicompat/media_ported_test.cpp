// Port of assertions of tests/unit/test_media.py (astrala/media.py, astrala/features/media.py) that shapes_test.cpp
// and routes_test.cpp do not make, builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3): split_sentences on a long text,
// per-account typed media files, retention cleanup, and the /v1/embeddings list shape. Not ported: wav_bytes (TTS
// output, removed with MLX).
#include "http/testenv.hpp"

#include <chrono>
#include <filesystem>
#include <map>
#include <string>

#include "apicompat_internal.hpp"
#include "astrala/app/tool.hpp"
#include "astrala/feat_apicompat/apicompat.hpp"
#include "fakes.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_auth();
astrala::app::FeatureSet astrala_features_apicompat();

using namespace astrala;
namespace sh = astrala::feat_apicompat::shapes;
namespace fs = std::filesystem;

namespace {

std::string strip_spaces(std::string s) {
    std::erase(s, ' ');
    return s;
}

fs::path media_scratch(std::string_view name) {
    const fs::path p = fs::path(ASTRALA_APP_SCRATCH) / "media-ported" / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

double now_s() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }

// In the app the tool registry belongs to feat_agent (feature "agent", order 30, before "media"); Python's svc.agent always
// existed. This test links no agent, so a minimal registry stands in for it (added by builder fixes, 2026-12-10).
class StandInTools final : public app::ToolRegistry {
public:
    [[nodiscard]] Status add(app::ToolDef tool) override {
        const std::string name(tool.name());
        if (name.empty()) return fail("invalid", "no tool name");
        tools_.insert_or_assign(name, std::move(tool));
        return {};
    }
    [[nodiscard]] Json describe(const Json&) const override { return Json::array(); }
    [[nodiscard]] const app::ToolDef* find(std::string_view name) const noexcept override {
        auto it = tools_.find(std::string(name));
        return it == tools_.end() ? nullptr : &it->second;
    }

private:
    std::map<std::string, app::ToolDef> tools_;
};

const app::Feature kStandInAgent{
    .name = "agent", .order = 30, .policy = {}, .schema = {},
    .install = [](app::Routes&, app::Services& s) { return s.set_tools(std::make_shared<StandInTools>()); },
    .startup = {}, .shutdown = {}, .maintenance = {},
};

}   // namespace

TEST(media_ported_split_sentences) {
    std::string text = "First sentence. Second one! ";
    for (int i = 0; i < 200; ++i) text += "word ";
    text += "end.";
    const auto parts = sh::split_sentences(text, 200);
    REQUIRE(!parts.empty());
    for (const auto& p : parts) CHECK(p.size() <= 200u);
    CHECK(parts[0].starts_with("First"));
    std::string joined;
    for (const auto& p : parts) joined += p;
    CHECK_EQ(strip_spaces(joined), strip_spaces(text));
}

TEST(media_ported_files_are_per_account_and_typed) {
    const std::string data = media_scratch("files").string();
    auto fid = feat_apicompat::save_media_file(data, "alice", std::string("\x89PNG\r\n\x1a\nxx", 10), "png");
    REQUIRE(fid.has_value());
    auto mine = feat_apicompat::find_media_file(data, "alice", *fid);
    REQUIRE(mine.has_value());
    CHECK_EQ(mine->second, std::string("image/png"));
    CHECK(!feat_apicompat::find_media_file(data, "bob", *fid).has_value());
    CHECK(!feat_apicompat::find_media_file(data, "alice", "../alice/" + *fid).has_value());
    CHECK(!feat_apicompat::save_media_file(data, "alice", "#!/bin/sh", "sh").has_value());
    const std::string safe = sh::safe_user("../../etc");
    CHECK(safe != "../../etc");
    CHECK(safe.find('/') == std::string::npos);
}

TEST(media_ported_retention_cleanup) {
    const std::string data = media_scratch("retention").string();
    auto fid = feat_apicompat::save_media_file(data, "carol", "RIFFxxxxWAVE", "wav");
    REQUIRE(fid.has_value());
    auto found = feat_apicompat::find_media_file(data, "carol", *fid);
    REQUIRE(found.has_value());
    const std::string path = found->first;
    const double old = now_s() - 40 * 86400.0;
    REQUIRE(test_set_mtime(path, static_cast<double>(static_cast<time_t>(old))));
    auto keep = feat_apicompat::save_media_file(data, "carol", "RIFFxxxxWAVE", "wav");
    REQUIRE(keep.has_value());
    CHECK_EQ(feat_apicompat::cleanup_media(data, 0, now_s()), std::int64_t{0});
    CHECK(fs::exists(path));
    CHECK(feat_apicompat::cleanup_media(data, 28, now_s()) >= 1);
    CHECK(!fs::exists(path));
    CHECK(feat_apicompat::find_media_file(data, "carol", *keep).has_value());
}

TEST(media_ported_embeddings_list_shape) {
    testing::TestAppOptions o;
    o.mode = "local";
    o.name = "apicompat-media-ported";
    o.scratch = ASTRALA_APP_SCRATCH;
    o.features.push_back(&astrala_feature_auth());
    for (const auto* f : astrala_features_apicompat()) o.features.push_back(f);
    testing::TestApp app(std::move(o));
    REQUIRE(app.ok());
    (void)app.services().set_embeddings(std::make_shared<apitest::FakeEmbeddings>());
    auto r = testing::http_request(app.port(), "POST", "/v1/embeddings", R"({"input": ["a", "bb"]})",
                                   "Content-Type: application/json\r\n");
    REQUIRE(r.status == 200);
    const Json j = r.json();
    CHECK_EQ(j["object"].str(), std::string("list"));
    REQUIRE(j["data"].size() == 2u);
    CHECK_EQ(j["data"][0]["embedding"].size(), 3u);
    CHECK(j["model"].str().starts_with("builtin::"));
}

// test_generate_image_tool: features/media.py registers the generate_image agent tool (no approval, not a host tool,
// available only once media_image_model is set). FAILING (2026-12-10): no C++ package registers "generate_image"
// (grep of cpp/src finds no such tool), so the agent cannot generate images.
TEST(media_ported_generate_image_tool_is_registered) {
    testing::TestAppOptions o;
    o.mode = "local";
    o.name = "apicompat-media-tool";
    o.scratch = ASTRALA_APP_SCRATCH;
    o.features.push_back(&kStandInAgent);
    o.features.push_back(&astrala_feature_auth());
    for (const auto* f : astrala_features_apicompat()) o.features.push_back(f);
    testing::TestApp app(std::move(o));
    REQUIRE(app.ok());
    const app::ToolDef* tool = app.services().tools().find("generate_image");
    REQUIRE(tool != nullptr);
    CHECK(!tool->needs_approval);
    CHECK(!tool->host);
}

TEST(media_ported_maintenance_uses_retention_setting) {
    testing::TestAppOptions o;
    o.mode = "local";
    o.name = "apicompat-media-maint";
    o.scratch = ASTRALA_APP_SCRATCH;
    o.features.push_back(&astrala_feature_auth());
    for (const auto* f : astrala_features_apicompat()) o.features.push_back(f);
    testing::TestApp app(std::move(o));
    REQUIRE(app.ok());
    REQUIRE(app.services().settings().update_settings(Json::object({{"retention_days", 0}})).has_value());
    CHECK_EQ(feat_apicompat::maintenance_media(app.services()).dump(), std::string(R"({"media_files_deleted":0})"));
}
