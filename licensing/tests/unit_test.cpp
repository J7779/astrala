// Unit tests of the generator's own code: crypto vectors, key files, PKCS#8, ledger chain, keychain mode (opt-in,
// temporary keychain file only).
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <string>

#include "astrala/license/cjson.hpp"
#include "astrala/license/license.hpp"
#include "crypto.hpp"
#include "keystore.hpp"
#include "ledger.hpp"
#include "system.hpp"
#include "test.hpp"
#include "vectors.hpp"

using namespace astrala;
using namespace astrala::licensing;
namespace cj = astrala::license::cjson;

namespace {

std::string scratch(std::string_view name) {
    const std::string base = ASTRALA_TEST_DATA;
    std::filesystem::create_directories(base);
    std::string tmpl = base + "/" + std::string(name) + "-XXXXXX";
    REQUIRE(::mkdtemp(tmpl.data()) != nullptr);
    return tmpl;
}

std::string hex(const SecureBytes& b) { return license::hex_lower(b.view()); }

}   // namespace

TEST(pbkdf2_vectors) {
    for (const auto& v : vectors::kPbkdf2) {
        auto out = pbkdf2_sha256(license::as_bytes(v.password), license::as_bytes(v.salt), v.iterations, 64);
        REQUIRE(out.has_value());
        CHECK_EQ(hex(*out), std::string(v.expect));
    }
    CHECK(!pbkdf2_sha256(license::as_bytes("x"), license::as_bytes("y"), 0, 32));
}

TEST(scrypt_vectors_including_production_parameters) {
    for (const auto& v : vectors::kScrypt) {
        auto out = scrypt(license::as_bytes(v.password), license::as_bytes(v.salt), v.n, v.r, v.p, v.expect.size() / 2);
        REQUIRE(out.has_value());
        CHECK_EQ(hex(*out), std::string(v.expect));
    }
    CHECK(!scrypt(license::as_bytes("x"), license::as_bytes("y"), 1000, 8, 1, 32));          // not a power of 2
    CHECK(!scrypt(license::as_bytes("x"), license::as_bytes("y"), 1U << 21, 8, 1, 32));      // too large
    CHECK(!scrypt(license::as_bytes("x"), license::as_bytes("y"), 1U << 20, 32, 1, 32));     // > 1 GiB memory
}

TEST(gcm_vectors_and_tampering) {
    for (const auto& v : vectors::kGcm) {
        const auto key = *license::hex_decode(v.key, 32);
        const auto iv = *license::hex_decode(v.iv, 12);
        const auto pt = *license::hex_decode(v.pt, 1024);
        const auto aad = *license::hex_decode(v.aad, 1024);
        auto sealed = gcm_seal(key, iv, pt, aad);
        REQUIRE(sealed.has_value());
        CHECK_EQ(license::hex_lower(*sealed), std::string(v.ct) + std::string(v.tag));
        auto opened = gcm_open(key, iv, *sealed, aad);
        REQUIRE(opened.has_value());
        CHECK_EQ(hex(*opened), std::string(v.pt));
        for (std::size_t i = 0; i < sealed->size(); ++i) {
            auto bad = *sealed;
            bad[i] ^= 0x01;
            CHECK(!gcm_open(key, iv, bad, aad));
        }
        auto other_aad = aad;
        other_aad.push_back(0);
        CHECK(!gcm_open(key, iv, *sealed, other_aad));
        CHECK(!gcm_open(key, iv, license::ByteView(*sealed).first(sealed->size() - 1), aad));
    }
    CHECK(!gcm_open(Bytes(32), Bytes(12), Bytes(15), {}));   // shorter than a tag
}

TEST(random_uuid_is_v4) {
    for (int i = 0; i < 50; ++i) {
        auto u = random_uuid_v4();
        REQUIRE(u.has_value());
        CHECK(license::is_uuid_v4(*u));
    }
}

