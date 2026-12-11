#include "astrala/license/cjson.hpp"
#include "test.hpp"

using namespace astrala::license;

namespace {
const cjson::Limits kLim{4, 8192};
bool canon_ok(std::string_view s) { return cjson::parse_canonical(s, kLim).has_value(); }
}   // namespace

TEST(cjson_canonical_accepts) {
    CHECK(canon_ok(R"({"a":1,"b":[true,false,null],"c":{"d":"x"}})"));
    CHECK(canon_ok(R"({"n":-5,"z":0})"));
    CHECK(canon_ok("{\"k\":\"Zo\xc3\xab \xe6\x9d\xb1\"}"));            // raw UTF-8
    CHECK(canon_ok(R"({"k":"a\"b\\c\nd\u0001\u001f"})"));               // Python's escapes
    CHECK(canon_ok("{\"k\":\"\x7f\"}"));                                // DEL is not escaped by Python
    CHECK(canon_ok(R"([])"));
    CHECK(canon_ok(R"({})"));
}

TEST(cjson_canonical_rejections) {
    CHECK(!canon_ok(R"({"a": 1})"));                 // whitespace
    CHECK(!canon_ok(R"( {"a":1})"));
    CHECK(!canon_ok("{\"a\":1}\n"));
    CHECK(!canon_ok(R"({"b":1,"a":2})"));            // reordered keys
    CHECK(!canon_ok(R"({"a":"\u0041"})"));           // escaped ASCII
    CHECK(!canon_ok(R"({"a":"\/"})"));               // escaped slash
    CHECK(!canon_ok(R"({"a":"\u00e9"})"));           // escaped non-ASCII
    CHECK(!canon_ok(R"({"a":"\u001F"})"));           // uppercase hex escape
    CHECK(!canon_ok(R"({"a":"\u000a"})"));           // \u form where Python writes \n
    CHECK(!canon_ok(R"({"a":1.0})"));                // float
    CHECK(!canon_ok(R"({"a":1e3})"));                // exponent
    CHECK(!canon_ok(R"({"a":-0})"));                 // negative zero
    CHECK(!canon_ok(R"({"a":01})"));                 // leading zero
    CHECK(!canon_ok(R"({"a":1,"a":1})"));            // duplicate key
    CHECK(!canon_ok(R"({"a":true,})"));              // trailing comma
    CHECK(!canon_ok(R"({"a":[[[[1]]]]})"));          // depth 5 > 4
    CHECK(canon_ok(R"({"a":[[[1]]]})"));             // depth 4
}

TEST(cjson_parse_errors) {
    CHECK(!cjson::parse(R"({"a":"\ud800"})", kLim));            // lone surrogate
    CHECK(!cjson::parse(R"({"a":"\udc00"})", kLim));
    CHECK(cjson::parse(R"({"a":"\ud83d\ude00"})", kLim).has_value());
    CHECK(!cjson::parse("{\"a\":\"\xc3\"}", kLim));               // invalid UTF-8
    CHECK(!cjson::parse(std::string_view("{\"a\":\"\0\"}", 8), kLim));   // raw NUL
    CHECK(!cjson::parse(R"({"a":9223372036854775808})", kLim));   // int64 overflow
    CHECK(cjson::parse(R"({"a":-9223372036854775808})", kLim).has_value());
    CHECK(!cjson::parse(R"({"a":-9223372036854775809})", kLim));
    CHECK(!cjson::parse(R"({"a":99999999999999999999999})", kLim));
    CHECK(!cjson::parse(R"({"a":tru})", kLim));
    CHECK(!cjson::parse(R"({"a")", kLim));
    CHECK(!cjson::parse(std::string(9000, ' '), kLim));
    std::string deep(1000, '[');
    CHECK(!cjson::parse(deep, cjson::Limits{4, 8192}));
}

TEST(cjson_dump_python_form) {
    auto v = cjson::object({{"b", cjson::integer(2)},
                            {"a", cjson::array({cjson::string("x\ty"), cjson::null(), cjson::boolean(true)})},
                            {"\xc3\xa9", cjson::integer(-1)},
                            {"Z", cjson::string(std::string("\x01", 1))}});
    // Python: json.dumps({"b":2,"a":["x\ty",None,True],"é":-1,"Z":"\x01"}, sort_keys=True,
    //                    separators=(",",":"), ensure_ascii=False)
    CHECK_EQ(cjson::dump_canonical(v), std::string("{\"Z\":\"\\u0001\",\"a\":[\"x\\ty\",null,true],\"b\":2,"
                                                   "\"\xc3\xa9\":-1}"));
}

TEST(cjson_truncation_never_crashes) {
    const std::string doc = R"({"a":[1,2,{"b":"c\u00e9\n"}],"d":null,"e":-12})";
    for (std::size_t i = 0; i <= doc.size(); ++i) {
        auto r = cjson::parse(doc.substr(0, i), kLim);
        if (i < doc.size()) CHECK(!r);
    }
}
