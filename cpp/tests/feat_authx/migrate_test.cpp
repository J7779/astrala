// Imports: the Llama app import (astrala/migrate.py) and the Orrery 2.x -> Astrala upgrade (astrala/datamigrate.py),
// each compared with goldens the Python code made once on identical inputs (tests/unit/test_migration.py port;
// fixtures/, see docs/status/cleanup2.md).
#include <filesystem>
#include <format>
#include <chrono>
#include <random>
#include <regex>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/db/database.hpp"
#include "harness.hpp"
#include "migrate.hpp"
#if ASTRALA_AX_HAVE_LOCALMODELS
#include "astrala/feat_localmodels/presets.hpp"
#endif
#include "test.hpp"

using namespace axtest;
using astrala::Json;
namespace ax = astrala::feat_authx;
namespace stdfs = std::filesystem;

namespace {

void put(const std::string& path, std::string_view text) {
    std::error_code ec;
    stdfs::create_directories(stdfs::path(path).parent_path(), ec);
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
}

std::string get(const std::string& path) { return astrala::fs::read_file(path, 1 << 24).value_or("<missing>"); }

#if ASTRALA_AX_HAVE_LOCALMODELS
// The sink the server builds: the local-models package's Presets over data/models.ini.
ax::llama::PresetSink sink_for(const std::shared_ptr<astrala::feat_localmodels::Presets>& presets) {
    ax::llama::PresetSink sink;
    sink.has = [presets](std::string_view s) { return presets->has(s); };
    sink.ensure = [presets](std::string_view s, const astrala::ini::Pairs& v, std::string_view c) { return presets->ensure(s, v, c); };
    sink.update = [presets](std::string_view s, const astrala::ini::Pairs& v) {
        Json patch = Json::object();
        for (const auto& [k, val] : v) patch.set(k, Json(val));
        return presets->update(s, patch);
    };
    return sink;
}
#endif

// A home folder with both ini files and LoRA files under the old roots; `self` replaces "{H}".
void llama_home(const std::string& home) {
    auto sub = [&](std::string t) {
        for (auto p = t.find("{H}"); p != std::string::npos; p = t.find("{H}")) t.replace(p, 3, home);
        return t;
    };
    put(home + "/Library/Application Support/Llama/models.ini",
        sub("; the app's file\n[*]\nctx-size = 4096\n\n[org/a:Q4]\nmodel = /nowhere/a.gguf\ntemp = 0.7\n"
            "lora = {H}/.config/llama/lora/style.gguf\n# comment\n[org/b]\nhf-repo = org/b\nlora-scaled = {H}/.llama-app/x.gguf:0.5,/tmp/missing-lora.gguf:1\n"));
    put(home + "/.config/llama/models.user.ini",
        sub("[org/a:Q4]\ntemp = 0.2\nctx-size = 8192\n[org/c]\nmodel = {H}/Library/Application Support/Llama/c.gguf\n"
            "control-vector = ~/.config/llama/lora/cv.gguf\n"));
    put(home + "/.config/llama/lora/style.gguf", "STYLE");
    put(home + "/.config/llama/lora/cv.gguf", "CV");
    put(home + "/.llama-app/x.gguf", "XX");
}

}   // namespace

TEST(llama_read_ini_and_old_roots) {
    auto s = ax::llama::read_ini_text("x = before-section\n[a]\nk = v\n ; c\n[ b ]\nk=1\n[a]\nk = w\nj = 2\r\n");
    REQUIRE(s.size() == 2);
    CHECK_EQ(s[0].first, std::string("a"));
    CHECK_EQ(s[1].first, std::string("b"));
    CHECK_EQ(ax::llama::old_roots("/h").size(), std::size_t{4});
    CHECK(ax::llama::under_old_root("/h/.config/llama/x", "/h"));
    CHECK(ax::llama::under_old_root("/Applications/Llama.app", "/h"));
    CHECK(!ax::llama::under_old_root("/h/.config/llamas/x", "/h"));
    CHECK(!ax::llama::available("/nonexistent-home"));
}

