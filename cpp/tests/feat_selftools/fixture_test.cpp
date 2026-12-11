// The catalogue, the policy matrix and validate() against checked-in fixtures (fixtures/*.json). They were generated
// once from the Python reference (astrala/selftools.py) and are frozen: on 2026-12-10 the speech and 3-D model tools
// (astrala_speech_generate, astrala_model3d_generate) were removed from them by hand together with the "speech" and
// "model3d" generation kinds, as they were removed from the catalogue. Edit them by hand when the catalogue changes.
// Checked: names, descriptions and schemas byte for byte; in_app_block / mcp_allows / gate / role_allows for every tool x caller x caller kind x settings scenario; validate() on hostile arguments for every tool.
#include <fstream>
#include <sstream>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "st_support.hpp"
#include "test.hpp"

using namespace astrala;
namespace st = astrala::feat_selftools;
using st::Tool;

namespace {
Json load(const std::string& name) {
    std::ifstream f(sttest::fixtures() + "/" + name, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    auto j = Json::parse(ss.str());
    return j ? *j : Json();
}
// Run-length text in the fixtures: \x01<count>\x02<unit>\x03 -> unit repeated count times.
std::string unrle(const std::string& t) {
    std::string out;
    std::size_t i = 0;
    while (i < t.size()) {
        if (t[i] != '\x01') {
            out += t[i++];
            continue;
        }
        const std::size_t a = t.find('\x02', i), b = t.find('\x03', a);
        const std::size_t count = static_cast<std::size_t>(std::stoull(t.substr(i + 1, a - i - 1)));
        const std::string unit = t.substr(a + 1, b - a - 1);
        for (std::size_t k = 0; k < count; ++k) out += unit;
        i = b + 1;
    }
    return out;
}
std::string compact(const Json& v) { return python_json_dumps(v, {.ensure_ascii = false, .separators = std::pair{",", ":"}}); }
}   // namespace

TEST(catalogue_equals_python_byte_for_byte) {
    const Json fx = load("catalogue.json");
    REQUIRE(fx["tools"].is_array());
    const auto& cat = st::catalogue();
    CHECK_EQ(cat.size(), fx["tools"].size());
    CHECK_EQ(cat.size(), std::size_t{72});
    for (std::size_t i = 0; i < cat.size() && i < fx["tools"].size(); ++i) {
        const Tool& t = cat[i];
        const Json& p = fx["tools"][i];
        CHECK_EQ(t.name, p["name"].str());
        CHECK_EQ(t.area, p["area"].str());
        CHECK_EQ(t.title, p["title"].str());
        CHECK_EQ(t.description, p["description"].str());
        CHECK_EQ(t.mutating, p["mutating"].bool_or(false));
        CHECK_EQ(t.always_ask, p["always_ask"].bool_or(false));
        CHECK_EQ(std::string(app::role_name(t.min_role)), p["min_role"].str());
        CHECK_EQ(t.feature, p["feature"].string_or(""));
        CHECK_EQ(t.creates, p["creates"].bool_or(false));
        CHECK_EQ(t.host, p["host"].bool_or(false));
        CHECK_EQ(t.mcp, p["mcp"].bool_or(true));
        CHECK_EQ(static_cast<bool>(t.describe), p["describe"].bool_or(false));
        CHECK_EQ(compact(t.input_schema()), p["input_schema"].str());
        CHECK_EQ(compact(t.openai_schema()), p["openai_schema"].str());
        CHECK_EQ(compact(t.pub()), p["public"].str());
    }
    // the constant tables
    Json areas = Json::object();
    for (const auto& a : st::kAreas) areas.set(a.key, a.label);
    CHECK_EQ(compact(areas), compact(fx["areas"]));
    CHECK_EQ(compact(st::default_app()), compact(fx["default_app"]));
    CHECK_EQ(compact(st::default_mcp()), compact(fx["default_mcp"]));
    CHECK_EQ(compact(st::default_roles()), compact(fx["default_roles"]));
    CHECK_EQ(std::string(st::kDataNote), fx["data_note"].str());
    CHECK_EQ(static_cast<std::int64_t>(st::kMaxResult), fx["max_result"].int_or(0));
    for (const auto& l : st::kLimits) {
        CHECK_EQ(l.def, fx["default_limits"][l.key].int_or(-1));
        CHECK_EQ(l.lo, fx["limit_bounds"][l.key][0].int_or(-1));
        CHECK_EQ(l.hi, fx["limit_bounds"][l.key][1].int_or(-1));
    }
}

TEST(validate_equals_python_on_hostile_arguments) {
    const Json fx = load("validation.json");
    REQUIRE(fx.size() > 4000);
    std::size_t bad = 0, n = 0;
    for (const auto& c : fx.items()) {
        const Tool* t = st::find_tool(c[0].str());
        REQUIRE(t != nullptr);
        auto args = Json::parse(unrle(c[1].str()));
        REQUIRE(args.has_value());
        auto want = Json::parse(unrle(c[2].str()));
        REQUIRE(want.has_value());
        const Json in = args->is_null() ? Json::object() : *args;
        auto got = st::validate(t->input_schema(), in);
        const std::string kind = (*want)[0].str();
        if (kind == "crash") continue;
        ++n;
        bool same = false;
        if (kind == "refused") same = !got && got.error().message == (*want)[1].str();
        else same = got && compact(*got) == compact((*want)[1]);
        if (!same && bad++ < 10)
            std::fprintf(stderr, "  %s: python %s, c++ %s\n", t->name.c_str(), compact(*want).substr(0, 200).c_str(),
                         got ? compact(*got).substr(0, 200).c_str() : got.error().message.c_str());
    }
    CHECK_EQ(bad, std::size_t{0});
    CHECK(n > 4000);
}

TEST(policy_matrix_equals_python_for_every_tool_caller_and_kind) {
    const Json fx = load("matrix.json");
    REQUIRE(fx["rows"].int_or(0) > 50000);
    // Expand the compact groups into rows.
    struct Row {
        std::string prefs, roles, caller, loaded, tool, kind;
        Json why, gate;
        bool ra = false;
    };
    auto b36 = [](char ch) { return ch <= '9' ? ch - '0' : ch - 'a' + 10; };
    auto text_at = [&](const std::string& cell, std::size_t at) {
        return fx["texts"][static_cast<std::size_t>(b36(cell[at]) * 36 + b36(cell[at + 1]))];
    };
    std::vector<Row> rows;
    const std::size_t nk = fx["kinds"].size();
    for (const auto& g : fx["groups"].items()) {
        const std::string& cells = g[4].str();
        REQUIRE(cells.size() == fx["tools"].size() * nk * 5);
        for (std::size_t ti = 0; ti < fx["tools"].size(); ++ti)
            for (std::size_t ki = 0; ki < nk; ++ki) {
                const std::string cell = cells.substr((ti * nk + ki) * 5, 5);
                rows.push_back({g[0].str(), g[1].str(), g[2].str(), g[3].str(), fx["tools"][ti].str(), fx["kinds"][ki].str(),
                                text_at(cell, 0), text_at(cell, 2), cell[4] == '1'});
            }
    }
    REQUIRE(static_cast<std::int64_t>(rows.size()) == fx["rows"].int_or(0));
    auto local = sttest::make_app(false, {}, "matrix-local", false);
    auto server = sttest::make_app(true, {}, "matrix-server", false);
    REQUIRE(local.app->ok());
    REQUIRE(server.app->ok());
    std::string scenario;
    std::size_t bad = 0, n = 0;
    auto set_scenario = [&](const std::string& prefs_name, const std::string& roles_name) {
        for (auto* a : {local.app.get(), server.app.get()}) {
            auto& db = a->services().db();
            (void)db.execute("DELETE FROM selftools_prefs");
            const Json& row = fx["prefs"][prefs_name];
            if (row.is_object()) {
                for (std::string_view uid : {"owner", "u_admin", "u_builder", "u_user"})
                    (void)db.execute("INSERT INTO selftools_prefs (user_id, app, mcp, mcp_destructive, updated) VALUES (?,?,?,?,0)",
                                     {db::Value(uid), db::Value(row["app"].str()), db::Value(row["mcp"].str()),
                                      db::Value(row["mcp_destructive"].int_or(0))});
            }
            (void)db::kv_set(db, "selftools_roles", fx["roles"][roles_name]);
        }
    };
    for (const auto& r : rows) {
        const std::string key = r.prefs + "/" + r.roles;
        if (key != scenario) {
            set_scenario(r.prefs, r.roles);
            scenario = key;
        }
        const Json& who = fx["callers"][r.caller];
        const bool srv = who[3].bool_or(false);
        auto& svc = (srv ? server : local).app->services();
        auto state = st::state_of(svc);
        const bool all = r.loaded == "all";
        state->feature_loaded = [all](std::string_view) { return all; };
        app::Principal p;
        p.id = who[0].str();
        p.role = *app::parse_role(who[1].str());
        p.via = who[2].str() == "local" ? app::Via::local : who[2].str() == "api_key" ? app::Via::api_key : app::Via::session;
        const Tool* t = st::find_tool(r.tool);
        REQUIRE(t != nullptr);
        const std::string& kind = r.kind;
        sttest::FakeRun run;
        if (kind != "no_principal") run.p = p;
        if (kind == "agent_listed") run.agent_ = Json::object({{"id", "ag1"}, {"tools", Json(Json::Array{Json(t->name), Json("web_search")})}, {"owner_id", p.id}});
        if (kind == "agent_unlisted") run.agent_ = Json::object({{"id", "ag1"}, {"tools", Json(Json::Array{Json("web_search")})}, {"owner_id", p.id}});
        if (kind == "agent_other_owner") run.agent_ = Json::object({{"id", "ag1"}, {"tools", Json(Json::Array{Json(t->name)})}, {"owner_id", "someone_else"}});
        if (kind == "agent_all_tools") run.agent_ = Json::object({{"id", "ag1"}, {"tools", Json()}, {"owner_id", p.id}});
        if (kind == "trigger" || kind == "no_approval") run.pol = app::ToolPolicy{.all = false, .no_approval = true};
        if (kind == "trigger") run.channel_ = Json::object({{"key_id", "trigger"}, {"kind", "trigger"}});
        if (kind == "published") run.channel_ = Json::object({{"key_id", "k1"}, {"kind", "web"}});
        if (kind == "subagent") run.depth_ = 1;
        std::optional<std::string> why;
        st::Caller c{.svc = &svc, .p = p, .via = kind == "mcp" ? "mcp" : kind == "try" ? "try" : "tool"};
        if (kind == "mcp") why = st::mcp_allows(svc, p, *t);
        else if (kind != "try") {
            why = st::in_app_block(svc, &run, *t);
            c.ctx = &run;
        }
        auto g = st::gate(c, *t);
        state->end_run(&run);
        st::Caller tc{.svc = &svc, .p = p, .via = "try"};
        const bool ra = st::role_allows(tc, *t);
        ++n;
        const bool same = (why ? Json(*why) : Json()) == r.why && (g ? Json() : Json(g.error().message)) == r.gate && ra == r.ra;
        if (!same && bad++ < 10)
            std::fprintf(stderr, "  %s/%s/%s/%s %s %s: c++ why=%s gate=%s role=%d\n", r.prefs.c_str(), r.roles.c_str(), r.caller.c_str(),
                         r.loaded.c_str(), r.tool.c_str(), kind.c_str(), why ? why->c_str() : "None", g ? "None" : g.error().message.c_str(),
                         ra ? 1 : 0);
    }
    CHECK_EQ(bad, std::size_t{0});
    CHECK_EQ(n, rows.size());
}
