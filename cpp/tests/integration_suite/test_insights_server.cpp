// Port of tests/integration/test_insights_server.py (slice I3).
//
// Insights on real servers (scratch data, fake models): admin vs user views and isolation in server mode, CSV export,
// alerts firing and ownership, scheduled-report files, and the local-mode live dashboard and memory sampling.
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "kit/kit.hpp"

using namespace astrala::kit;

namespace {

const std::vector<std::string> HOST_PATHS{"/api/insights/live", "/api/insights/memory", "/api/insights/admin/usage",
                                          "/api/insights/reports", "/api/insights/reports/schedule"};

struct World {
    Fakes fakes;
    std::unique_ptr<ServerMode> sm;
    ~World() {
        if (sm) sm->stop();
        fakes.shutdown();
    }
};

Json msg(const std::string& text) { return arr({obj({{"role", "user"}, {"content", text}})}); }

ServerMode& W() {
    return *fixture<World>("W", [] {
               auto w = std::make_shared<World>();
               w->fakes = start_fakes();
               w->sm = std::make_unique<ServerMode>("insights-int", w->fakes.ports);
               w->sm->start();
               w->sm->user_a->chat(msg("hello from a"), obj({{"model", std::string(FAKE)}}));
               for (int i = 0; i < 2; ++i) {
                   w->sm->user_b->chat(msg(std::format("hello from b {}", i)), obj({{"model", std::string(FAKE)}}));
               }
               return w;
           }).sm;
}

// csv.DictReader over text (RFC 4180 quoting).
std::vector<std::map<std::string, std::string>> dict_reader(const std::string& text) {
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string field;
    bool quoted = false, any = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (quoted) {
            if (ch == '"' && i + 1 < text.size() && text[i + 1] == '"') {
                field += '"';
                ++i;
            } else if (ch == '"') {
                quoted = false;
            } else {
                field += ch;
            }
            continue;
        }
        if (ch == '"') {
            quoted = true;
            any = true;
        } else if (ch == ',') {
            row.push_back(field);
            field.clear();
            any = true;
        } else if (ch == '\r') {
        } else if (ch == '\n') {
            row.push_back(field);
            field.clear();
            if (any || row.size() > 1 || !row[0].empty()) rows.push_back(row);
            row.clear();
            any = false;
        } else {
            field += ch;
            any = true;
        }
    }
    if (any || !field.empty()) {
        row.push_back(field);
        rows.push_back(row);
    }
    std::vector<std::map<std::string, std::string>> out;
    if (rows.empty()) return out;
    for (std::size_t r = 1; r < rows.size(); ++r) {
        std::map<std::string, std::string> d;
        for (std::size_t c = 0; c < rows[0].size(); ++c) d[rows[0][c]] = c < rows[r].size() ? rows[r][c] : "";
        out.push_back(std::move(d));
    }
    return out;
}

std::int64_t replies(Api& api, const Params& q = {}) {
    Params p{{"dim", "model"}};
    for (const auto& kv : q) p.push_back(kv);
    const Json rows = api.r("GET", "/api/insights/tokens", std::nullopt, {.params = p}).json()["rows"];
    std::int64_t n = 0;
    for (const auto& r : rows.items()) n += r["replies"].int_or(0);
    return n;
}

}   // namespace

TEST(test_users_see_only_their_own_numbers) {
    auto& w = W();
    Api &a = *w.user_a, &b = *w.user_b, &admin = *w.admin;
    const auto na = replies(a), nb = replies(b);
    ASSERT_MSG(na >= 1 && nb >= 2 && nb > na, std::format("{} {}", na, nb));
    CHECK_EQ(replies(a, {{"scope", "all"}}), na);   // scope=all is ignored for a non-admin
    CHECK_EQ(replies(admin), 0);                     // the admin's own account did not chat
    CHECK_EQ(replies(admin, {{"scope", "all"}}), na + nb);
    const Json lat = a.r("GET", "/api/insights/latency").json();
    CHECK(static_cast<std::int64_t>(lat["replies"].size()) == na && (lat["components"].is_array() ? contains(lat["components"], Json("queue")) : lat["components"].contains("queue")));
    CHECK_EQ(a.r("GET", "/api/insights/heatmap", std::nullopt, {.params = {{"tz", "120"}}}).json()["total"], Json(na));
    CHECK_EQ(b.r("GET", "/api/insights/context").status_code, 200);
    CHECK_EQ(b.r("GET", "/api/insights/quantization").json()["groups"][0]["variants"][0]["replies"], Json(nb));
    CHECK_EQ(a.r("GET", "/api/insights/ratings").json()["totals"], J(R"({"up": 0, "down": 0})"));
    CHECK_EQ(a.r("GET", "/api/insights/heatmap", std::nullopt, {.params = {{"tz", "99999"}}}).status_code, 400);
    CHECK_EQ(a.r("GET", "/api/insights/tokens", std::nullopt, {.params = {{"dim", "user_id"}}}).status_code, 400);
}

