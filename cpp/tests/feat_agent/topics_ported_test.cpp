// Port of tests/unit/test_topics.py (astrala/studio.py match_topic / render) with the Python test's exact data.
// See cpp/tests/PORTED_UNIT_UI.md. Python's match_topic returns (topic, trigger); the C++ one {"topic", "trigger"}.
#include "astrala/feat_agent/studio.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_agent;

namespace {

Json topics() {
    auto j = Json::parse(R"([{"id": "1", "name": "Hours", "enabled": true, "triggers": ["opening hours"], "regex": ""},
                             {"id": "2", "name": "Order", "enabled": true, "triggers": [], "regex": "ORD-\\d+"},
                             {"id": "3", "name": "Off", "enabled": false, "triggers": ["anything"], "regex": ""}])");
    return j ? *j : Json();
}

std::string name_of(const Json& m) { return m.is_object() ? m["topic"]["name"].str() : std::string("<none>"); }

}   // namespace

TEST(topics_ported_triggers_any_case_and_order) {
    CHECK_EQ(name_of(match_topic(topics(), "What are your OPENING hours?")), std::string("Hours"));
    CHECK_EQ(name_of(match_topic(topics(), "hours of opening please")), std::string("Hours"));
}

TEST(topics_ported_regex_and_disabled) {
    CHECK_EQ(name_of(match_topic(topics(), "where is ord-991")), std::string("Order"));
    CHECK(match_topic(topics(), "anything").is_null());
    CHECK(match_topic(Json::array(), "x").is_null());
}

TEST(topics_ported_render) {
    CHECK_EQ(render_template("Hi {{ who }}, {{missing}}!", Json::object({{"who", "Sam"}})), std::string("Hi Sam, !"));
}
