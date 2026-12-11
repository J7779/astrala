// Port of tests/unit/test_runs.py::test_clean_spec_validation (builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3)).
#include "astrala/base/json.hpp"
#include "spec.hpp"
#include "test.hpp"

using astrala::Json;
namespace fr = astrala::feat_runs;

TEST(runs_ported_clean_spec_validation) {
    Json allow_rm = Json::array();
    allow_rm.push_back("rm -rf");
    for (const Json& bad : {Json::object({{"prompt", ""}}), Json::object({{"prompt", "x"}, {"mode", "yolo"}}),
                            Json::object({{"prompt", "x"}, {"session_id", "../../etc"}}), Json::object({{"prompt", "x"}, {"allow", allow_rm}}),
                            Json::object({{"prompt", "x"}, {"max_turns", 0}})}) {
        CHECK(!fr::clean_spec(bad).has_value());
        if (fr::clean_spec(bad).has_value()) std::fprintf(stderr, "  accepted: %s\n", bad.dump().c_str());
    }
    Json allow = Json::array();
    allow.push_back("read_file");
    auto s = fr::clean_spec(Json::object({{"prompt", "x"}, {"mode", "auto"}, {"_user", "admin"}, {"allow", allow}}), true);
    REQUIRE(s.has_value());
    CHECK_EQ((*s)["mode"].str(), std::string("ask"));
    CHECK((*s)["interactive"] == Json(false));
    CHECK(!s->contains("_user"));
    auto spec = fr::clean_spec(Json::object({{"prompt", "go"}, {"max_turns", 3}, {"tools", false}}));
    REQUIRE(spec.has_value());
    Json history = Json::array();
    history.push_back(Json::object({{"role", "user"}, {"content", "a"}}));
    const Json req = fr::build_request(*spec, history);
    CHECK(req["settings"] == Json::object({{"permission_mode", "ask"}, {"tools_enabled", false}, {"max_steps", 3}}));
    if (!(req["settings"] == Json::object({{"permission_mode", "ask"}, {"tools_enabled", false}, {"max_steps", 3}})))
        std::fprintf(stderr, "  settings: %s\n", req["settings"].dump().c_str());
    REQUIRE(req["messages"].size() == 2u);
    CHECK(req["messages"][std::size_t{1}] == Json::object({{"role", "user"}, {"content", "go"}}));
}