static void host_views(const std::string& path) {
    auto& w = W();
    CHECK_EQ(w.user_a->r("GET", path).status_code, 403);
    CHECK_EQ(w.builder->r("GET", path).status_code, 403);
    CHECK_EQ(w.anon->r("GET", path).status_code, 401);
    CHECK_EQ(w.admin->r("GET", path).status_code, 200);
}
PARAM_TEST(test_host_views_are_admin_only, std::string,
           {{"/api/insights/live", "/api/insights/live"},
            {"/api/insights/memory", "/api/insights/memory"},
            {"/api/insights/admin/usage", "/api/insights/admin/usage"},
            {"/api/insights/reports", "/api/insights/reports"},
            {"/api/insights/reports/schedule", "/api/insights/reports/schedule"}}) {
    host_views(param);
}

TEST(test_anonymous_refused_everywhere) {
    auto& w = W();
    for (const char* path : {"/api/insights/latency", "/api/insights/tokens", "/api/insights/alerts",
                             "/api/insights/alerts/active", "/api/insights/prefs"}) {
        ASSERT_MSG(w.anon->r("GET", path).status_code == 401, path);
    }
}

TEST(test_admin_usage_and_csv) {
    auto& w = W();
    const Json d = w.admin->r("GET", "/api/insights/admin/usage").json();
    std::set<std::string> keys;
    for (const auto& r : d["per_user"].items()) keys.insert(r["key"].str());
    CHECK(keys.contains(w.user_a->id) && keys.contains(w.user_b->id));
    bool any = false;
    for (const auto& q : d["quotas"].items()) {
        if (q["key"].str() == w.user_b->id && q["used_24h"].double_or(0) > 0) any = true;
    }
    CHECK(any);
    auto r = w.admin->r("GET", "/api/insights/admin/usage", std::nullopt, {.params = {{"format", "csv"}, {"table", "per_user"}}});
    CHECK(r.status_code == 200 && r.headers.value("content-type").starts_with("text/csv"));
    std::set<std::string> csv_keys;
    for (const auto& x : dict_reader(r.text)) csv_keys.insert(x.at("key"));
    CHECK(csv_keys.contains(w.user_a->id) && csv_keys.contains(w.user_b->id));
    CHECK_EQ(w.admin->r("GET", "/api/insights/admin/usage", std::nullopt, {.params = {{"format", "csv"}, {"table", "users"}}}).status_code,
             400);
}

TEST(test_token_csv_export_is_scoped) {
    auto& w = W();
    auto r = w.user_a->r("GET", "/api/insights/tokens", std::nullopt, {.params = {{"dim", "model"}, {"format", "csv"}}});
    CHECK(r.status_code == 200 && r.headers.value("content-disposition").contains("attachment"));
    const auto rows = dict_reader(r.text);
    REQUIRE(!rows.empty());
    CHECK_EQ(std::stoll(rows[0].at("replies")), replies(*w.user_a));
}

TEST(test_prefs_are_per_account_and_validated) {
    auto& w = W();
    Api &a = *w.user_a, &b = *w.user_b;
    CHECK_EQ(a.r("GET", "/api/insights/prefs").json()["examples"], Json(true));
    auto r = a.r("PUT", "/api/insights/prefs", J(R"({"electricity_per_kwh": 0.3, "currency": "€"})"));
    CHECK(r.status_code == 200 && r.json()["examples"] == Json(false));
    CHECK_EQ(b.r("GET", "/api/insights/prefs").json()["electricity_per_kwh"], Json(0.15));
    CHECK_EQ(a.r("PUT", "/api/insights/prefs", J(R"({"watts": {"small": -5}})")).status_code, 400);
    const Json e = a.r("GET", "/api/insights/energy").json();
    CHECK(e["estimate"] == Json(true) && e["prefs"]["currency"] == Json("€"));
}