#if ASTRALA_AX_HAVE_LOCALMODELS
TEST(llama_import_matches_python) {
    // Goldens: fixtures/llama_python/ = astrala/migrate.py run three times on the same home (2026-12-10; folder
    // names replaced by {BASE}, the import date by {DATE}): run1 on an existing presets file, run2 again, run3 on a
    // fresh data folder.
    const std::string base = scratch("llama");
    llama_home(base + "/cpp/home");
    put(base + "/cpp/data/models.ini", "; mine\n[org/a:Q4]\ntemp = 1.0\nmine = yes\n");
    const std::string ch = base + "/cpp/home", cd = base + "/cpp/data";
    auto golden = [](const char* name) { return get(fixtures() + "/llama_python/" + name); };
    auto golden_json = [&](const char* name) { return Json::parse(golden(name)).value_or(Json()).dump(); };
    auto norm = [&](std::string t) {
        const std::string from = base + "/cpp/";
        for (auto p = t.find(from); p != std::string::npos; p = t.find(from)) t.replace(p, from.size(), "{BASE}/");
        static const std::regex date("on [0-9]{4}-[0-9]{2}-[0-9]{2} \\(");
        return std::regex_replace(t, date, "on {DATE} (");
    };
    CHECK(ax::llama::available(ch));
    auto presets = std::make_shared<astrala::feat_localmodels::Presets>(cd + "/models.ini");
    const auto sink = sink_for(presets);
    auto dry = ax::llama::run({ch, cd + "/lora"}, sink, true);
    REQUIRE(dry.has_value());
    CHECK(!stdfs::exists(cd + "/lora"));
    auto mine = ax::llama::run({ch, cd + "/lora"}, sink);
    REQUIRE(mine.has_value());
    // same result as Python once the folder names are made equal
    CHECK_EQ(norm(mine->dump()), golden_json("run1.json"));
    CHECK_EQ(norm(get(cd + "/models.ini")), golden("run1.ini"));
    CHECK_EQ(get(cd + "/lora/style.gguf"), std::string("STYLE"));
    CHECK_EQ(get(cd + "/lora/x.gguf"), std::string("XX"));
    CHECK_EQ(get(cd + "/lora/cv.gguf"), std::string("CV"));
    // the old app's files are never changed
    CHECK(get(ch + "/.config/llama/models.user.ini").find("temp = 0.2") != std::string::npos);
    // running again changes nothing more (same file as Python's)
    auto again = ax::llama::run({ch, cd + "/lora"}, sink);
    REQUIRE(again.has_value());
    CHECK_EQ(norm(get(cd + "/models.ini")), golden("run2.ini"));
    CHECK_EQ(norm(again->dump()), golden_json("run2.json"));
    // a fresh data folder (no models.ini yet): Presets' own header, byte-equal too
    std::filesystem::remove(cd + "/models.ini");
    auto fresh = std::make_shared<astrala::feat_localmodels::Presets>(cd + "/models.ini");
    REQUIRE(ax::llama::run({ch, cd + "/lora"}, sink_for(fresh)).has_value());
    CHECK_EQ(norm(get(cd + "/models.ini")), golden("run3.ini"));
}
#endif

TEST(llama_without_a_presets_store_cannot_run) {
    const std::string base = scratch("llama-nostore");
    llama_home(base + "/home");
    auto r = ax::llama::run({base + "/home", base + "/data/lora"}, ax::llama::PresetSink{});
    REQUIRE(!r.has_value());
    CHECK_EQ(r.error().code, std::string("unavailable"));
    CHECK(!stdfs::exists(base + "/data"));
}

