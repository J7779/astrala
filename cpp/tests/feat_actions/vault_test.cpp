// Vault tests (WP-12): tests/unit/test_vault.py ports, masking, and Python <-> C++ interop against a Python-made
// golden vault (both directions, wrong key, a flipped byte in every region of the blob: refused, nothing returned).
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <vector>
#include <format>
#include <string>

#include "astrala/crypto/aead.hpp"
#include "astrala/crypto/codec.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_actions/vault.hpp"
#include "test.hpp"
#include "db/win_acl.hpp"

namespace {
#include "schema.sql.inc"
}

using namespace astrala;
using namespace astrala::feat_actions;
namespace fs = std::filesystem;

namespace {

fs::path vault_dir(const std::string& name) {
    fs::path p = fs::path(ASTRALA_APP_SCRATCH) / "vault" / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

struct Box {
    explicit Box(const fs::path& dir) {
        auto d = db::Database::open(dir / "v.db");
        if (d) db = std::make_unique<db::Database>(std::move(*d));
        if (db) (void)db->script(kSchema);
        if (db) vault = std::make_unique<Vault>(*db, dir / "vault.key");
    }
    std::unique_ptr<db::Database> db;
    std::unique_ptr<Vault> vault;
};

// Golden vault of the Python reference (fixtures/vault_py/, made once on 2026-12-10 by astrala/vault.py through the
// removed vault_interop.py; see docs/status/cleanup2.md): its 32-byte key file and its act_secrets rows (TSV, blob
// in hex). Values: FROM_PY (user u1) "pw-été-0123456789", S (user u1) "value-0123456789", DEP (deployment)
// "flip-me-0123456789".
const fs::path kPyVault = fs::path(ASTRALA_ACTIONS_FIXTURES) / "vault_py";

std::string read_bytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// Copies the golden key (0600) and inserts the golden rows into <dir>/v.db (schema made by the C++ vault).
void install_py_vault(const fs::path& dir) {
    fs::copy_file(kPyVault / "vault.key", dir / "vault.key", fs::copy_options::overwrite_existing);
    fs::permissions(dir / "vault.key", fs::perms::owner_read | fs::perms::owner_write);
    Box b(dir);
    REQUIRE(b.db != nullptr);
    std::istringstream rows(read_bytes(kPyVault / "act_secrets.tsv"));
    std::string line;
    int n = 0;
    while (std::getline(rows, line)) {
        std::vector<std::string> c;
        std::size_t start = 0;
        for (std::size_t tab; (tab = line.find('\t', start)) != std::string::npos; start = tab + 1) c.push_back(line.substr(start, tab - start));
        c.push_back(line.substr(start));
        REQUIRE(c.size() == 10);
        auto blob = crypto::codec::hex_decode(c[4]);
        REQUIRE(blob.has_value());
        std::vector<std::uint8_t> raw;
        for (auto x : *blob) raw.push_back(std::to_integer<std::uint8_t>(x));
        const std::vector<db::Value> args{db::Value(c[0]), db::Value(c[1]), db::Value(c[2]), db::Value(c[3]), db::Value::blob(raw),
                                          db::Value(c[5]), db::Value(std::stod(c[6])), db::Value(std::stod(c[7])),
                                          c[8].empty() ? db::Value() : db::Value(std::stod(c[8])), db::Value(std::stoi(c[9]))};
        REQUIRE(b.db->execute("INSERT INTO act_secrets (id, scope, owner, name, blob, last4, created, updated, used, short) "
                              "VALUES (?,?,?,?,?,?,?,?,?,?)", args).has_value());
        ++n;
    }
    REQUIRE(n == 3);
}

// The blob of a stored secret.
std::vector<std::uint8_t> blob_of(db::Database& d, std::string_view scope, std::string_view owner, std::string_view name) {
    const std::vector<db::Value> args{db::Value(scope), db::Value(owner), db::Value(name)};
    auto r = d.one("SELECT blob FROM act_secrets WHERE scope=? AND owner=? AND name=?", args);
    if (!r || !*r) return {};
    auto b = (**r).get_blob("blob");
    if (!b) return {};
    return {b->begin(), b->end()};
}

// Python's Vault.decrypt, done with the crypto primitives: AES-256-GCM, nonce = blob[:12], AAD
// "astrala-vault:v1:<scope>:<owner or *>:<name>". Error when the blob does not open.
std::optional<std::string> py_decrypt(const std::string& key, std::span<const std::uint8_t> blob, std::string_view aad) {
    if (blob.size() < 12 + 16) return std::nullopt;
    auto g = crypto::Aes256Gcm::create(crypto::as_bytes(key));
    if (!g) return std::nullopt;
    const auto bytes = std::as_bytes(blob);
    auto pt = g->open(bytes.first(12), bytes.subspan(12), crypto::as_bytes(aad));
    if (!pt) return std::nullopt;
    return crypto::to_string(pt->view());
}

}   // namespace

TEST(vault_round_trip_and_listing) {
    Box b(vault_dir("roundtrip"));
    REQUIRE(b.vault != nullptr);
    auto put = b.vault->put("user", "u1", "API_KEY", Json("sk-test-1234567890"), "u1");
    REQUIRE(put.has_value());
    CHECK(!python_json_dumps(*put).contains("sk-test-1234567890"));
    CHECK_EQ((*put)["last4"].str(), std::string("7890"));
    auto got = b.vault->get("user", "u1", "API_KEY", "u1", "test");
    REQUIRE(got.has_value());
    CHECK_EQ(std::string(got->reveal()), std::string("sk-test-1234567890"));
    CHECK_EQ(got->describe(), std::string("Secret(API_KEY=****)"));
    auto other = b.vault->get("user", "u2", "API_KEY", "u2", "test");
    REQUIRE(!other.has_value());
    CHECK(other.error().message.starts_with("No secret"));
    auto list = b.vault->list("user", "u1");
    REQUIRE(list.has_value());
    CHECK_EQ(list->size(), 1u);
    CHECK(!python_json_dumps(*list).contains("sk-test"));
    auto bad = b.vault->put("user", "u1", "has space", Json("x"), "u1");
    CHECK(!bad.has_value());
    auto removed = b.vault->remove("user", "u1", "API_KEY", "u1");
    REQUIRE(removed.has_value());
    CHECK(*removed);
}

TEST(vault_masking_forms) {
    const std::string v = "s3cr3t-v4lue-with/+chars";
    const std::string text = std::format("a {} b {} c", v, crypto::codec::hex_encode(std::span(reinterpret_cast<const std::byte*>(v.data()), v.size())));
    const std::string masked = mask(text, {v});
    CHECK(!masked.contains(v));
    CHECK(!maskable("short"));
    CHECK(maskable("longenough"));
    CHECK(is_ref_only("{{secret:TOKEN}}"));
    CHECK(is_ref_only(" {{ secret:TOKEN }} "));
    CHECK(!is_ref_only("Bearer {{secret:TOKEN}}"));
    CHECK(has_ref("x {{secret:A_B}} y"));
    CHECK_EQ(secret_refs("{{secret:A}} {{secret:B}}").size(), 2u);
}

// Python -> C++: secrets the Python vault wrote open in C++. C++ -> Python: what C++ writes opens with Python's
// decryption scheme (checked against the golden first), and a C++-made key file has the Python key file's form.
TEST(vault_interop_python_to_cpp_and_back) {
    const fs::path dir = vault_dir("interop");
    install_py_vault(dir);
    const std::string key = read_bytes(dir / "vault.key");
    REQUIRE(key.size() == 32);
    {
        Box b(dir);
        REQUIRE(b.vault != nullptr);
        auto got = b.vault->get("user", "u1", "FROM_PY", "u1", "interop");
        REQUIRE(got.has_value());
        CHECK_EQ(std::string(got->reveal()), std::string("pw-\xc3\xa9t\xc3\xa9-0123456789"));
        auto dep = b.vault->get("deployment", "admin", "DEP", "admin", "interop");
        REQUIRE(dep.has_value());
        CHECK_EQ(std::string(dep->reveal()), std::string("flip-me-0123456789"));
        // the independent decoder reads the Python blob
        CHECK_EQ(py_decrypt(key, blob_of(*b.db, "user", "u1", "FROM_PY"), "astrala-vault:v1:user:u1:FROM_PY").value_or("<none>"),
                 std::string("pw-\xc3\xa9t\xc3\xa9-0123456789"));
        REQUIRE(b.vault->put("deployment", "admin", "FROM_CPP", Json("cpp-value-abcdefgh"), "admin").has_value());
        const auto blob = blob_of(*b.db, "deployment", "*", "FROM_CPP");
        CHECK_EQ(blob.size(), std::size_t{12 + 18 + 16});
        CHECK_EQ(py_decrypt(key, blob, "astrala-vault:v1:deployment:*:FROM_CPP").value_or("<none>"), std::string("cpp-value-abcdefgh"));
        CHECK(!py_decrypt(key, blob, "astrala-vault:v1:deployment:*:OTHER").has_value());
    }
    const fs::path fresh = vault_dir("interop-fresh");
    {
        Box b(fresh);   // C++ creates the key
        REQUIRE(b.vault->put("user", "u1", "X", Json("zzzzzzzzzzzz"), "u1").has_value());
        const std::string k2 = read_bytes(fresh / "vault.key");
        CHECK_EQ(k2.size(), std::size_t{32});   // raw 32 bytes, as Python writes and requires
#if ASTRALA_WINDOWS   // std::filesystem knows no access lists there
        CHECK(astrala::test::win::owner_only(fresh / "vault.key"));
#else
        CHECK((fs::status(fresh / "vault.key").permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));
#endif
        CHECK_EQ(py_decrypt(k2, blob_of(*b.db, "user", "u1", "X"), "astrala-vault:v1:user:u1:X").value_or("<none>"), std::string("zzzzzzzzzzzz"));
    }
}

TEST(vault_interop_wrong_key_refused_both_ways) {
    const fs::path a = vault_dir("key-a"), b = vault_dir("key-b");
    install_py_vault(a);
    const std::string py_key = read_bytes(a / "vault.key");
    {
        Box other(b);   // creates its own key
        REQUIRE(other.vault != nullptr);
        REQUIRE(other.vault->put("user", "u1", "X", Json("zzzzzzzzzzzz"), "u1").has_value());
        // the C++ blob does not open with the Python key
        CHECK(!py_decrypt(py_key, blob_of(*other.db, "user", "u1", "X"), "astrala-vault:v1:user:u1:X").has_value());
    }
    // Same database, the other folder's key.
    fs::copy_file(b / "vault.key", a / "vault.key", fs::copy_options::overwrite_existing);
    Box box(a);
    auto got = box.vault->get("user", "u1", "S", "u1", "t");
    REQUIRE(!got.has_value());
    CHECK(!got.error().message.contains("value-0123456789"));
}

TEST(vault_flipped_byte_in_every_region_refused) {
    const fs::path dir = vault_dir("flip");
    install_py_vault(dir);
    const std::string key = read_bytes(dir / "vault.key");
    std::vector<std::uint8_t> py_blob;
    {
        Box b(dir);
        py_blob = blob_of(*b.db, "deployment", "*", "DEP");
    }
    const int len = static_cast<int>(py_blob.size());
    REQUIRE(len == 12 + 18 + 16);
    // Nonce (0, 11), ciphertext (12, 29), tag (30, last).
    for (int index : {0, 11, 12, 20, 29, 30, len - 1}) {
        const fs::path d = vault_dir(std::format("flip-{}", index));
        fs::copy_file(dir / "v.db", d / "v.db");
        fs::copy_file(dir / "vault.key", d / "vault.key");
        auto flipped = py_blob;
        flipped[static_cast<std::size_t>(index)] ^= 0x01;
        Box b(d);
        const std::vector<db::Value> args{db::Value::blob(flipped)};
        REQUIRE(b.db->execute("UPDATE act_secrets SET blob=? WHERE name='DEP'", args).has_value());
        auto got = b.vault->get("deployment", "admin", "DEP", "admin", "t");
        CHECK(!got.has_value());
        if (!got) CHECK(!got.error().message.contains("flip-me"));
        CHECK(!py_decrypt(key, flipped, "astrala-vault:v1:deployment:*:DEP").has_value());
    }
    // C++-written blob, flipped, refused by both.
    const fs::path c = vault_dir("flip-cpp");
    Box b(c);
    REQUIRE(b.vault->put("user", "u1", "S", Json("cpp-flip-0123456789"), "u1").has_value());
    auto blob = blob_of(*b.db, "user", "u1", "S");
    REQUIRE(!blob.empty());
    blob.back() ^= 0x01;
    const std::vector<db::Value> args{db::Value::blob(blob)};
    REQUIRE(b.db->execute("UPDATE act_secrets SET blob=? WHERE name='S'", args).has_value());
    CHECK(!b.vault->get("user", "u1", "S", "u1", "t").has_value());
    CHECK(!py_decrypt(read_bytes(c / "vault.key"), blob, "astrala-vault:v1:user:u1:S").has_value());
}
