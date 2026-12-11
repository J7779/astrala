// Port of tests/unit/test_retention.py::test_session_owner_never_changes (builder port-u3, see
// cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3)): a save naming another account keeps the owner; the other account can neither read
// nor delete the conversation.
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/feat_chats/chat_store.hpp"
#include "test.hpp"

using astrala::Json;
using namespace astrala::feat_chats;
namespace db = astrala::db;

TEST(retention_ported_session_owner_never_changes) {
    auto d = db::Database::open(":memory:");
    REQUIRE(d.has_value());
    REQUIRE(db::apply_core_schema(*d).has_value());
    ChatStore s(*d);
    REQUIRE(s.put("s", *Json::parse(R"({"title": "s", "messages": [], "user_id": "alice"})")).has_value());
    REQUIRE(s.put("s", *Json::parse(R"({"title": "t", "messages": [], "user_id": "mallory"})")).has_value());
    auto owner = s.owner("s");
    REQUIRE(owner.has_value() && owner->has_value());
    CHECK_EQ(**owner, std::string("alice"));
    CHECK(!*s.get("s", std::string("mallory")));
    CHECK(s.get("s", std::string("alice")).has_value() && s.get("s", std::string("alice"))->has_value());
    auto removed = s.remove("s", std::string("mallory"));
    REQUIRE(removed.has_value());
    CHECK(!*removed);
    CHECK(s.get("s")->has_value());
}
