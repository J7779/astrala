// Json bridge: rows as JSON, binding from JSON, kv_get / kv_set with Python's decoding rules.
#include <cmath>
#include <limits>

#include "astrala/db/json.hpp"
#include "astrala/db/schema.hpp"
#include "test_util.hpp"

using namespace astrala::db;
using astrala::Json;
using astrala::db::testing::memory_db;

TEST(row_to_json) {
    auto db = memory_db();
    auto r = db.one("SELECT 1 AS i, 2.5 AS r, 'é' AS s, NULL AS n, x'00ff' AS b, 2 AS i, CAST(x'ff61' AS TEXT) AS bad");
    REQUIRE_OK(r);
    CHECK(to_json(**r).error().code == "type");   // a blob cannot be JSON by default
    auto j = to_json(**r, BlobPolicy::omit);
    REQUIRE_OK(j);
    CHECK((*j)["i"].int_or(0) == 2);           // duplicate column: last wins
    CHECK((*j)["r"].double_or(0) == 2.5);
    CHECK((*j)["s"].str() == "é");
    CHECK((*j)["n"].is_null());
    CHECK(!j->contains("b"));
    CHECK((*j)["bad"].str() == "\xEF\xBF\xBD" "a");   // invalid UTF-8 repaired
    auto withnull = to_json(**r, BlobPolicy::null);
    REQUIRE_OK(withnull);
    CHECK(withnull->contains("b") && (*withnull)["b"].is_null());
    auto inf = db.one("SELECT ? AS x", {Value(std::numeric_limits<double>::infinity())});
    CHECK(to_json(**inf).value()["x"].is_null());
    auto rows = db.query("SELECT 1 AS a UNION ALL SELECT 2");
    auto arr = to_json(std::span<const Row>(*rows));
    REQUIRE_OK(arr);
    CHECK(arr->size() == 2);
    CHECK((*arr)[1]["a"].int_or(0) == 2);
}

TEST(json_to_parameters) {
    auto db = memory_db();
    auto p = to_params(Json::parse(R"([null, true, -9223372036854775808, 1.5, "x'; DROP TABLE t; --"])").value());
    REQUIRE_OK(p);
    REQUIRE(p->size() == 5);
    auto r = db.one("SELECT ? IS NULL AS a, ? AS b, ? AS c, ? AS d, ? AS e", *p);
    REQUIRE_OK(r);
    CHECK((*r)->int_or("a", 0) == 1);
    CHECK((*r)->int_or("b", 0) == 1);
    CHECK((*r)->int_or("c", 0) == std::numeric_limits<std::int64_t>::min());
    CHECK((*r)->text_or("e", "") == "x'; DROP TABLE t; --");
    CHECK(to_params(Json::parse("[[1]]").value()).error().code == "type");
    CHECK(to_params(Json::parse("{}").value()).error().code == "type");
    CHECK(to_value(Json::object()).error().code == "type");
    auto t = json_text(Json::parse(R"({"a":[1,"ü"]})").value());
    REQUIRE(t.as_text() != nullptr);
    CHECK(Json::parse(*t.as_text()).value() == Json::parse(R"({"a":[1,"ü"]})").value());
}

TEST(kv_get_set_like_python) {
    auto db = memory_db();
    REQUIRE_OK(apply_core_schema(db));
    CHECK(kv_get(db, "missing", Json(5)).value().int_or(0) == 5);
    CHECK(kv_get(db, "missing").value().is_null());
    REQUIRE_OK(kv_set(db, "k", Json::parse(R"({"enabled":true,"n":[1,2]})").value()));
    auto v = kv_get(db, "k");
    REQUIRE_OK(v);
    CHECK((*v)["enabled"].bool_or(false));
    CHECK((*v)["n"].size() == 2);
    // Text written by Python's json.dumps (", " / ": " separators, non-ASCII kept) decodes.
    REQUIRE_OK(db.kv_set_text("py", R"({"from": "python", "list": [1, 2.5, null], "text": "ü"})"));
    CHECK(kv_get(db, "py").value()["text"].str() == "ü");
    // Invalid JSON: the fallback, as Python's except ValueError.
    REQUIRE_OK(db.kv_set_text("broken", "{not json"));
    CHECK(kv_get(db, "broken", Json("fb")).value().str() == "fb");
    // A database error is returned, not hidden.
    auto bare = memory_db();
    CHECK(!kv_get(bare, "k").has_value());
}

TEST(repair_utf8_cases) {
    CHECK(repair_utf8("ok") == "ok");
    CHECK(repair_utf8("\xC3\xA9") == "\xC3\xA9");
    CHECK(repair_utf8("\xC3") == "\xEF\xBF\xBD");
    CHECK(repair_utf8("a\xED\xA0\x80z") == "a\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBDz");
    CHECK(repair_utf8(std::string_view("\0\xFF", 2)) == std::string("\0\xEF\xBF\xBD", 4));
}
