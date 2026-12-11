// The test binary doubles as the guardian of the fake llama-server (proc::launch_guardian runs
// `<this exe> --astrala-guardian <parent> <child>`), as the server binary does.
#include <cstdlib>
#include <filesystem>
#include <string>

#include "astrala/proc/guardian.hpp"
#include "test.hpp"

int main(int argc, char** argv) {
    if (auto code = astrala::proc::run_builtin_mode(argc, argv)) return *code;
    // Never the real Hugging Face cache: every TestApp, scan and child of these tests sees a scratch one.
    const std::string hf = std::string(WP05_SCRATCH) + "/hf-home";
    std::filesystem::create_directories(hf + "/hub");
    ::setenv("HF_HOME", hf.c_str(), 1);
    ::setenv("HF_HUB_CACHE", (hf + "/hub").c_str(), 1);
    // platform::data_dir() (model cache, engines) in scratch too: never ~/Library/Application Support/Astrala.
    ::setenv("ASTRALA_DATA", (std::string(WP05_SCRATCH) + "/data").c_str(), 1);
    // An empty engines folder: outside an app bundle ASTRALA_ENGINES_DIR is the only place an engine is looked for,
    // so no test can ever start the real astrala-engine of the dev build.
    const std::string engines = std::string(WP05_SCRATCH) + "/no-engines";
    std::filesystem::remove_all(engines);
    std::filesystem::create_directories(engines);
    ::setenv("ASTRALA_ENGINES_DIR", engines.c_str(), 1);
    return ::astrala::test::run_all(argc, argv);
}
