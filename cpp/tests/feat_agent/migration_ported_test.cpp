// Port of the agent part of tests/unit/test_migration.py::test_migration (builder port-u3, see
// cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3)): a 2.x agents/<id>.json is moved into the agents table once, owned by the local
// account ("owner"), the file renamed to .json.imported, and a second import finds nothing to do.
#include <filesystem>
#include <fstream>

#include "astrala/feat_agent/agent.hpp"
#include "astrala/feat_agent/studio.hpp"
#include "fakes.hpp"
#include "service.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_agent();

using namespace astrala;
using namespace astrala::feat_agent;
using namespace astrala::agent_test;

TEST(migration_ported_agent_files_are_imported_once) {
    Plumbing plumbing(false);
    testing::TestApp app({.features = {&astrala_feature_agent(), &plumbing.feature}, .mode = "local", .config = Json::object(),
                          .scratch = std::string(ASTRALA_APP_SCRATCH), .name = "migration-ported"});
    REQUIRE(app.ok());
    auto studio = app.services().find<StudioStore>();
    REQUIRE(studio != nullptr);
    const std::filesystem::path dir = std::filesystem::path(ASTRALA_APP_SCRATCH) / "migration-ported-agents";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    const Json agent = Json::object({{"id", "a1b2c3d4e5f6"}, {"name", "Old agent"}, {"instructions", "From 2.x"},
                                     {"created", 1700000000.0}, {"updated", 1700000000.0}});
    std::ofstream(dir / "a1b2c3d4e5f6.json") << agent.dump();
    auto n = studio->import_agent_files(dir.string());
    REQUIRE(n.has_value());
    CHECK_EQ(*n, 1);
    auto a = studio->get("a1b2c3d4e5f6");
    REQUIRE(a.has_value());
    CHECK_EQ((*a)["name"].str(), std::string("Old agent"));
    CHECK_EQ((*a)["instructions"].str(), std::string("From 2.x"));
    CHECK_EQ((*a)["owner_id"].str(), std::string("owner"));
    CHECK(std::filesystem::exists(dir / "a1b2c3d4e5f6.json.imported"));
    CHECK(!std::filesystem::exists(dir / "a1b2c3d4e5f6.json"));
    auto again = studio->import_agent_files(dir.string());
    REQUIRE(again.has_value());
    CHECK_EQ(*again, 0);
}