TEST(orrery_upgrade_then_python_opens_it) {
    // fixtures/orrery_legacy: the Orrery 2.x folder of tests/unit/test_migration.py, written once by Python.
    const std::string base = scratch("orrery");
    const std::string d = base + "/data";
    install_fixture("orrery_legacy", d);
    CHECK(ax::orrery::needs_migration(d));
    auto out = ax::orrery::run(d);
    REQUIRE(out.has_value());
    CHECK((*out)["migrated"].bool_or(false));
    CHECK(!(*out)["backup"].is_null());
    CHECK(!stdfs::exists(d + "/orrery.db") && stdfs::exists(d + "/astrala.db"));
    const std::string ini = get(d + "/models.ini");
    CHECK(ini.find("astrala-system-prompt = Be brief.") != std::string::npos);
    CHECK(ini.find("  astrala-context = 4096") != std::string::npos);
    CHECK(ini.find("orrery-") == std::string::npos);
    CHECK(ini.find("Astrala presets") != std::string::npos && ini.find("ctx-size = 8192") != std::string::npos);
    auto cfg = Json::parse(get(d + "/config.json")).value_or(Json());
    CHECK_EQ(cfg["settings"]["accent"].str(), std::string("aurora"));
    CHECK_EQ(cfg["settings"]["theme"].str(), std::string("dark"));
    CHECK_EQ(cfg["settings"]["name"].str(), std::string("Zo\xc3\xab"));
    CHECK_EQ(cfg["migrations"][0]["from"].str(), std::string("orrery-2"));
    // what Python's 3.0 code checked on opening the result: rows intact, owned by the local account; the backup
    // holds the originals
    auto checks = upgraded_folder_checks(d);
    for (const char* k : {"user_version_ok", "chat_ok", "replies_ok", "kb_ok", "backup_names_ok", "backup_db_ok"}) {
        if (!checks[k].bool_or(false)) std::fputs(std::format("  check {} failed: {}\n", k, checks.dump()).c_str(), stderr);
        CHECK(checks[k].bool_or(false));
    }
    // second run: nothing to do, no second backup
    auto twice = ax::orrery::run(d);
    REQUIRE(twice.has_value());
    CHECK_EQ(twice->dump(), std::string(R"({"migrated":false,"backup":null,"steps":[]})"));
    std::size_t backups = 0;
    for ([[maybe_unused]] const auto& e : stdfs::directory_iterator(d + "/backups")) ++backups;
    CHECK_EQ(backups, std::size_t{1});
}

TEST(orrery_same_files_as_python) {
    // fixtures/orrery_python: astrala/datamigrate.py's result on the same legacy folder (2026-12-10): its steps,
    // models.ini, config.json and the renamed database.
    const std::string base = scratch("orrery2");
    install_fixture("orrery_legacy", base + "/cpp");
    auto mine = ax::orrery::run(base + "/cpp");
    REQUIRE(mine.has_value());
    const std::string py = fixtures() + "/orrery_python";
    auto theirs = Json::parse(get(py + "/result.json")).value_or(Json());
    CHECK((*mine)["migrated"].bool_or(false) && theirs["migrated"].bool_or(false));
    CHECK_EQ((*mine)["steps"].dump(), theirs["steps"].dump());
    CHECK_EQ(get(base + "/cpp/models.ini"), get(py + "/models.ini"));
    // config.json: same document apart from the migration time stamp
    auto a = Json::parse(get(base + "/cpp/config.json")).value_or(Json());
    auto b = Json::parse(get(py + "/config.json")).value_or(Json());
    CHECK_EQ(a["settings"].dump(), b["settings"].dump());
    CHECK_EQ(a["migrations"][0]["from"].dump(), b["migrations"][0]["from"].dump());
    CHECK_EQ(a["migrations"][0]["steps"].dump(), b["migrations"][0]["steps"].dump());
    CHECK(get(base + "/cpp/astrala.db") == get(py + "/astrala.db"));   // renamed, not rewritten
    // C++ also reads what Python migrated (idempotent: nothing left to do)
    install_fixture("orrery_python", base + "/py");
    std::filesystem::remove(base + "/py/result.json");
    install_fixture("orrery_legacy/agents", base + "/py/agents");
    auto after = ax::orrery::run(base + "/py");
    REQUIRE(after.has_value());
    CHECK(!(*after)["migrated"].bool_or(true));
}

TEST(orrery_fresh_and_ini_only) {
    const std::string base = scratch("fresh");
    CHECK_EQ(ax::orrery::run(base).value_or(Json()).dump(), std::string(R"({"migrated":false,"backup":null,"steps":[]})"));
    CHECK(!ax::orrery::run(base + "/missing").value_or(Json())["migrated"].bool_or(true));
    CHECK(!stdfs::exists(base + "/backups"));
    put(base + "/models.ini", "[x]\norrery-context = 1\n");
    auto out = ax::orrery::run(base);
    REQUIRE(out.has_value());
    CHECK((*out)["migrated"].bool_or(false));
    CHECK(get(base + "/models.ini").find("astrala-context = 1") != std::string::npos);
}

