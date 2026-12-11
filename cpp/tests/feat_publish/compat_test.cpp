// Data compatibility with the Python app, both ways, against goldens made once by the Python Publisher (the removed
// compat.py, phase "py", on 2026-12-10; see docs/status/cleanup2.md): fixtures/compat_python/astrala.db (publish row,
// versions, an API key, a page key) and py.json (the secrets, the signed tokens, made_at = the time they were made).
//  * Python -> C++: the C++ store reads and verifies everything Python wrote (clock set just after made_at).
//  * C++ -> Python: what compat.py "check" verified on C++-written data (it passed once on this data) is checked here
//    against the forms Python itself wrote: key hash and prefix rules, tokens byte-identical to Python's for the same
//    key, purpose, end user and expiry, version snapshots in Python's form.
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <vector>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_publish/publish.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_publish;
namespace stdfs = std::filesystem;

namespace {

// The single column of the first row, as text ("" when there is none).
std::string text_of(db::Database& db, const std::string& sql, std::vector<db::Value> args = {}) {
    auto row = db.one("SELECT CAST((" + sql + ") AS TEXT) AS v", std::span<const db::Value>(args));
    return row && *row ? std::string((*row)->text_or("v", "")) : std::string();
}

}   // namespace

TEST(python_written_data_reads_and_cpp_written_data_is_readable_by_python) {
    const stdfs::path gold = stdfs::path(ASTRALA_PUB_FIXTURES) / "compat_python";
    const stdfs::path folder = stdfs::path(ASTRALA_APP_SCRATCH) / "compat";
    std::error_code ec;
    stdfs::remove_all(folder, ec);
    stdfs::create_directories(folder);
    stdfs::copy_file(gold / "astrala.db", folder / "astrala.db");
    auto py = Json::parse(fs::read_file(gold / "py.json").value_or("{}"));
    REQUIRE(py.has_value());
    const double made_at = (*py)["made_at"].double_or(0);
    REQUIRE(made_at > 0);
    auto db = db::Database::open(folder / "astrala.db");
    REQUIRE(db.has_value());
    double now = made_at + 60;
    PublishStore store(*db, [&now] { return now; });

    // ---- Python -> C++
    auto a = store.authenticate((*py)["secret"].str());
    REQUIRE(a.has_value());
    CHECK_EQ(a->key_id(), (*py)["key_id"].str());
    CHECK_EQ(a->key["allowed_origins"].items()[0].str(), std::string("https://shop.example"));
    auto s = store.authenticate((*py)["ws"].str());
    REQUIRE(s.has_value());
    CHECK_EQ(s->via, std::string("session"));
    CHECK_EQ(s->end_user.value_or(""), std::string("visitor-0000000001"));
    CHECK(store.unsign((*py)["wb"].str(), "wb").has_value());
    CHECK(!store.authenticate((*py)["wb"].str()).has_value());
    auto row = store.row("ag_compat");
    REQUIRE(row && *row);
    CHECK_EQ((**row)["slug"].str(), (*py)["slug"].str());
    CHECK_EQ((**row)["branding"]["greeting"].str(), std::string("Hi ✓"));
    CHECK_EQ(fingerprint((*py)["agent"]), (*py)["fingerprint"].str());
    auto dirty = store.is_dirty((*py)["agent"], *row);
    CHECK(dirty && !*dirty);
    // Python's tokens expire as Python made them: an hour after made_at.
    now = made_at + 3600 + 5;
    CHECK(!store.authenticate((*py)["ws"].str()).has_value());
    now = made_at + 60;

    // ---- C++ -> Python
    // 1. Tokens: signed here at Python's moment for Python's keys, they are Python's tokens byte for byte.
    const std::string py_key_id = (*py)["key_id"].str();
    auto py_key = store.key_row(py_key_id);
    REQUIRE(py_key && *py_key);
    auto page = store.first_key("ag_compat", "page");
    REQUIRE(page && *page);
    now = made_at;
    auto ws_again = store.sign("ws", **py_key, 3600, std::string_view("visitor-0000000001"));
    auto wb_again = store.sign("wb", **page, 3600);
    REQUIRE(ws_again && wb_again);
    CHECK_EQ(ws_again->first, (*py)["ws"].str());
    CHECK_EQ(wb_again->first, (*py)["wb"].str());
    now = made_at + 60;
    // 2. A second version and a key made here (compat.py "check": live version 2, its snapshot, not dirty).
    Json agent = (*py)["agent"];
    agent.set("name", "Compat Ägent v2");
    REQUIRE(store.publish(agent, "second", std::string("owner")).has_value());
    auto made = store.create_key("ag_compat", Json::object({{"name", "cpp"}}), std::string("owner"));
    REQUIRE(made.has_value());
    REQUIRE(made->second.has_value());
    const std::string secret = *made->second;
    const std::string key_id = made->first["id"].str();
    auto key = store.key_row(key_id);
    REQUIRE(key && *key);
    auto ws = store.sign("ws", **key, 3600, std::string_view("visitor-cpp-0000001"));
    auto wb = store.sign("wb", **page, 3600);
    REQUIRE(ws && wb);
    auto ka = store.authenticate(secret);
    REQUIRE(ka.has_value());
    CHECK_EQ(ka->key["name"].str(), std::string("cpp"));
    auto ks = store.authenticate(ws->first);
    REQUIRE(ks.has_value());
    CHECK(ks->via == "session" && ks->end_user == std::optional<std::string>("visitor-cpp-0000001"));
    auto kb = store.unsign(wb->first, "wb");
    REQUIRE(kb.has_value());
    CHECK_EQ(kb->second["k"].str(), (**page)["id"].str());
    auto row2 = store.row("ag_compat");
    REQUIRE(row2 && *row2);
    CHECK_EQ((**row2)["live_version"].int_or(0), 2);
    auto snap = store.snapshot("ag_compat", Json(2));
    REQUIRE(snap && *snap);
    CHECK_EQ((**snap)["name"].str(), std::string("Compat Ägent v2"));
    auto dirty2 = store.is_dirty(agent, *row2);
    CHECK(dirty2 && !*dirty2);
    // 3. The rows as Python reads them, in the forms Python wrote. Key hash: sha256 hex of the secret (Python's own
    //    row shows the rule); prefix: the secret's first characters, as long as Python's.
    const std::string py_hash = text_of(*db, "SELECT key_hash FROM web_keys WHERE id=?", {db::Value(py_key_id)});
    CHECK_EQ(py_hash, crypto::sha256_hex((*py)["secret"].str()));
    CHECK_EQ(text_of(*db, "SELECT key_hash FROM web_keys WHERE id=?", {db::Value(key_id)}), crypto::sha256_hex(secret));
    const std::string py_prefix = text_of(*db, "SELECT prefix FROM web_keys WHERE id=?", {db::Value(py_key_id)});
    const std::string prefix = text_of(*db, "SELECT prefix FROM web_keys WHERE id=?", {db::Value(key_id)});
    CHECK(py_prefix == (*py)["secret"].str().substr(0, py_prefix.size()));
    CHECK_EQ(prefix.size(), py_prefix.size());
    CHECK_EQ(prefix, secret.substr(0, prefix.size()));
    CHECK_EQ(text_of(*db, "SELECT kind || '|' || allowed_origins || '|' || rate_per_min || '|' || enabled FROM web_keys WHERE id=?",
                     {db::Value(key_id)}),
             std::string("api|[]|60|1"));
    CHECK_EQ(text_of(*db, "SELECT typeof(created) FROM web_keys WHERE id=?", {db::Value(key_id)}), std::string("real"));
    //    Version 2's snapshot is version 1's (written by Python) with the new name.
    std::string v1 = text_of(*db, "SELECT snapshot FROM agent_versions WHERE agent_id='ag_compat' AND version=1");
    const std::string v2 = text_of(*db, "SELECT snapshot FROM agent_versions WHERE agent_id='ag_compat' AND version=2");
    const auto at = v1.find("\"Compat Ägent\"");
    REQUIRE(at != std::string::npos);
    v1.replace(at, std::string("\"Compat Ägent\"").size(), "\"Compat Ägent v2\"");
    CHECK_EQ(v2, v1);
    CHECK_EQ(text_of(*db, "SELECT note || '|' || created_by || '|' || typeof(created) FROM agent_versions WHERE agent_id='ag_compat' AND version=2"),
             std::string("second|owner|real"));
    CHECK_EQ(text_of(*db, "SELECT CAST(live_version AS TEXT) FROM agent_publish WHERE agent_id='ag_compat'"), std::string("2"));
}
