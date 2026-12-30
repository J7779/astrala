// cpp/tests/feat_imagegen: environment for every test (all paths under the scratch folder; the fake sd-cli only,
// never the real engine, no model, no download).
#include <sys/stat.h>

#include <cstdlib>
#include <filesystem>
#include <string>

#include "http/testenv.hpp"
#include "astrala/app/feature.hpp"
#include "astrala/base/fs.hpp"
#include "programs.hpp"
#include "test.hpp"

astrala::app::FeatureSet astrala_features_imagegen();

namespace igt {
astrala::app::FeatureSet features();
astrala::app::FeatureSet features() { return astrala_features_imagegen(); }
}   // namespace igt

namespace {
struct Environment {
    Environment() {
        namespace stdfs = std::filesystem;
        const stdfs::path base = stdfs::weakly_canonical(ASTRALA_APP_SCRATCH) / "env";
        std::error_code ec;
        stdfs::remove_all(base, ec);
        (void)astrala::fs::create_directories(base / "hf" / "hub", 0700);
        ::setenv("HF_HOME", (base / "hf").string().c_str(), 1);
        ::setenv("HF_HUB_CACHE", (base / "hf" / "hub").string().c_str(), 1);
        ::unsetenv("HF_TOKEN");
        ::setenv("ASTRALA_DATA", (base / "data").string().c_str(), 1);   // never the real Application Support folder
        // platform::engine_command("sd-cli") finds the fake as ASTRALA_ENGINES_DIR/astrala-engine (a copy: links are refused);
        // it is run as `astrala-engine sd-cli ...` and ignores the tool name, as it parses options by flag.
        (void)astrala::fs::create_directories(base / "engine-bin", 0700);
        (void)astrala::testing::copy_program(ASTRALA_IG_FAKE_SDCLI, base / "engine-bin" / "astrala-engine");
        ::setenv("ASTRALA_ENGINES_DIR", (base / "engine-bin").string().c_str(), 1);
        ::unsetenv("ASTRALA_CONTAINER");
        ::setenv("ASTRALA_TEST_AVAILABLE_GB", "16", 1);   // the fake engine needs almost none (proc/memguard.cpp)
    }
};
const Environment g_env;
}   // namespace

ASTRALA_TEST_MAIN
