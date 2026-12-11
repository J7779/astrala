// Port of the assertions of tests/unit/test_vault.py that vault_test.cpp does not already make (see
// cpp/tests/PORTED_UNIT_UI.md). Not portable as written: repr/str/%-format and pickle of a Secret (Python object
// protocol; the C++ Secret is move-only, has no stream output, and describe() is checked here), caplog.
#include <sys/stat.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "astrala/db/database.hpp"
#include "astrala/feat_actions/vault.hpp"
#include "test.hpp"
#if ASTRALA_WINDOWS
#include "db/win_acl.hpp"
#endif

namespace {
#include "schema.sql.inc"
}

using namespace astrala;
using namespace astrala::feat_actions;
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kValue = "sk-live-0123456789abcdefWXYZ";

fs::path dir_for(const std::string& name) {
    fs::path p = fs::path(ASTRALA_APP_SCRATCH) / "vault-ported" / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

struct Box {
    explicit Box(const fs::path& dir, const std::string& key = "vault.key") {
        auto d = db::Database::open(dir / "v.db");
        if (d) db = std::make_unique<db::Database>(std::move(*d));
        if (db) (void)db->script(kSchema);
        if (db) vault = std::make_unique<Vault>(*db, dir / key);
    }
    std::unique_ptr<db::Database> db;
    std::unique_ptr<Vault> vault;
};

std::string file_bytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::vector<std::string> audit_kinds(db::Database& db) {
    std::vector<std::string> out;
    auto rows = db.query("SELECT kind FROM act_audit ORDER BY rowid");
    if (!rows) return out;
    for (const auto& r : *rows)
        if (const auto* t = r.at(0).as_text()) out.push_back(*t);
    return out;
}

}   // namespace

TEST(vault_ported_round_trip_and_ciphertext_at_rest) {
    const fs::path dir = dir_for("rest");
    Box b(dir);
    REQUIRE(b.vault != nullptr);
    auto info = b.vault->put("user", "alice", "OPENAI", Json(kValue), "alice");
    REQUIRE(info.has_value());
    CHECK((*info)["name"].str() == "OPENAI" && (*info)["scope"].str() == "user" && (*info)["last4"].str() == "WXYZ");
    CHECK(!info->dump().contains(kValue));
    auto row = b.db->one("SELECT blob FROM act_secrets");
    REQUIRE(row.has_value() && row->has_value());
    const auto* blob = (**row).at(0).as_blob();
    REQUIRE(blob != nullptr);
    std::string blob_text;
    for (const std::uint8_t byte : blob->bytes) blob_text.push_back(static_cast<char>(byte));
    CHECK(!blob_text.contains(kValue));
    b.vault.reset();
    b.db.reset();   // flush and close before reading the file
    {
        Box again(dir);
        CHECK(!file_bytes(dir / "v.db").contains(kValue));
        auto got = again.vault->get("user", "alice", "OPENAI", "alice", "t");
        REQUIRE(got.has_value());
        CHECK(got->reveal() == kValue);
    }
#if ASTRALA_WINDOWS
    CHECK(astrala::test::win::owner_only((dir / "vault.key")));   // 0600: a protected owner-only DACL
#else
    struct stat st{};
    REQUIRE(::stat((dir / "vault.key").c_str(), &st) == 0);
    CHECK_EQ(static_cast<unsigned>(st.st_mode & 07777), 0600u);
#endif
}

TEST(vault_ported_wrong_key_and_tamper_refused) {
    const fs::path dir = dir_for("tamper");
    Box b(dir);
    REQUIRE(b.vault->put("user", "alice", "K", Json(kValue), "alice").has_value());
    Vault other(*b.db, dir / "other.key");
    auto e = other.get("user", "alice", "K", "alice", "t");
    REQUIRE(!e.has_value());
    CHECK(!e.error().message.contains(kValue));
    // A row moved to another account does not decrypt: the AAD binds scope/owner/name.
    REQUIRE(b.db->execute("UPDATE act_secrets SET owner='mallory'").has_value());
    CHECK(!b.vault->get("user", "mallory", "K", "mallory", "t").has_value());
}