TEST(migrate_routes_are_admin_only_and_report_missing) {
    App app;
    (void)app.make_user("admin@example.com", "admin");
    (void)app.make_user("bob@example.com", "builder");
    Browser bob(app);
    REQUIRE(bob.sign_in("bob@example.com"));
    CHECK_EQ(bob.get("/api/migrate/llama").status, 403);
    CHECK_EQ(bob.post_json("/api/migrate/llama", Json::object()).status, 403);
    Browser admin(app);
    REQUIRE(admin.sign_in("admin@example.com"));
    // HOME is the test's scratch home (main.cpp): no Llama app there
    auto r = admin.get("/api/migrate/llama");
    CHECK_EQ(r.status, 200);
    CHECK(!r.json()["available"].bool_or(true));
    auto p = admin.post_json("/api/migrate/llama", Json::object());
    CHECK_EQ(p.status, 404);
    CHECK_EQ(p.body, std::string(R"({"detail":"No Llama app configuration was found on this Mac."})"));   // server.py's 404 handler
}

#if ASTRALA_AX_HAVE_LOCALMODELS
TEST(migrate_route_and_startup_import) {
    const char* h = std::getenv("HOME");
    REQUIRE(h != nullptr);
    const std::string home = h;
    REQUIRE(home.find("/.test-data/") != std::string::npos);   // main.cpp's scratch home, never the real one
    llama_home(home);
    {
        App app({.models = true});   // the startup hook imports once and records the date
        REQUIRE(app.ok());
        (void)app.make_user("admin@example.com", "admin");
        Browser admin(app);
        REQUIRE(admin.sign_in("admin@example.com"));
        auto st = admin.get("/api/migrate/llama").json();
        CHECK(st["available"].bool_or(false));
        CHECK(st["imported"].is_string());
        CHECK(st["last"]["added"].size() >= 3);
        CHECK(stdfs::exists(app.services().paths().lora + "/style.gguf"));
        const std::string presets = get(app.services().paths().presets_path);
        CHECK(presets.find("[org/c]") != std::string::npos);
        auto run = admin.post_json("/api/migrate/llama", Json::object());
        CHECK_EQ(run.status, 200);
        auto body = run.json();
        CHECK(body["added"].size() == 0 && body["updated"].size() >= 3 && body["unresolved"].is_array() && body["copied"].is_array());
        CHECK(body.find("sections") == nullptr);
    }
    std::error_code ec;
    stdfs::remove_all(home + "/Library", ec);
    stdfs::remove_all(home + "/.config", ec);
    stdfs::remove_all(home + "/.llama-app", ec);
}
#endif

TEST(migrate_route_without_presets_store) {
    // No local-models package (no Presets): Python's migrate.run would raise -> unhandled 500; the startup import
    // records the error and no date; nothing is written.
    const std::string home = std::getenv("HOME");
    REQUIRE(home.find("/.test-data/") != std::string::npos);
    llama_home(home);
    {
        App app;
        REQUIRE(app.ok());
        (void)app.make_user("admin@example.com", "admin");
        Browser admin(app);
        REQUIRE(admin.sign_in("admin@example.com"));
        auto st = admin.get("/api/migrate/llama").json();
        CHECK(st["available"].bool_or(false));
        CHECK(st["imported"].is_null());
        CHECK(st["last"]["error"].is_string());
        auto r = admin.post_json("/api/migrate/llama", Json::object());
        CHECK_EQ(r.status, 500);
        CHECK_EQ(r.body, std::string("Internal Server Error"));   // Starlette's ServerErrorMiddleware
        CHECK(r.header("content-type").starts_with("text/plain"));
        CHECK(!stdfs::exists(app.services().paths().presets_path));
        CHECK(!stdfs::exists(app.services().paths().lora + "/style.gguf"));
    }
    std::error_code ec;
    stdfs::remove_all(home + "/Library", ec);
    stdfs::remove_all(home + "/.config", ec);
    stdfs::remove_all(home + "/.llama-app", ec);
}

