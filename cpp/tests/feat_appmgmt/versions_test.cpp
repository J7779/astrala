// Version parsing and ordering (packaging.version as engines.py uses it), index parsing.
#include "astrala/base/json.hpp"
#include "test.hpp"
#include "versions.hpp"

using namespace astrala::appmgmt;
using astrala::Json;

TEST(versions_pep440_order) {
    CHECK(newer("1.0", "1.1"));
    CHECK(!newer("1.1", "1.0"));
    CHECK(newer("1.0rc1", "1.0"));
    CHECK(newer("1.0", "1.0.post1"));
    CHECK(newer("1.0.dev1", "1.0a1"));
    CHECK(!newer("1.0", "1.0.0"));
    CHECK(newer("b100", "b101"));
    CHECK(!newer("", "1.0"));
    CHECK(valid_version("2.3.4"));
    CHECK(!valid_version("not a version!"));
    CHECK(is_llama_tag("b13093"));
    CHECK(!is_llama_tag("b13093x"));
    CHECK(!is_llama_tag("../b1"));
    CHECK_EQ(canon("Foo_Bar.baz"), std::string("foo-bar-baz"));
    auto v = parse_pep440("1.2.3");
    REQUIRE(v.has_value());
    CHECK(specifier_contains(">=1.0,<2", *v).value_or(false));
    CHECK(!specifier_contains("~=1.3", *v).value_or(true));
    CHECK(specifier_contains("==1.2.*", *v).value_or(false));
}

TEST(versions_parse_pypi) {
    auto data = Json::parse(R"({"releases":{"1.0":[{"requires_python":">=3.9","yanked":false}],
        "2.0":[{"requires_python":">=3.99","yanked":false}],"1.5":[{"yanked":true}],"1.1rc1":[{}],"0.9":[{}],"bad!":[{}]}})");
    REQUIRE(data.has_value());
    auto out = parse_pypi(*data, std::string_view("3.12.0"));
    REQUIRE(!out.empty());
    CHECK_EQ(out[0], std::string("1.0"));
    for (const auto& x : out) {
        CHECK(x != "2.0");
        CHECK(x != "1.5");
        CHECK(x != "bad!");
    }
}

TEST(versions_parse_github) {
    auto data = Json::parse(R"([{"tag_name":"b2","assets":[{"name":"llama-b2-bin-macos-arm64.tar.gz",
        "browser_download_url":"https://github.com/x","size":5,"digest":"sha256:)" + std::string(64, 'a') + R"("}]},
        {"tag_name":"b1","draft":true,"assets":[]},{"tag_name":"b3","assets":[{"name":"llama-b3-bin-win.zip"}]}])");
    REQUIRE(data.has_value());
    auto g = parse_github(*data, "", true);
    REQUIRE(g.has_value());
    REQUIRE(g->versions.size() == 1);
    CHECK_EQ(g->versions[0], std::string("b2"));
    CHECK_EQ(g->assets.at("b2").sha256, std::string(64, 'a'));
    auto bad = Json::parse(R"([{"tag_name":"b2","assets":{"x":1}}])");
    CHECK(!parse_github(*bad, "", true).has_value());
}