TEST(pkcs8_round_trip_and_strictness) {
    auto key = generate_memory_key();
    REQUIRE(key.has_value());
    const Bytes d(32, 0x42);
    auto der = pkcs8_encode(d, key->point);
    REQUIRE(der.has_value());
    CHECK_EQ(der->size(), std::size_t{138});
    auto back = pkcs8_decode(der->view());
    REQUIRE(back.has_value());
    CHECK(back->point == key->point);
    CHECK(license::equal_constant_time(back->d.view(), d));
    for (std::size_t i = 0; i < der->size(); ++i) {
        if (i >= 36 && i < 68) continue;     // the scalar itself
        if (i >= 73) break;                  // the point
        SecureBytes bad(der->view());
        bad.span()[i] ^= 0x01;
        CHECK(!pkcs8_decode(bad.view()));
    }
    CHECK(!pkcs8_decode(license::ByteView(der->view()).first(137)));
}

TEST(key_file_round_trip_wrong_passphrase_and_downgrade) {
    auto key = generate_memory_key();
    REQUIRE(key.has_value());
    const auto pass = license::as_bytes("correct horse battery staple");
    auto file = seal_key_file(*key, pass, 1'800'000'000, KdfParams{});
    REQUIRE(file.has_value());
    CHECK(file->find("\"n\":131072") != std::string::npos);
    auto back = open_key_file(*file, pass);
    REQUIRE(back.has_value());
    CHECK_EQ(back->key_id, key->key_id);
    auto sig = sign(*back, "message");
    REQUIRE(sig.has_value());
    CHECK(license::verify_p256(key->point, license::as_bytes("message"), *sig));
    auto wrong = open_key_file(*file, license::as_bytes("correct horse battery stapl3"));
    REQUIRE(!wrong.has_value());
    CHECK_EQ(wrong.error().code, std::string("auth"));
    // Lowering N is refused (min_n), and changing any authenticated field breaks the tag.
    std::string weaker = *file;
    weaker.replace(weaker.find("\"n\":131072"), 10, "\"n\":16384");
    CHECK(!open_key_file(weaker, pass));
    std::string renamed = *file;
    const auto at = renamed.find("\"created\":1800000000");
    REQUIRE(at != std::string::npos);
    renamed.replace(at, 20, "\"created\":1800000001");
    auto r = open_key_file(renamed, pass);
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("auth"));
    // Truncation at every 97th byte never opens.
    for (std::size_t i = 0; i + 1 < file->size(); i += 97) CHECK(!open_key_file(file->substr(0, i), pass));
}

TEST(ledger_chain_and_tamper_detection) {
    const std::string dir = scratch("ledger");
    const std::string path = dir + "/ledger.jsonl";
    for (int i = 0; i < 5; ++i) {
        auto head = ledger_append(path, {{"event", cj::string("issue")}, {"id", cj::integer(i)}}, 1000 + i, "tester");
        REQUIRE(head.has_value());
    }
    auto ok = ledger_read(path);
    REQUIRE(ok.has_value());
    CHECK_EQ(ok->entries.size(), std::size_t{5});
    const std::string text = *read_file(path, 1 << 20);
    std::vector<std::string> lines;
    for (std::size_t pos = 0; pos < text.size();) {
        const auto nl = text.find('\n', pos);
        lines.push_back(text.substr(pos, nl - pos));
        pos = nl + 1;
    }
    const auto join_lines = [](const std::vector<std::string>& ls) {
        std::string s;
        for (const auto& l : ls) s += l + "\n";
        return s;
    };
    CHECK(ledger_parse(join_lines(lines)).has_value());
    {   // edit a value in line 2
        auto ls = lines;
        ls[1].replace(ls[1].find("\"id\":1"), 6, "\"id\":7");
        auto r = ledger_parse(join_lines(ls));
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("tamper"));
        CHECK(r.error().message.find("line 3") != std::string::npos);   // line 3's prev no longer matches
    }
    {   // delete line 3
        auto ls = lines;
        ls.erase(ls.begin() + 2);
        CHECK(!ledger_parse(join_lines(ls)));
    }
    {   // swap lines 2 and 3
        auto ls = lines;
        std::swap(ls[1], ls[2]);
        CHECK(!ledger_parse(join_lines(ls)));
    }
    {   // edit the last line: detected by... nothing after it - only by its own canonical/seq checks or the head
        auto ls = lines;
        ls[4].replace(ls[4].find("\"id\":4"), 6, "\"id\":9");
        auto r = ledger_parse(join_lines(ls));
        REQUIRE(r.has_value());
        CHECK(r->head != ok->head);   // the recorded head hash exposes it
    }
    CHECK(!ledger_parse(join_lines(lines).substr(0, text.size() - 3)));     // torn last line
    CHECK(!ledger_parse(join_lines(lines) + "{\"x\":1}\n"));                   // appended junk
    // A broken chain refuses further appends.
    REQUIRE(replace_file(path, [&] {
        auto ls = lines;
        std::swap(ls[0], ls[1]);
        return join_lines(ls);
    }()).has_value());
    CHECK(!ledger_append(path, {{"event", cj::string("issue")}}, 2000, "tester"));
    std::filesystem::remove_all(dir);
}