// ------------------------------------------------------------------------------------------------ sign-in data, both ways
namespace {
std::string sha256_hex(std::string_view s) {
    return astrala::crypto::codec::hex_encode(astrala::crypto::sha256(astrala::crypto::as_bytes(s)));
}
}   // namespace

TEST(python_made_sign_in_data_works_here) {
    // fixtures/signin_python: astrala.db after the Python reference (removed py_authx.py `make`, 2026-12-10) signed
    // alice in through its OIDC client at the fake provider (same issuer, port 18550), made an admin, an invitation
    // for py-invitee@example.com (builder) and an API key "from python"; facts.json holds the raw values.
    REQUIRE(Idp::get().ok());
    Idp::get().knobs(Json::object());
    const Json auth = auth_with(mock_provider());
    const std::string folder = scratch("py2cpp");
    install_fixture("signin_python", folder + "/data");
    const auto facts = Json::parse(get(folder + "/data/facts.json")).value_or(Json());
    REQUIRE(facts.is_object());
    std::filesystem::remove(folder + "/data/facts.json");
    {   // the golden's invitation (72 hours) is moved to the present, keeping its lifetime
        auto db = astrala::db::Database::open(folder + "/data/astrala.db");
        REQUIRE(db.has_value());
        const double now = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::system_clock::now().time_since_epoch()).count()) / 1000.0;
        const std::vector<astrala::db::Value> args{astrala::db::Value(now)};
        REQUIRE(db->execute("UPDATE invitations SET expires = expires - created + ?1, created = ?1", args).has_value());
    }
    App app({.auth = auth, .folder = folder});
    REQUIRE(app.ok());
    // the Python-linked identity signs in as the same account here
    Browser b(app);
    CHECK_EQ(sso(b).header("location"), std::string("/"));
    CHECK_EQ(b.get("/api/me").jstr("id"), facts["user_id"].str());
    // the key Python issued is valid here and listed for its owner
    auto p = app.core().principal_for_headers("Bearer " + facts["key"].str(), std::nullopt, std::nullopt, false);
    CHECK(p.has_value() && p->has_value() && (*p)->id == facts["user_id"].str());
    auto keys = b.get("/api/me/keys").json()["keys"];
    CHECK_EQ(keys.size(), std::size_t{1});
    CHECK_EQ(keys[0]["id"].str(), facts["key_id"].str());
    CHECK_EQ(keys[0]["name"].str(), std::string("from python"));
    // the invitation Python made is accepted here with its role
    Browser guest(app);
    const std::string path = "/auth/invite/" + facts["invite"].str();
    auto page = guest.get(path);
    CHECK_EQ(page.status, 200);
    auto done = guest.post_json(path, Json::object({{"name", Json("Invitee")}, {"password", Json(std::string(kPw))}}));
    CHECK_EQ(done.status, 200);
    CHECK_EQ(done.json()["user"]["role"].str(), std::string("builder"));
    CHECK_EQ(done.json()["user"]["email"].str(), std::string("py-invitee@example.com"));
}

