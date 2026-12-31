// Follow-up tests (2026-12-09): the streamed restore upload (temp file, caps, disconnects), every hostile archive of
// the Python fixture set sent through the streaming route, the restore's schema step (an older database is usable at
// once; a database that cannot be upgraded changes nothing), the settings reload, and the audit rows compared with
// Python's.
#if !ASTRALA_WINDOWS
#include <sys/stat.h>
#endif

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <print>
#include <stdexcept>
#include <thread>

#include "astrala/app/version.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "dataops.hpp"
#include "support.hpp"
#include "base/mode_check.hpp"
#include "feat_knowledge/sock.hpp"
#include "refusal.hpp"
#include "test.hpp"

const astrala::app::Feature& astrala_feature_dataops();

using namespace astrala;
using namespace astrala::feat_dataops;
using astrala::testing::TestApp;

namespace {

const stdfs::path kFix = stdfs::path(ASTRALA_DATAOPS_FIXTURES) / "archive";

std::string scratch() { return std::string(ASTRALA_DATAOPS_SCRATCH) + "/streaming"; }
std::string read(const stdfs::path& p) { return fs::read_file(p, 512ULL * 1024 * 1024).value_or(""); }
Json parse(std::string_view s) { return Json::parse(s).value_or(Json()); }

app::Principal person(std::string id, app::Role role) {
    app::Principal p;
    p.id = std::move(id);
    p.email = p.id + "@example.com";
    p.role = role;
    return p;
}

stdfs::path temp_dir(TestApp& t) { return stdfs::path(t.services().paths().runtime) / "uploads-tmp"; }

std::size_t files_in(const stdfs::path& d) {
    std::size_t n = 0;
    std::error_code ec;
    for (stdfs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) ++n;
    return n;
}

bool wait_until(const std::function<bool()>& f, int ms = 5000) {
    for (int i = 0; i < ms / 20; ++i) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return f();
}

// A loopback connection that never raises SIGPIPE (tests/feat_knowledge/sock.hpp).
testsock::Sock connect_to(std::uint16_t port) { return testsock::connect_loopback(port); }

bool send_all(testsock::Sock s, std::string_view b) {
    while (!b.empty()) {
        const long n = testsock::send_nosignal(s, b.data(), b.size());
        if (n <= 0) return false;
        b.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

// The encrypted variants of the frozen archive fixtures (same rule as archive_test.cpp).
std::optional<std::string> enc_variant(const std::string& name, const std::string& enc) {
    const std::size_t hlen = 42, c = kChunk + 16;
    if (name == "enc_ok.zip.enc" || name == "enc_wrong.zip.enc" || name == "enc_empty_pw.zip.enc") return enc;
    if (name == "enc_trunc_header.zip.enc") return enc.substr(0, 30);
    if (name == "enc_trunc_chunk.zip.enc") return enc.substr(0, hlen + c);
    if (name == "enc_trunc_mid.zip.enc") return enc.substr(0, hlen + 1000);
    if (name == "enc_trunc_last.zip.enc") return enc.substr(0, enc.size() - 1);
    if (name == "enc_appended.zip.enc") return enc + std::string(17, 'x');
    if (name == "enc_reordered.zip.enc") return enc.substr(0, hlen) + enc.substr(hlen + c) + enc.substr(hlen, c);
    const std::pair<std::string_view, std::pair<std::size_t, unsigned char>> flips[] = {
        {"magic", {3, 0x40}}, {"n", {14, 0x01}}, {"r", {17, 0x01}}, {"p", {18, 0x02}}, {"salt", {21, 0x40}},
        {"prefix", {hlen - 2, 0x40}}, {"chunk0", {hlen + 10, 0x40}}, {"tag0", {hlen + c - 3, 0x40}},
        {"chunk1", {hlen + c + 5, 0x40}}, {"taglast", {enc.size() - 2, 0x40}}};
    for (const auto& [region, f] : flips) {
        if (name == std::format("enc_flip_{}.zip.enc", region)) {
            std::string b = enc;
            b[f.first] = static_cast<char>(static_cast<unsigned char>(b[f.first]) ^ f.second);
            return b;
        }
    }
    return std::nullopt;
}

std::int64_t count(db::Database& d, std::string_view sql) {
    auto r = d.one(sql);
    return r && *r ? (**r).at(0).as_int().value_or(-1) : -1;
}

// A backup made from a copy of the fixture folder after `prepare` changed its database.
stdfs::path backup_of_modified_folder(std::string_view name, const std::function<void(db::Database&)>& prepare) {
    const stdfs::path root = stdfs::path(scratch()) / name;
    std::error_code ec;
    stdfs::remove_all(root, ec);
    stdfs::create_directories(root, ec);
    stdfs::copy(kFix / "folder", root / "data", stdfs::copy_options::recursive, ec);
    {
        auto d = db::Database::open(root / "data" / "astrala.db", db::OpenOptions{.app_pragmas = false});
        if (!d) return {};
        prepare(*d);
    }
    auto b = create_backup(Options{}, Env{root / "data", db::kCoreSchemaVersion, "3.0.0"});
    if (!b) {
        std::println("backup failed: {}", b.error().message);
        return {};
    }
    return root / "data" / "backups" / (*b)["name"].str();
}

}   // namespace

TEST(upload_streams_to_a_private_temp_file_and_cleans_up) {
    TestApp t({.features = {&astrala_feature_dataops()}, .scratch = scratch(), .name = "upload"});
    REQUIRE(t.ok());
    const stdfs::path tmp = temp_dir(t);
    CHECK(stdfs::weakly_canonical(tmp).generic_string().starts_with(stdfs::weakly_canonical(t.services().paths().data).generic_string() + "/"));
    // success: the archive lands in backups/ (0600), no temp file is left
    const std::string archive = read(kFix / "py_plain.zip");
    auto ok = t.post("/api/dataops/restore/upload", archive);
    REQUIRE(ok.status == 200);
    CHECK_EQ(ok.json()["size"].int_or(0), static_cast<std::int64_t>(archive.size()));
    const stdfs::path stored = stdfs::path(t.services().paths().data) / "backups" / ok.jstr("name");
#if ASTRALA_WINDOWS
    REQUIRE(stdfs::is_regular_file(stored));
    CHECK_MODE(stored, 0600u);   // the owner-only DACL
#else
    struct stat st{};
    REQUIRE(::stat(stored.c_str(), &st) == 0);
    CHECK_EQ(st.st_mode & 0777, 0600u);
#endif
    CHECK(read(stored) == archive);
    CHECK_EQ(files_in(tmp), std::size_t{0});
    // failure (not an archive): 400 with Python's text, nothing stored, temp gone
    const auto before = files_in(stdfs::path(t.services().paths().data) / "backups");
    auto bad = t.post("/api/dataops/restore/upload", std::string(4096, 'x'));
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(bad.jstr("detail"), std::string("This is not an Astrala backup (expected a .zip or .zip.enc file)."));
    CHECK_EQ(files_in(stdfs::path(t.services().paths().data) / "backups"), before);
    CHECK_EQ(files_in(tmp), std::size_t{0});
    // a client that disconnects mid-upload: the temp file exists (0600) while the body arrives, then is removed
    const testsock::Sock s = connect_to(t.port());
    REQUIRE(s != testsock::kNone);
    REQUIRE(send_all(s, "POST /api/dataops/restore/upload HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/octet-stream\r\n"
                        "Content-Length: 67108864\r\n\r\n"));
    REQUIRE(send_all(s, std::string("PK\x03\x04", 4) + std::string(4 * 1024 * 1024, 'a')));
    bool seen = wait_until([&] { return files_in(tmp) == 1; });
    CHECK(seen);
    if (seen) {
        for (const auto& e : stdfs::directory_iterator(tmp)) {
#if ASTRALA_WINDOWS
            CHECK(stdfs::is_regular_file(stdfs::symlink_status(e.path())));
            // no access for anybody but the owner (the folder's private list, which also has "execute")
            CHECK_EQ(astrala::fs::get_mode(e.path()).value_or(0777) & 0077u, 0u);
#else
            struct stat ts{};
            REQUIRE(::lstat(e.path().c_str(), &ts) == 0);
            CHECK(S_ISREG(ts.st_mode));
            CHECK_EQ(ts.st_mode & 0777, 0600u);
#endif
        }
    }
    testsock::close(s);
    CHECK(wait_until([&] { return files_in(tmp) == 0; }, 20000));
    CHECK_EQ(files_in(stdfs::path(t.services().paths().data) / "backups"), before);
}

TEST(upload_anonymous_cap_applies_before_the_credential_is_known) {
    // Server mode: a request without cookie / Authorization / key header gets the 1 MiB anonymous cap even though the
    // stand-in principal is an administrator (server._body_limit decides from the headers before any credential).
    TestApp t({.features = {&astrala_feature_dataops()}, .mode = "server", .principal = person("admin1", app::Role::admin),
               .scratch = scratch(), .name = "cap"});
    REQUIRE(t.ok());
    const stdfs::path tmp = temp_dir(t);
    auto big = t.post("/api/dataops/restore/upload", std::string("PK\x03\x04", 4) + std::string(2 * 1024 * 1024, 'a'));
    CHECK_EQ(big.status, 413);
    CHECK_EQ(files_in(tmp), std::size_t{0});
    // the same body sent without Content-Length (chunked) is counted while it is read
    std::string chunked = "POST /api/dataops/restore/upload HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
    const std::string piece(256 * 1024, 'b');
    for (int i = 0; i < 8; ++i) chunked += std::format("{:x}\r\n{}\r\n", piece.size(), piece);
    chunked += "0\r\n\r\n";
    const testsock::Sock s = connect_to(t.port());
    REQUIRE(s != testsock::kNone);
    (void)send_all(s, chunked);
    std::string reply(64, '\0');
    const long n = testsock::recv(s, reply.data(), reply.size());
    testsock::close(s);
    CHECK(n > 0 && reply.starts_with("HTTP/1.1 413"));
    CHECK(wait_until([&] { return files_in(tmp) == 0; }));
    auto small = t.post("/api/dataops/restore/upload", read(kFix / "attacks" / "ok.zip"));
    CHECK_EQ(small.status, 200);
}

// Every hostile archive of fixtures/archive/expected.json through the streaming route: upload, then inspect.
TEST(hostile_archives_through_the_streaming_route) {
    TestApp t({.features = {&astrala_feature_dataops()}, .scratch = scratch(), .name = "hostile"});
    REQUIRE(t.ok());
    const Json expected = parse(read(kFix / "expected.json"));
    REQUIRE(expected.is_object());
    const std::string big = read(kFix / "py_big.zip.enc");
    const stdfs::path data = t.services().paths().data;
    std::size_t checked = 0;
    for (const auto& [name, want] : expected.members()) {
        std::string body;
        std::error_code ec;
        if (stdfs::exists(kFix / "attacks" / name, ec)) body = read(kFix / "attacks" / name);
        else if (auto v = enc_variant(name, big)) body = *v;
        else continue;
        auto up = t.post("/api/dataops/restore/upload", body);
        if (up.status == 400) {   // not even an archive (flipped magic, junk): refused at upload, as in Python
            CHECK(!body.starts_with(std::string_view("PK\x03\x04", 4)) && !body.starts_with(kEncMagic));
            ++checked;
            continue;
        }
        REQUIRE(up.status == 200);
        auto pv = t.post("/api/dataops/restore/inspect", Json::object({{"name", up.jstr("name")}, {"password", want["password"]}}).dump());
        if (want["stage"].contains("ok")) {
            CHECK_EQ(pv.status, 200);
            (void)t.post("/api/dataops/restore/cancel", "{}");
        } else if (want["stage"].contains("error")) {
            CHECK_EQ(pv.status, 400);
            if (name == "badjson.zip") CHECK(pv.jstr("detail").starts_with("The manifest is not valid JSON ("));
            else {
                std::string refusal = expected_refusal(want["stage"]["error"].str());
                constexpr std::string_view recorded = "newer than 3.0.0.";   // the version the messages were recorded with
                if (refusal.ends_with(recorded))
                    refusal.replace(refusal.size() - recorded.size(), recorded.size(), std::format("newer than {}.", app::kVersion));
                CHECK_EQ(pv.jstr("detail"), refusal);
            }
        } else {
            CHECK(pv.status == 400 || pv.status == 500);   // Python raised a non-backup exception (enc_flip_n)
            CHECK(pv.status == 400);                        // C++ refuses it as damaged
        }
        bool left = false;
        for (const auto& e : stdfs::directory_iterator(data)) left = left || e.path().filename().string().starts_with(".restore-");
        CHECK(!left);
        CHECK_EQ(t.del("/api/dataops/backups/" + up.jstr("name")).status, 200);
        ++checked;
    }
    CHECK(checked >= expected.members().size() - 1);
    CHECK_EQ(files_in(temp_dir(t)), std::size_t{0});
}

// An older database (schema 1: no channel/origin columns, no usage ledger) is usable right after the restore,
// without a restart, and the restored config is what the running server answers.
TEST(restore_of_an_older_database_is_usable_at_once) {
    const stdfs::path archive = backup_of_modified_folder("older", [](db::Database& d) {
        auto r = d.script("DROP INDEX sessions_channel; ALTER TABLE sessions DROP COLUMN origin; ALTER TABLE sessions DROP COLUMN channel;"
                          "DROP TRIGGER IF EXISTS usage_ledger_replies; DROP TABLE IF EXISTS usage_ledger; PRAGMA user_version=0;");
        if (!r) std::println("downgrade: {}", r.error().message);
    });
    REQUIRE(!archive.empty());
    TestApp t({.features = {&astrala_feature_dataops()}, .scratch = scratch(), .name = "older"});
    REQUIRE(t.ok());
    CHECK_EQ(t.put("/api/settings", R"({"theme": "light"})").status, 200);
    CHECK_EQ(t.get("/api/settings").json()["theme"].str(), std::string("light"));
    std::error_code ec;
    stdfs::create_directories(stdfs::path(t.services().paths().data) / "backups", ec);   // a fresh app may not have it yet
    stdfs::copy_file(archive, stdfs::path(t.services().paths().data) / "backups" / archive.filename(), ec);
    REQUIRE(!ec);
    auto pv = t.post("/api/dataops/restore/inspect", Json::object({{"name", archive.filename().string()}}).dump());
    REQUIRE(pv.status == 200);
    const std::int64_t audit_before = count(t.services().db(), "SELECT COUNT(*) FROM audit_log");
    auto ap = t.post("/api/dataops/restore/apply", Json::object({{"confirm", "RESTORE"}, {"token", pv.json()["token"]}}).dump());
    REQUIRE(ap.status == 200);
    CHECK(ap.json()["migrated"].items().size() >= 1);
    auto& d = t.services().db();
    CHECK_EQ(d.user_version().value_or(0), db::kCoreSchemaVersion);
    auto cols = d.columns("sessions");
    REQUIRE(cols.has_value());
    CHECK(std::ranges::find(*cols, "channel") != cols->end());   // added by the core migration (v1 -> v3)
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM sqlite_master WHERE type='trigger' AND name='usage_ledger_replies'"), 1);   // feature schema re-run
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM sessions"), 2);
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM auth_sessions"), 0);
    // the restored settings are live without a restart (SettingsStore::reload)
    CHECK_EQ(t.get("/api/settings").json()["theme"].str(), std::string("dark"));
    // the restored data is usable at once
    CHECK_EQ(t.get("/api/dataops/me/export").status, 200);
    CHECK_EQ(t.get("/api/dataops/backups").status, 200);
    // Python writes no audit_log row for a restore (nor for an export)
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM audit_log"), audit_before);
}

// A database the core migration cannot upgrade is refused before the swap: the previous data stays in place.
TEST(restore_refuses_a_database_that_cannot_be_upgraded) {
    const stdfs::path archive = backup_of_modified_folder("unupgradable", [](db::Database& d) {
        (void)d.script("CREATE TABLE sessions_old AS SELECT id, user_id, title FROM sessions; DROP TABLE sessions;"
                       "CREATE VIEW sessions AS SELECT * FROM sessions_old; PRAGMA user_version=1;");
    });
    REQUIRE(!archive.empty());
    TestApp t({.features = {&astrala_feature_dataops()}, .scratch = scratch(), .name = "unupgradable"});
    REQUIRE(t.ok());
    auto& d = t.services().db();
    REQUIRE(d.execute("INSERT INTO kv (k, v) VALUES ('marker', '\"before\"')").has_value());
    CHECK_EQ(t.put("/api/settings", R"({"theme": "light"})").status, 200);
    std::error_code ec;
    stdfs::create_directories(stdfs::path(t.services().paths().data) / "backups", ec);   // a fresh app may not have it yet
    stdfs::copy_file(archive, stdfs::path(t.services().paths().data) / "backups" / archive.filename(), ec);
    REQUIRE(!ec);
    auto pv = t.post("/api/dataops/restore/inspect", Json::object({{"name", archive.filename().string()}}).dump());
    REQUIRE(pv.status == 200);
    auto ap = t.post("/api/dataops/restore/apply", Json::object({{"confirm", "RESTORE"}, {"token", pv.json()["token"]}}).dump());
    CHECK_EQ(ap.status, 400);
    std::println("unupgradable: {}", ap.jstr("detail"));
    CHECK(ap.jstr("detail").starts_with("Refused: the backup's database could not be upgraded ("));
    CHECK(ap.jstr("detail").ends_with("Nothing was changed."));
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM kv WHERE k='marker'"), 1);
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM sqlite_master WHERE name='sessions' AND type='table'"), 1);
    CHECK_EQ(t.get("/api/settings").json()["theme"].str(), std::string("light"));
    CHECK(!t.get("/api/dataops/backups").json()["restart"]["required"].bool_or(true));
}

// "Delete my data" writes the act_audit row Python's Vault.delete_owner writes (fixture py_delete_audit.json).
TEST(delete_my_data_audit_row_matches_python) {
    const Json py = parse(read(kFix / "py_delete_audit.json"));
    REQUIRE(py["schema"].is_array() && py["rows"].is_array());
    TestApp t({.features = {&astrala_feature_dataops()}, .mode = "server", .principal = person("u2", app::Role::user),
               .scratch = scratch(), .name = "audit"});
    REQUIRE(t.ok());
    auto& d = t.services().db();
    for (const Json& sql : py["schema"].items()) REQUIRE(d.script(sql.str()).has_value());
    for (const Json& row : py["secrets"].items()) {
        REQUIRE(d.execute("INSERT INTO act_secrets (id, scope, owner, name, blob) VALUES (?, ?, ?, ?, x'00')",
                          {db::Value(row["id"].str()), db::Value(row["scope"].str()), db::Value(row["owner"].str()), db::Value(row["name"].str())})
                    .has_value());
    }
    const std::int64_t audit_log_before = count(d, "SELECT COUNT(*) FROM audit_log");
    auto ex = t.get("/api/dataops/me/export");   // Python: no audit row for an export
    CHECK_EQ(ex.status, 200);
    auto r = t.post("/api/dataops/me/delete", R"({"confirm": "DELETE"})");
    REQUIRE(r.status == 200);
    CHECK_EQ(r.json()["deleted"]["act_secrets"].int_or(-1), py["counts"]["act_secrets"].int_or(-2));
    auto rows = d.query("SELECT user_id, kind, target, detail FROM act_audit ORDER BY rowid");
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == py["rows"].items().size());
    for (std::size_t i = 0; i < rows->size(); ++i) {
        const Json& want = py["rows"][i];
        CHECK_EQ(std::string((*rows)[i].text_or("user_id", "")), want["user_id"].str());
        CHECK_EQ(std::string((*rows)[i].text_or("kind", "")), want["kind"].str());
        CHECK_EQ(std::string((*rows)[i].text_or("target", "")), want["target"].str());
        CHECK_EQ(std::string((*rows)[i].text_or("detail", "")), want["detail"].str());
    }
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM act_secrets WHERE owner='u2' AND scope='user'"), 0);
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM act_secrets WHERE owner='u1'"), 1);
    CHECK_EQ(count(d, "SELECT COUNT(*) FROM audit_log"), audit_log_before);
}

// Services::run_after_restore (Python's svc.presets.load() position): a listener runs exactly once after a restore that
// succeeded, never after a refused one, and a listener that throws or fails does not fail the restore.
TEST(after_restore_listeners_run_once_and_never_fail_the_restore) {
    TestApp t({.features = {&astrala_feature_dataops()}, .scratch = scratch(), .name = "after-restore"});
    REQUIRE(t.ok());
    int runs = 0, thrown = 0, failed = 0;
    t.services().add_after_restore("test.count", [&]() -> Status {
        ++runs;
        return {};
    });
    t.services().add_after_restore("test.throws", [&]() -> Status {
        ++thrown;
        throw std::runtime_error("listener failure");
    });
    t.services().add_after_restore("test.fails", [&]() -> Status {
        ++failed;
        return fail("test", "listener failed", 500);
    });
    const stdfs::path data = t.services().paths().data;
    auto restore = [&](const stdfs::path& archive) {
        std::error_code ec;
        stdfs::copy_file(archive, data / "backups" / archive.filename(), stdfs::copy_options::overwrite_existing, ec);
        auto pv = t.post("/api/dataops/restore/inspect", Json::object({{"name", archive.filename().string()}}).dump());
        if (pv.status != 200) return pv.status;
        return t.post("/api/dataops/restore/apply", Json::object({{"confirm", "RESTORE"}, {"token", pv.json()["token"]}}).dump()).status;
    };
    // refused before anything changes: no listener runs
    const stdfs::path bad = backup_of_modified_folder("after-restore-bad", [](db::Database& d) {
        (void)d.script("CREATE TABLE sessions_old AS SELECT id, user_id, title FROM sessions; DROP TABLE sessions;"
                       "CREATE VIEW sessions AS SELECT * FROM sessions_old; PRAGMA user_version=1;");
    });
    REQUIRE(!bad.empty());
    CHECK_EQ(restore(bad), 400);
    CHECK_EQ(runs, 0);
    CHECK_EQ(thrown, 0);
    // a missing confirmation: refused, no listener
    CHECK_EQ(t.post("/api/dataops/restore/apply", R"({"confirm": "no"})").status, 400);
    CHECK_EQ(runs, 0);
    // a successful restore: each listener once; the failing ones do not fail it
    REQUIRE(restore(kFix / "py_plain.zip") == 200);
    CHECK_EQ(runs, 1);
    CHECK_EQ(thrown, 1);
    CHECK_EQ(failed, 1);
    CHECK(t.get("/api/dataops/backups").json()["restart"]["required"].bool_or(false));
}