TEST(test_alerts_fire_and_belong_to_their_owner) {
    auto& w = W();
    Api &a = *w.user_a, &b = *w.user_b, &admin = *w.admin;
    CHECK_EQ(a.r("POST", "/api/insights/alerts", J(R"({"kind": "disk_free_below", "threshold": 1})")).status_code, 403);
    CHECK_EQ(a.r("POST", "/api/insights/alerts", J(R"({"kind": "bogus", "threshold": 1})")).status_code, 400);
    const Json mine = a.r("POST", "/api/insights/alerts", J(R"({"kind": "error_rate_above", "threshold": 50})")).json();
    const Json disk = admin.r("POST", "/api/insights/alerts", J(R"({"kind": "disk_free_below", "threshold": 1e5})")).json();
    std::map<std::string, Json> res;
    for (const auto& x : a.r("POST", "/api/insights/alerts/check").json()["results"].items()) res[x["id"].str()] = x;
    REQUIRE(res.contains(mine["id"].str()));
    CHECK(res[mine["id"].str()]["firing"] == Json(false) && res[mine["id"].str()]["value"] == Json(0));
    CHECK(!res.contains(disk["id"].str()));
    (void)admin.r("POST", "/api/insights/alerts/check");
    const Json active = admin.r("GET", "/api/insights/alerts/active").json()["active"];
    CHECK_EQ(ids(active), std::vector<std::string>{disk["id"].str()});
    CHECK_EQ(a.r("GET", "/api/insights/alerts/active").json()["active"], J("[]"));
    for (const auto& x : a.r("GET", "/api/insights/alerts").json()["alerts"].items()) CHECK(x["id"] != disk["id"]);
    // another account cannot change or delete it
    const std::string mid = mine["id"].str();
    CHECK_EQ(b.r("PUT", "/api/insights/alerts/" + mid, J(R"({"enabled": false})")).status_code, 404);
    CHECK_EQ(b.r("DELETE", "/api/insights/alerts/" + mid).status_code, 404);
    CHECK_EQ(a.r("PUT", "/api/insights/alerts/" + mid, J(R"({"enabled": false})")).json()["enabled"], Json(false));
    CHECK_EQ(a.r("DELETE", "/api/insights/alerts/" + mid).status_code, 200);
    CHECK_EQ(admin.r("DELETE", "/api/insights/alerts/" + disk["id"].str()).status_code, 200);
}

TEST(test_reports_generate_download_delete) {
    auto& sm = W();
    Api& admin = *sm.admin;
    auto s = admin.r("PUT", "/api/insights/reports/schedule", J(R"({"frequency": "daily", "format": "csv", "keep": 2})"));
    CHECK(s.status_code == 200 && s.json()["format"] == Json("csv"));
    CHECK_EQ(admin.r("PUT", "/api/insights/reports/schedule", J(R"({"frequency": "hourly"})")).status_code, 400);
    std::vector<std::string> names;
    for (const char* f : {"md", "json"}) {
        names.push_back(admin.r("POST", "/api/insights/reports", obj({{"format", f}})).json()["name"].str());
    }
    const auto listed = ids(admin.r("GET", "/api/insights/reports").json()["reports"], "name");
    const std::set<std::string> lset(listed.begin(), listed.end());
    CHECK(lset.contains(names[0]) && lset.contains(names[1]) && listed.size() <= 2);
    auto r = admin.r("GET", "/api/insights/reports/" + names[0]);
    CHECK(r.status_code == 200 && r.text.starts_with("# Astrala usage report"));
    CHECK_EQ(admin.r("GET", "/api/insights/reports/..%2Fastrala.db").status_code, 404);
    CHECK_EQ(admin.r("GET", "/api/insights/reports/astrala.db").status_code, 404);
    CHECK_EQ(sm.user_a->r("GET", "/api/insights/reports/" + names[0]).status_code, 403);
    CHECK_EQ(admin.r("DELETE", "/api/insights/reports/" + names[0]).status_code, 200);
    CHECK(stdfs::is_regular_file(sm.data / "reports" / names[1]));
}

TEST(test_local_mode_live_and_memory_samples) {
    auto fakes = start_fakes();
    struct Stop {
        Fakes& f;
        ~Stop() { f.shutdown(); }
    } stop{fakes};
    auto data = make_data("insights-int-local", {.settings = obj({{"default_model", std::string(FAKE)}}),
                                                 .providers = fake_provider_config(fakes.ports), .lfm = false});
    Server srv(data);
    srv.start();
    Http c(srv.base(), {.timeout = 30});
    const Json live = c.get("/api/insights/live").json();
    CHECK(has_keys(live, {"cpu_percent", "memory", "swap", "loaded", "queue", "in_flight", "rate"}));
    CHECK(live["queue"] == Json(0) && live["memory"]["total_gb"].double_or(0) > 0);
    CHECK(wait_for([&] { return c.get("/api/insights/memory").json()["samples"].truthy(); }, 20));
    CHECK_EQ(c.get("/api/insights/admin/usage").status_code, 200);
    srv.stop();
}

KIT_MAIN