TEST(sign_in_data_made_here_works_in_python) {
    // The rows C++ writes are stored as the Python reference stores them (compared with the Python-made golden
    // fixtures/signin_python): identity (provider, subject, email), API key (sha256 hex of the key, 9-character
    // prefix, no expiry), invitation (sha256 hex of the token, 72 hours); signing in again is the same account
    // and the account lists provider "mock" (what py_authx.py `check` asserted).
    Idp::get().knobs(Json::object());
    const Json auth = auth_with(mock_provider());
    const std::string folder = scratch("cpp2py");
    std::string user_id, key, key_id, invite;
    {
        App app({.auth = auth, .folder = folder});
        REQUIRE(app.ok());
        Browser b(app);
        CHECK_EQ(sso(b).header("location"), std::string("/"));
        user_id = b.get("/api/me").jstr("id");
        b.csrf = b.get("/api/me").jstr("csrf");
        auto made = b.post_json("/api/me/keys", Json::object({{"name", Json("from c++")}}));
        CHECK_EQ(made.status, 201);
        auto k = made.json();
        key = k["key"].str();
        key_id = k["id"].str();
        (void)app.make_user("admin@example.com", "admin");
        Browser admin(app);
        REQUIRE(admin.sign_in("admin@example.com"));
        invite = admin.post_json("/api/admin/invitations", Json::object({{"email", Json("cpp-invitee@example.com")}, {"role", Json("builder")}}))
                     .jstr("token");
    }
    const std::string golden_dir = scratch("cpp2py-golden");
    install_fixture("signin_python", golden_dir);
    auto py = astrala::db::Database::open(golden_dir + "/astrala.db");
    auto db = astrala::db::Database::open(folder + "/data/astrala.db");
    REQUIRE(py.has_value() && db.has_value());
    auto row = [](astrala::db::Database& d, std::string_view sql) { return d.one(sql).value_or(std::nullopt); };
    // identity
    auto pid = row(*py, "SELECT provider, subject, email FROM identities");
    auto cid = row(*db, "SELECT provider, subject, email, user_id FROM identities");
    REQUIRE(pid && cid);
    for (const char* c : {"provider", "subject", "email"}) CHECK_EQ(std::string(cid->text_or(c, "-")), std::string(pid->text_or(c, "?")));
    CHECK_EQ(std::string(cid->text_or("user_id", "")), user_id);
    // API key
    auto pkey = row(*py, "SELECT prefix, expires IS NULL AS no_expiry, length(key_hash) AS n FROM api_keys");
    const std::vector<astrala::db::Value> kargs{astrala::db::Value(sha256_hex(key))};
    auto ckey = db->one("SELECT id, user_id, prefix, expires IS NULL AS no_expiry, length(key_hash) AS n FROM api_keys WHERE key_hash=?", kargs)
                    .value_or(std::nullopt);
    REQUIRE(pkey && ckey);
    CHECK_EQ(std::string(ckey->text_or("id", "")), key_id);
    CHECK_EQ(std::string(ckey->text_or("user_id", "")), user_id);
    CHECK_EQ(std::string(ckey->text_or("prefix", "")), key.substr(0, pkey->text_or("prefix", "").size()));
    CHECK_EQ(ckey->int_or("no_expiry", -1), pkey->int_or("no_expiry", -2));
    CHECK_EQ(ckey->int_or("n", -1), pkey->int_or("n", -2));
    CHECK_EQ(db->one("SELECT COUNT(*) n FROM api_keys").value_or(std::nullopt)->int_or("n", -1), 1);
    // invitation
    auto pinv = row(*py, "SELECT role, round(expires - created) AS ttl, used_at IS NULL AS unused FROM invitations");
    const std::vector<astrala::db::Value> iargs{astrala::db::Value(sha256_hex(invite))};
    auto cinv = db->one("SELECT email, role, round(expires - created) AS ttl, used_at IS NULL AS unused FROM invitations WHERE token_hash=?", iargs)
                    .value_or(std::nullopt);
    REQUIRE(pinv && cinv);
    CHECK_EQ(std::string(cinv->text_or("email", "")), std::string("cpp-invitee@example.com"));
    CHECK_EQ(std::string(cinv->text_or("role", "")), std::string(pinv->text_or("role", "?")));
    CHECK_EQ(cinv->int_or("unused", -1), pinv->int_or("unused", -2));
    auto ttl = [](const astrala::db::Row& r) { return r.get_double("ttl").value_or(-1); };
    CHECK_EQ(ttl(*cinv), ttl(*pinv));
    // signing in again is the same account, linked to provider "mock"
    App again({.auth = auth, .folder = folder});
    REQUIRE(again.ok());
    Browser b(again);
    CHECK_EQ(sso(b).header("location"), std::string("/"));
    auto me = b.get("/api/me").json();
    CHECK_EQ(me["id"].str(), user_id);
    auto user = again.core().users().get(user_id);   // Python: svc.users.get(user_id)["providers"]
    REQUIRE(user.has_value());
    CHECK_EQ((*user)["providers"].dump(), std::string(R"(["mock"])"));
}

