// Builder x3b: port of tests/security/test_round5_exec.py::test_batch_csv_export_neutralises_formulas (CSV formula
// injection in GET /api/runs/batches/{bid}/export). Python installed features/runs routes on a fake App over a fake
// db; here the real runs feature runs in a TestApp (local mode, the local owner) and the batch and run rows are
// written into its database exactly as the Python fake returned them.
// Restored 2026-12-10 from the tag engine-conversion-snapshot (cited by cpp/tests/security_suite/test_round5_exec.cpp);
// the runs_runs insert now fills the NOT NULL spec column, and the rows are created now (created = 0 was
// removed by the retention sweep before the export ran).
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "routes.hpp"
#include "spec.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_runs;
using astrala::testing::TestApp;
using astrala::testing::TestAppOptions;

TEST(x3b_batch_csv_export_neutralises_formulas) {
    TestAppOptions o;
    o.features = {&astrala_feature_runs()};
    o.name = "x3b-csv";
    TestApp app(std::move(o));
    REQUIRE(app.ok());
    auto& db = app.services().db();
    const std::string bid(32, 'b');
    const std::string evil = "=HYPERLINK(\"http://evil/\")";
    Json cols = Json::array();
    cols.push_back(evil);
    cols.push_back("name");
    Json in0 = Json::object({{"name", "@SUM(A1)"}});
    in0.set(evil, "\t=1+1");
    Json in1 = Json::object({{"name", "plain"}});
    in1.set(evil, "-2+3");
    Json inputs = Json::array();
    inputs.push_back(in0);
    inputs.push_back(in1);
    const std::string uid = app::local_owner().id;   // LOCAL_OWNER
    {
        REQUIRE(db.execute("INSERT OR REPLACE INTO runs_batches (id, user_id, title, created, total, columns, inputs) "
                           "VALUES (?, ?, 't', strftime('%s','now'), 2, ?, ?)",
                           {db::Value(bid), db::Value(uid), db::Value(cols.dump()), db::Value(inputs.dump())})
                    .has_value());
    }
    struct RunRow {
        std::int64_t index;
        const char *status, *result, *error, *id;
    };
    for (const auto& r : {RunRow{0, "done", "=cmd|' /C calc'!A0", "", "r0"}, RunRow{1, "failed", "\r+1", "+boom", "r1"}}) {
        {
            REQUIRE(db.execute("INSERT INTO runs_runs (id, user_id, status, created, batch_id, batch_index, result, error, spec) "
                               "VALUES (?, ?, ?, strftime('%s','now'), ?, ?, ?, ?, '{}')",
                               {db::Value(std::string(r.id)), db::Value(uid), db::Value(std::string(r.status)),
                                db::Value(bid), db::Value(r.index), db::Value(std::string(r.result)), db::Value(std::string(r.error))})
                        .has_value());
        }
    }
    auto reply = app.get("/api/runs/batches/" + bid + "/export?format=csv");
    if (reply.status != 200) std::fprintf(stderr, "export: %d %s\n", reply.status, reply.body.c_str());
    REQUIRE(reply.status == 200);
    auto rows = feat_runs::read_csv(reply.body);
    REQUIRE(rows.has_value());
    REQUIRE(!rows->empty() && (*rows)[0].size() > 1);
    CHECK_EQ((*rows)[0][1], std::string("'=HYPERLINK(\"http://evil/\")"));
    CHECK_EQ((*rows)[0][0], std::string("index"));
    std::vector<std::string> cells;
    for (const auto& r : *rows)
        for (const auto& c : r) cells.push_back(c);
    for (const auto& c : cells) {
        const char f = c.empty() ? '\0' : c[0];
        const bool formula = f == '=' || f == '+' || f == '-' || f == '@' || f == '\t' || f == '\r';
        if (formula) std::fprintf(stderr, "formula cell: %s\n", c.c_str());
        CHECK(!formula);
    }
    auto in = [&](std::string_view s) { return std::ranges::find(cells, s) != cells.end(); };
    CHECK(in("'\t=1+1"));
    CHECK(in("'@SUM(A1)"));
    CHECK(in("'=cmd|' /C calc'!A0"));
    CHECK(in("'+boom"));
    CHECK(in("plain"));
}
