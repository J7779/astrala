// Port of the assertions of tests/unit/test_migration.py that migrate_test.cpp does not make, builder port-u3, see
// cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3): the backup holds models.ini and config.json byte for byte, and the pre-3.0
// environment names are honoured (ORRERY_<name> when ASTRALA_<name> is not set, the new name winning), including
// for the data folder itself (Python: paths.DATA = env("DATA")). The agent-file import is ported in
// feat_agent/migration_ported_test.cpp.
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#include "astrala/app/services.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/platform/paths.hpp"
#include "harness.hpp"
#include "migrate.hpp"
#include "test.hpp"
#include "db/win_posix.hpp"

using namespace axtest;
using astrala::Json;
namespace ax = astrala::feat_authx;
namespace stdfs = std::filesystem;

namespace {

std::string slurp(const std::string& p) { return astrala::fs::read_file(p, 1 << 24).value_or("<missing>"); }

// Sets or clears an environment variable for one scope, then puts the old value back.
struct EnvVar {
    std::string name;
    std::optional<std::string> old;
    EnvVar(std::string n, const char* value) : name(std::move(n)) {
        if (const char* v = std::getenv(name.c_str())) old = v;
        if (value) ::setenv(name.c_str(), value, 1);
        else ::unsetenv(name.c_str());
    }
    ~EnvVar() {
        if (old) ::setenv(name.c_str(), old->c_str(), 1);
        else ::unsetenv(name.c_str());
    }
};

}   // namespace

TEST(migration_ported_backup_holds_the_original_files) {
    const std::string d = scratch("orrery-ported") + "/data";
    install_fixture("orrery_legacy", d);
    const std::string ini = slurp(d + "/models.ini"), cfg = slurp(d + "/config.json");
    auto out = ax::orrery::run(d);
    REQUIRE(out.has_value());
    const std::string backup = (*out)["backup"].str();
    REQUIRE(!backup.empty());
    CHECK(run_program({"/usr/bin/tar", "-xOzf", backup, "models.ini"}).out == ini);
    CHECK(run_program({"/usr/bin/tar", "-xOzf", backup, "config.json"}).out == cfg);
}

TEST(migration_ported_orrery_env_vars_are_honoured) {
    // Only names are resolved here; nothing is created or written in any folder.
    const std::string old_dir = std::filesystem::path(scratch("orrery-env") + "/old").make_preferred().string();
    const std::string new_dir = std::filesystem::path(scratch("orrery-env") + "/new").make_preferred().string();
    {
        EnvVar a("ASTRALA_DATA", nullptr);
        EnvVar o("ORRERY_DATA", old_dir.c_str());
        EnvVar n("ASTRALA_NOPE", nullptr);
        EnvVar n2("ORRERY_NOPE", nullptr);
        CHECK(astrala::app::path_env("DATA") == std::optional<std::string>(old_dir));
        CHECK(!astrala::app::path_env("NOPE").has_value());
        const std::string got = astrala::platform::data_dir().string();
        CHECK_EQ(got, old_dir);   // paths.DATA honours ORRERY_DATA
        if (got != old_dir) std::fprintf(stderr, "  data_dir() with only ORRERY_DATA set: %s\n", got.c_str());
    }
    {
        EnvVar a("ASTRALA_DATA", new_dir.c_str());
        EnvVar o("ORRERY_DATA", old_dir.c_str());
        CHECK(astrala::app::path_env("DATA") == std::optional<std::string>(new_dir));   // the new name wins
        CHECK_EQ(astrala::platform::data_dir().string(), new_dir);
    }
}
