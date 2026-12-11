// Port of the uploads part of tests/unit/test_retention.py::test_purge_with_custom_days_and_uploads (builder
// port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3)). DB.purge's uploads sweep is the core's maintenance pass (app.cpp
// maintenance_pass: db::purge, then files in the uploads folder older than the cutoff), which runs once at startup
// and then on its interval. The application is created on a scratch folder, an old conversation and an old and a new
// upload are put in place before startup, and the pass's report ("purged" on the status board) is read.
#include "http/testenv.hpp"

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

#include "astrala/app/pipeline.hpp"
#include "astrala/app/services.hpp"
#include "astrala/app/store_impl.hpp"
#include "astrala/db/database.hpp"
#include "internal.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
namespace stdfs = std::filesystem;
using namespace std::chrono_literals;

TEST(retention_ported_purge_sweeps_old_uploads) {
    const std::string folder = std::format("{}/retention-ported-{}", testing::scratch_base(), test_pid());
    std::error_code ec;
    stdfs::remove_all(folder, ec);
    stdfs::create_directories(folder);
    Json cfg = Json::object({{"mode", "local"}});
    auto config = app::config_from_json(std::move(cfg), "");
    REQUIRE(config.has_value());
    app::Paths paths = app::resolve_paths(testing::repo_root());
    paths.data = folder + "/data";
    paths.workspace = folder + "/workspace";
    paths.models = folder + "/models";
    for (auto* p : {&paths.chats_legacy, &paths.uploads, &paths.agents, &paths.runtime, &paths.logs, &paths.lora, &paths.kb_files,
                    &paths.icons, &paths.backups})
        *p = paths.data + p->substr(p->rfind('/'));
    paths.db_path = paths.data + "/astrala.db";
    paths.legacy_db_path = paths.data + "/orrery.db";
    paths.presets_path = paths.data + "/models.ini";
    paths.config_path = paths.data + "/config.json";
    paths.hf_hub = paths.data + "/models/hub";
    app::ServerArgs args;
    args.host = "127.0.0.1";
    args.port = 0;
    auto created = app::Application::create(std::move(*config), paths, args, {});
    REQUIRE(created.has_value());
    auto& application = **created;
    auto& svc = application.services();
    const double now = static_cast<double>(std::chrono::duration_cast<std::chrono::seconds>(
                                               std::chrono::system_clock::now().time_since_epoch()).count());
    constexpr double kDay = 86400;
    REQUIRE(svc.db()
                .execute("INSERT INTO sessions (id, title, agent_id, created, updated, user_id) VALUES (?,?,?,?,?,?)",
                         {db::Value("forty-days"), db::Value("t"), db::Value("default"), db::Value(now - 40 * kDay),
                          db::Value(now - 40 * kDay), db::Value("owner")})
                .has_value());
    stdfs::create_directories(paths.uploads);
    const std::string f_old = paths.uploads + "/old.png", f_new = paths.uploads + "/new.png";
    std::ofstream(f_old) << "x";
    std::ofstream(f_new) << "y";
    REQUIRE(test_set_mtime(f_old, static_cast<double>(static_cast<time_t>(now - 40 * kDay))));
    application.startup();
    Json purged;
    for (int i = 0; i < 100 && !(purged = svc.status().get("purged")).is_object(); ++i) std::this_thread::sleep_for(50ms);
    REQUIRE(purged.is_object());
    CHECK_EQ(purged["sessions"].int_or(-1), 1);
    CHECK_EQ(purged["uploads"].int_or(-1), 1);
    if (purged["uploads"].int_or(-1) != 1) std::fprintf(stderr, "  purged: %s\n", purged.dump().c_str());
    CHECK(!stdfs::exists(f_old));
    CHECK(stdfs::exists(f_new));
    application.shutdown();
}