// ------------------------------------------------------------------------------------------------ hostile import inputs
namespace {
std::string flip(std::string s, std::mt19937& rng) {
    const int ops = 1 + static_cast<int>(rng() % 3);
    for (int i = 0; i < ops; ++i) {
        const std::size_t at = s.empty() ? 0 : rng() % (s.size() + 1);
        switch (rng() % 5) {
            case 0:
                if (at < s.size()) s[at] = static_cast<char>(s[at] ^ (1 << (rng() % 8)));
                break;
            case 1: s.insert(at, 1, "\n\r[]=;# \t\x00\xff-orrery"[rng() % 18]); break;
            case 2:
                if (at < s.size()) s.erase(at, 1 + rng() % std::min<std::size_t>(6, s.size() - at));
                break;
            case 3: s.insert(at, rng() % 2 ? "orrery-" : "\n  orrery-x = 1\n"); break;
            default: s.resize(at); break;
        }
    }
    return s;
}
}   // namespace

TEST(hostile_ini_text_truncated_and_mutated) {
    const std::string sample = "; c\n[*]\nfit-target = 1024\n\n[org/m:Q4]\nmodel = /x.gguf\norrery-system-prompt = Be brief.\n"
                               "  orrery-context = 4096\nctx-size = 8192\n[a b]\nk=v=w\n";
    for (std::size_t n = 0; n <= sample.size(); ++n) (void)ax::llama::read_ini_text(std::string_view(sample).substr(0, n));
    std::mt19937 rng(0x5EED19);
    for (int i = 0; i < 3000; ++i) (void)ax::llama::read_ini_text(flip(sample, rng));
    std::string deep(200000, '[');
    CHECK(ax::llama::read_ini_text(deep).empty());
    CHECK(ax::llama::read_ini_text(std::string("[a]\nk = \xff\xfe\x00 v\n", 12)).size() == 1);
}

TEST(hostile_orrery_inputs_match_python) {
    // Mutated models.ini and config.json in many small folders (fixed seed); C++ upgrades each. The resulting
    // models.ini files must equal what astrala/datamigrate.py left in the same folders (golden
    // fixtures/orrery_fuzz_python.json, made once on 2026-12-10: "text", or "hex" for bytes that are not UTF-8), and
    // nothing may crash.
    const std::string base = scratch("orrery-fuzz");
    const std::string ini = "; Orrery presets. Keys starting with `orrery-` are Orrery's own.\n[*]\nfit-target = 1024\n\n"
                            "[org/m:Q4]\nmodel = /x.gguf\norrery-system-prompt = Be brief.\n  orrery-context = 4096\nctx-size = 8192\n";
    const std::string cfg = R"({"settings": {"accent": "orbit", "theme": "dark"}, "x": [1, 2.5, "é"]})";
    std::mt19937 rng(0x5EED20);
    constexpr int kFolders = 400;
    for (int i = 0; i < kFolders; ++i) {
        const std::string m = flip(ini, rng);
        const std::string c = i % 3 == 0 ? flip(cfg, rng) : cfg;
        const std::string d = std::format("{}/cpp/f{:03d}", base, i);
        put(d + "/models.ini", m);
        put(d + "/config.json", c);
    }
    int cpp_ok = 0;
    for (int i = 0; i < kFolders; ++i) {
        auto r = ax::orrery::run(std::format("{}/cpp/f{:03d}", base, i));
        cpp_ok += r.has_value() ? 1 : 0;
    }
    const auto golden = Json::parse(get(fixtures() + "/orrery_fuzz_python.json")).value_or(Json());
    CHECK_EQ(golden.size(), static_cast<std::size_t>(kFolders));
    int same = 0;
    for (int i = 0; i < kFolders; ++i) {
        const std::string name = std::format("f{:03d}", i);
        const Json& g = golden[name];
        std::string want = g["text"].str();
        if (g["hex"].is_string()) want = astrala::crypto::to_string(astrala::crypto::codec::hex_decode(g["hex"].str()).value_or(astrala::crypto::Bytes{}));
        const std::string a = get(std::format("{}/cpp/{}/models.ini", base, name));
        if (g.is_object() && a == want) {
            ++same;
        } else {
            std::fputs(std::format("  {} differs from Python's result\n", name).c_str(), stderr);
        }
    }
    CHECK_EQ(same, kFolders);
    CHECK(cpp_ok > 0);
}
