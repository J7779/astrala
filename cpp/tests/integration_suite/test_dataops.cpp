// Port of tests/integration/test_dataops.py: dataops on real servers (scratch data only): backup -> wipe -> restore on
// a fresh data folder -> data back and the server works; scheduled backup rotation with a shortened interval;
// per-user export holds only that user's data; role checks and session invalidation in server mode.
#include "i2_common.hpp"

using namespace i2;

namespace {

std::string chat(Api& api, const std::string& title, const std::string& text) {
    const auto cid = new_id("c");
    auto r = api.r("PUT", "/api/chats/" + cid,
                   obj({{"id", cid}, {"title", title}, {"messages", arr({obj({{"role", "user"}, {"content", text}})})}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    return cid;
}

Json wait_job(Api& api) {
    auto j = wait_for(
        [&]() -> std::optional<Json> {
            Json v = api.r("GET", "/api/dataops/job").json();
            const auto st = v["state"].str();
            if (st == "done" || st == "error") return v;
            return std::nullopt;
        },
        60);
    ASSERT_MSG(j && (*j)["state"] == Json("done"), j ? j->dump() : std::string("None"));
    return (*j)["result"];
}

// class Local(Client): r() = http.request(method, path, json=body) — the same as helpers.Api on a plain client.
Api local(const Server& server) { return Api(Http(server.base())); }

bool in(const std::string& hay, std::string_view needle) { return hay.find(needle) != std::string::npos; }

}   // namespace

TEST(test_backup_wipe_restore_local) {
    const auto data = make_data("dataops-int-a", {.lfm = false});
    std::string cid, aid, blob;
    {
        Server srv(data);
        srv.start();
        auto api = local(srv);
        cid = chat(api, "Restore me", "remember the blue whale");
        auto r = api.r("POST", "/api/agents", J(R"({"name": "Backup Agent", "instructions": "be kind"})"));
        ASSERT_MSG(r.status_code == 200, r.text);
        aid = r.json()["id"].str();
        r = api.r("POST", "/api/dataops/backups", J(R"({"include": {"knowledge": true, "uploads": true, "images": true, "lora": true}})"));
        ASSERT_MSG(r.status_code == 200, r.text);
        const Json b = wait_job(api);
        const Json listed = api.r("GET", "/api/dataops/backups").json();
        bool found = false;
        for (const auto& x : listed["backups"].items())
            if (x["name"] == b["name"] && x["size"].int_or(0) > 0) found = true;
        REQUIRE(found);
        blob = api.r("GET", "/api/dataops/backups/" + b["name"].str()).text;
        REQUIRE(blob.substr(0, 2) == "PK" && has(ZipReader(blob).namelist(), "manifest.json"));
        REQUIRE(api.r("GET", "/api/dataops/backups/..%2Fconfig.json").status_code == 404);
    }

    // wipe: a brand-new scratch data folder, then restore into it through the API
    const auto fresh = make_data("dataops-int-a2", {.lfm = false});
    {
        Server srv(fresh);
        srv.start();
        auto api = local(srv);
        const int st = api.r("GET", "/api/chats/" + cid).status_code;
        REQUIRE(st == 404 || st == 200);
        const Json sess = api.r("GET", "/api/sessions").json();
        for (const auto& s : sess["sessions"].items()) REQUIRE(s["id"].str() != cid);
        auto bad = api.r("POST", "/api/dataops/restore/upload", std::nullopt, {.content = "not a backup at all"});
        REQUIRE(bad.status_code == 400);
        auto up = api.r("POST", "/api/dataops/restore/upload", std::nullopt,
                        {.content = blob, .headers = {{"Content-Type", "application/octet-stream"}}});
        ASSERT_MSG(up.status_code == 200, up.text);
        auto pvr = api.r("POST", "/api/dataops/restore/inspect", obj({{"name", up.json()["name"]}}));
        ASSERT_MSG(pvr.status_code == 200, pvr.text);
        const Json pv = pvr.json();
        const Json* sessions = nullptr;
        for (const auto& t : pv["tables"].items())
            if (t["table"].str() == "sessions") { sessions = &t; break; }
        REQUIRE(sessions && (*sessions)["backup"].int_or(0) >= 1);
        REQUIRE(api.r("POST", "/api/dataops/restore/apply", obj({{"token", pv["token"]}})).status_code == 400);   // no confirmation
        auto ok = api.r("POST", "/api/dataops/restore/apply", obj({{"token", pv["token"]}, {"confirm", "RESTORE"}}));
        ASSERT_MSG(ok.status_code == 200, ok.text);
        const Json rep = ok.json();
        REQUIRE(rep["restart_required"].truthy() && starts_with(rep["safety_backup"].str(), "astrala-safety-"));
        auto got = api.r("GET", "/api/chats/" + cid);
        REQUIRE(got.status_code == 200 && in(dumps(got.json()), "blue whale"));
        REQUIRE(api.r("GET", "/api/agents/" + aid).status_code == 200);
        REQUIRE(api.r("GET", "/api/status").status_code == 200);
        std::set<std::string> kinds;
        const Json bl = api.r("GET", "/api/dataops/backups").json();
        for (const auto& x : bl["backups"].items()) kinds.insert(x["kind"].str());
        REQUIRE(kinds.contains("safety") && kinds.contains("uploaded"));
    }
    // and after the restart the server comes up on the restored folder
    {
        Server srv(fresh);
        srv.start();
        auto api = local(srv);
        REQUIRE(in(dumps(api.r("GET", "/api/chats/" + cid).json()), "blue whale"));
    }
    std::error_code ec;
    stdfs::remove_all(data, ec);
    stdfs::remove_all(fresh, ec);
}

TEST(test_encrypted_backup_and_secret_confirmation_over_api) {
    const auto data = make_data("dataops-int-enc", {.lfm = false});
    {
        Server srv(data);
        srv.start();
        auto api = local(srv);
        auto r = api.r("POST", "/api/dataops/backups", J(R"({"include_secrets": true})"));
        REQUIRE(r.status_code == 400 && in(r.text, "second confirmation"));
        REQUIRE(api.r("POST", "/api/dataops/backups", J(R"({"password": "short"})")).status_code == 400);
        REQUIRE(api.r("POST", "/api/dataops/backups", J(R"({"include_secrets": true, "password": "long enough pw"})")).status_code == 200);
        const Json b = wait_job(api);
        REQUIRE(b["encrypted"].truthy() && ends_with(b["name"].str(), ".zip.enc"));
        auto wrong = api.r("POST", "/api/dataops/restore/inspect", obj({{"name", b["name"]}, {"password", "nope nope"}}));
        REQUIRE(wrong.status_code == 400 && icontains(wrong.text, "password"));
        auto right = api.r("POST", "/api/dataops/restore/inspect", obj({{"name", b["name"]}, {"password", "long enough pw"}}));
        REQUIRE(right.status_code == 200 && right.json()["backup"]["secrets"] == Json(true));
        (void)api.r("POST", "/api/dataops/restore/cancel");
        REQUIRE(api.r("DELETE", "/api/dataops/backups/" + b["name"].str()).status_code == 200);
    }
    std::error_code ec;
    stdfs::remove_all(data, ec);
}

TEST(test_scheduled_backup_rotation) {
    const auto data = make_data("dataops-int-sched", {.lfm = false});
    {
        Server srv(data, {.env = {{"ASTRALA_PURGE_INTERVAL", "1"}, {"ASTRALA_DATAOPS_INTERVAL", "1"}}});
        srv.start();
        auto api = local(srv);
        REQUIRE(api.r("PUT", "/api/dataops/schedule", J(R"({"frequency": "hourly"})")).status_code == 400);
        REQUIRE(api.r("PUT", "/api/dataops/schedule", J(R"({"frequency": "daily", "keep": 0})")).status_code == 400);
        auto r = api.r("PUT", "/api/dataops/schedule", J(R"({"frequency": "daily", "keep": 2, "knowledge": false, "uploads": false})"));
        REQUIRE(r.status_code == 200 && r.json()["keep"] == Json(2));
        auto st = wait_for(
            [&]() -> std::optional<Json> {
                Json v = api.r("GET", "/api/dataops/backups").json();
                if (v["schedule_state"]["rotated"].int_or(0) >= 1) return v;
                return std::nullopt;
            },
            40, 0.5);
        ASSERT_MSG(st.has_value(), api.r("GET", "/api/dataops/backups").text);
        REQUIRE((*st)["schedule_state"]["last_error"].is_null());
        std::size_t sched = 0;
        for (const auto& b : (*st)["backups"].items())
            if (b["kind"].str() == "scheduled") ++sched;
        REQUIRE(1 <= sched && sched <= 2);
        (void)api.r("PUT", "/api/dataops/schedule", J(R"({"frequency": "off", "keep": 2})"));
    }
    std::error_code ec;
    stdfs::remove_all(data, ec);
}

namespace {
ServerMode& sm() {
    return fixture<ServerMode>("sm", [] {
        auto s = std::make_shared<ServerMode>("dataops-srv");
        s->start();
        return s;
    });
}
}   // namespace

TEST(test_server_mode_roles_export_and_delete) {
    auto& s = sm();
    auto& a = *s.user_a;
    auto& b = *s.user_b;
    const auto ca = chat(a, "A's chat", "alpha secret plans password=hunter22xx");
    const auto cb = chat(b, "B's chat", "bravo private notes");
    // non-admins are refused on every admin route; anonymous on everything
    const std::vector<std::pair<std::string, std::string>> routes{
        {"GET", "/api/dataops/backups"}, {"POST", "/api/dataops/backups"}, {"GET", "/api/dataops/job"},
        {"PUT", "/api/dataops/schedule"}, {"POST", "/api/dataops/restore/upload"},
        {"POST", "/api/dataops/restore/inspect"}, {"POST", "/api/dataops/restore/apply"},
        {"DELETE", "/api/dataops/backups/x.zip"}, {"GET", "/api/dataops/backups/x.zip"}};
    for (auto* api : {&a, s.builder.get()})
        for (const auto& [method, path] : routes) {
            const std::optional<Json> body = (method == "POST" || method == "PUT") ? std::optional<Json>(Json::object()) : std::nullopt;
            auto r = api->r(method, path, body);
            ASSERT_MSG(r.status_code == 403, std::format("{} {} {}", method, path, r.status_code));
        }
    REQUIRE(s.anon->r("GET", "/api/dataops/me/export").status_code == 401);
    REQUIRE(s.anon->r("POST", "/api/dataops/me/delete", J(R"({"confirm": "DELETE"})")).status_code == 401);
    // export holds only A's data, with secrets redacted by default
    auto r = a.r("GET", "/api/dataops/me/export");
    REQUIRE(r.status_code == 200 && r.headers.value("content-type") == "application/zip");
    ZipReader zf(r.text);
    std::string blob;
    for (const auto& n : zf.namelist()) blob += zf.read(n);
    REQUIRE(has(zf.namelist(), "chats/" + ca + ".json") && !has(zf.namelist(), "chats/" + cb + ".json"));
    REQUIRE(in(blob, "alpha secret plans") && !in(blob, "bravo") && !in(blob, "hunter22xx"));
    const Json acct = J(zf.read("account.json"));
    REQUIRE(acct["id"].str() == a.id && !acct.contains("password_hash"));
    // delete my data: confirmation required, only the caller's rows go
    REQUIRE(a.r("POST", "/api/dataops/me/delete", Json::object()).status_code == 400);
    r = a.r("POST", "/api/dataops/me/delete", J(R"({"confirm": "DELETE"})"));
    REQUIRE(r.status_code == 200 && r.json()["deleted"]["sessions"].int_or(0) >= 1);
    REQUIRE(a.r("GET", "/api/chats/" + ca).status_code == 404);
    REQUIRE(b.r("GET", "/api/chats/" + cb).status_code == 200);
}

TEST(test_server_mode_restore_ends_every_session) {
    auto& s = sm();
    auto& adm = *s.admin;
    REQUIRE(adm.r("POST", "/api/dataops/backups", Json::object()).status_code == 200);
    const Json bk = wait_job(adm);
    auto pv = adm.r("POST", "/api/dataops/restore/inspect", obj({{"name", bk["name"]}}));
    ASSERT_MSG(pv.status_code == 200, pv.text);
    REQUIRE(s.user_b->r("GET", "/api/me").status_code == 200);
    auto r = adm.r("POST", "/api/dataops/restore/apply", obj({{"token", pv.json()["token"]}, {"confirm", "RESTORE"}}));
    ASSERT_MSG(r.status_code == 200, r.text);
    REQUIRE(adm.r("GET", "/api/dataops/backups").status_code == 401);
    REQUIRE(s.user_b->r("GET", "/api/sessions").status_code == 401);
    // the accounts kept their passwords (taken from the live instance: the backup had none)
    auto again = s.login("admin@example.com", "admin-password-123456");
    REQUIRE(again->r("GET", "/api/dataops/backups").status_code == 200);
}

KIT_MAIN
