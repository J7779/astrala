// platform::data_dir() (model cache, engines) points at a scratch folder for every test of this binary and every child
// it starts: never ~/Library/Application Support/Astrala or ./data.
#include <cstdlib>
#include "http/testenv.hpp"
#include <filesystem>
#include <string>

#include "test.hpp"

int main(int argc, char** argv) {
    const std::string data = std::string(ASTRALA_APP_SCRATCH) + "/platform-data";
    std::error_code ec;
    std::filesystem::create_directories(data, ec);
    ::setenv("ASTRALA_DATA", data.c_str(), 1);
    // An empty engines folder: outside an app bundle ASTRALA_ENGINES_DIR is the only place an engine is looked for,
    // so no test can ever start the real astrala-engine of the dev build.
    const std::string engines = data + "-no-engines";
    std::filesystem::remove_all(engines, ec);
    std::filesystem::create_directories(engines, ec);
    ::setenv("ASTRALA_ENGINES_DIR", engines.c_str(), 1);
    return ::astrala::test::run_all(argc, argv);
}
