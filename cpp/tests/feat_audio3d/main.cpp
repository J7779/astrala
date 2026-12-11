// cpp/tests/feat_audio3d: environment for every test (all paths under the scratch folder; no model, no download,
// no Python). ASTRALA_DATA is the scratch data folder, so platform::hf_hub_dir() is <scratch>/env/data/models/hub;
// the ACE-Step snapshot there holds placeholder files (never run: the route tests use in-process fake engines, the
// child-process tests the fake engine program).
#include <cstdlib>
#include <filesystem>
#include <string>

#include "astrala/app/feature.hpp"
#include "astrala/base/fs.hpp"
#include "test.hpp"
#include "db/win_posix.hpp"

astrala::app::FeatureSet astrala_features_audio3d();

namespace a3t {
astrala::app::FeatureSet features();
astrala::app::FeatureSet features() { return astrala_features_audio3d(); }
}   // namespace a3t

namespace {
struct Environment {
    Environment() {
        namespace stdfs = std::filesystem;
        const stdfs::path base = stdfs::weakly_canonical(ASTRALA_APP_SCRATCH) / "env";
        std::error_code ec;
        stdfs::remove_all(base, ec);
        (void)astrala::fs::create_directories(base, 0700);
        const stdfs::path hub = base / "data" / "models" / "hub";
        const stdfs::path snap = hub / "models--Serveurperso--ACE-Step-1.5-GGUF" / "snapshots" / "666ac70204440867d8c01ba4b119cc79c95b370a";
        (void)astrala::fs::create_directories(snap, 0700);
        for (const char* f : {"acestep-5Hz-lm-4B-Q8_0.gguf", "Qwen3-Embedding-0.6B-Q8_0.gguf", "acestep-v15-turbo-Q8_0.gguf", "vae-BF16.gguf"})
            (void)astrala::fs::write_file_atomic(snap / f, "GGUF\x03", 0600);
        ::setenv("ASTRALA_DATA", (base / "data").string().c_str(), 1);
        ::setenv("HF_HOME", (base / "data" / "models").string().c_str(), 1);
        ::setenv("HF_HUB_CACHE", hub.string().c_str(), 1);
        ::unsetenv("HF_TOKEN");
        ::setenv("ASTRALA_ENGINES_DIR", (base / "no-engines").string().c_str(), 1);
        ::setenv("ASTRALA_MEDIA_PROBE", ASTRALA_A3_PROBE, 1);
        ::unsetenv("ASTRALA_AUDIO3D_SHARED_GPU");
    }
};
const Environment g_env;
}   // namespace

ASTRALA_TEST_MAIN