TEST(vault_ported_short_key_file_refused) {
    const fs::path dir = dir_for("shortkey");
    std::ofstream(dir / "bad.key", std::ios::binary) << "short";
    Box b(dir, "bad.key");
    CHECK(!b.vault->put("user", "a", "X", Json(kValue), "a").has_value());
}

TEST(vault_ported_listing_and_audit_never_show_value) {
    const fs::path dir = dir_for("listing");
    Box b(dir);
    REQUIRE(b.vault->put("user", "alice", "TOKEN", Json(kValue), "alice").has_value());
    auto s = b.vault->get("user", "alice", "TOKEN", "alice", "test");
    REQUIRE(s.has_value());
    CHECK(!s->describe().contains(kValue));
    auto listing = b.vault->list("user", "alice");
    REQUIRE(listing.has_value());
    CHECK((*listing)[0]["name"].str() == "TOKEN" && (*listing)[0]["used"].truthy() && !(*listing)[0].contains("blob"));
    CHECK(!listing->dump().contains(kValue));
    CHECK(audit_kinds(*b.db) == (std::vector<std::string>{"secret.create", "secret.use"}));
    auto audit = b.db->query("SELECT * FROM act_audit");
    REQUIRE(audit.has_value());
    for (const auto& r : *audit)
        for (const auto& v : r.values())
            if (const auto* t = v.as_text()) CHECK(!t->contains(kValue));
}

TEST(vault_ported_rotate_delete_and_isolation) {
    const fs::path dir = dir_for("rotate");
    Box b(dir);
    REQUIRE(b.vault->put("user", "alice", "K", Json(kValue), "alice").has_value());
    REQUIRE(b.vault->put("user", "alice", "K", Json("another-value-9999"), "alice").has_value());
    CHECK(b.vault->get("user", "alice", "K", "alice", "t")->reveal() == "another-value-9999");
    auto bob = b.vault->list("user", "bob");
    REQUIRE(bob.has_value());
    CHECK(bob->size() == 0);
    CHECK(!b.vault->get("user", "bob", "K", "bob", "t").has_value());
    REQUIRE(b.vault->put("deployment", "admin", "K", Json("deployment-value-1234"), "admin").has_value());
    CHECK(b.vault->get("deployment", "anyone", "K", "anyone", "t")->reveal() == "deployment-value-1234");   // one deployment namespace
    CHECK(b.vault->get("user", "alice", "K", "alice", "t")->reveal() == "another-value-9999");
    CHECK(b.vault->remove("user", "alice", "K", "alice").value_or(false));
    CHECK(!b.vault->remove("user", "alice", "K", "alice").value_or(true));
    const auto kinds = audit_kinds(*b.db);
    CHECK(std::find(kinds.begin(), kinds.end(), "secret.rotate") != kinds.end() && std::find(kinds.begin(), kinds.end(), "secret.delete") != kinds.end());
}

TEST(vault_ported_bad_names_refused) {
    Box b(dir_for("names"));
    for (const std::string& name : {std::string(), std::string("1abc"), std::string("a-b"), std::string(65, 'x'), std::string("a b"),
                                   std::string("{{secret:x}}")})
        CHECK(!b.vault->put("user", "a", name, Json(kValue), "a").has_value());
}

TEST(vault_ported_bad_values_refused) {
    Box b(dir_for("values"));
    for (const Json& v : {Json(""), Json("a\nb"), Json(std::string(8193, 'x')), Json()})
        CHECK(!b.vault->put("user", "a", "N", v, "a").has_value());
}

TEST(vault_ported_refs_and_mask) {
    CHECK(secret_refs("Bearer {{secret:TOKEN}} and {{ secret:B_2 }}") == (std::vector<std::string>{"TOKEN", "B_2"}));
    CHECK_EQ(mask(std::string("echo ") + std::string(kValue) + " done", {std::string(kValue)}), std::string("echo **** done"));
}