TEST(private_dir_and_location_checks) {
    const std::string dir = scratch("perm");
    CHECK(check_private_dir(dir).has_value());   // mkdtemp makes 0700
    ::chmod(dir.c_str(), 0755);
    CHECK(!check_private_dir(dir));
    ::chmod(dir.c_str(), 0700);
    // ASTRALA_TEST_DATA lies inside the repository: secret locations there are refused.
    CHECK(inside_git_repository(dir));
    CHECK(!check_secret_location(dir + "/key.enc"));
    CHECK(!inside_git_repository("/"));
    const std::string f = dir + "/f";
    REQUIRE(write_new_file(f, "x").has_value());
    CHECK(check_private_file(f).has_value());
    CHECK(!write_new_file(f, "y"));          // never overwrites
    ::chmod(f.c_str(), 0644);
    CHECK(!check_private_file(f));
    CHECK_EQ(parse_date("2026-12-09").value_or(0), std::int64_t{1'796'774'400});
    CHECK(!parse_date("2026-02-30"));
    CHECK(!parse_date("2026-1-01"));
    CHECK_EQ(format_time(0), std::string("1970-01-01 00:00:00 UTC"));
    std::filesystem::remove_all(dir);
}

// EXPERIMENTAL / UNTESTED MODE. Owner's rule: nothing creates or modifies keychains without their say-so - do not
// run this without the owner's explicit permission; ctest forces it off. Opt-in (ASTRALA_LICENSE_KEYCHAIN_TEST=1): creates a TEMPORARY keychain file under .test-data, makes a key there,
// checks it is non-extractable and loadable, then deletes the temporary keychain. Signing is not exercised because
// the key's access list makes macOS ask the user for approval (a dialog), by design.
TEST(keychain_mode_in_temporary_keychain) {
    const char* opt = std::getenv("ASTRALA_LICENSE_KEYCHAIN_TEST");
    if (opt == nullptr || std::string_view(opt) != "1") {
        std::fputs("  keychain test skipped (set ASTRALA_LICENSE_KEYCHAIN_TEST=1)\n", stderr);
        return;
    }
    const std::string dir = scratch("keychain");
    const std::string path = dir + "/test.keychain-db";
    auto made = test_keychain_create(path, "temporary-test-password");
    if (!made) std::fputs(std::format("  {}\n", made.error().message).c_str(), stderr);
    REQUIRE(made.has_value());
    auto key = keychain_create("com.astrala.license-signing.test", path);
    if (!key) std::fputs(std::format("  {}\n", key.error().message).c_str(), stderr);
    if (key) {
        CHECK(key_is_non_extractable(*key));
        auto again = keychain_load("com.astrala.license-signing.test", path);
        CHECK(again.has_value() && again->key_id == key->key_id);
    }
    CHECK(test_keychain_delete(path).has_value());
    std::filesystem::remove_all(dir);
    CHECK(key.has_value());
}
