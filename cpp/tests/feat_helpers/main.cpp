// platform::data_dir() (model cache, engines) points at a scratch folder for every test of this binary and every child
// it starts: never ~/Library/Application Support/Astrala or ./data.
#include <cstdlib>
#include <filesystem>
#include <string>

#include "http/testenv.hpp"
#include "test.hpp"

int main(int argc, char** argv) {
    const std::string data = std::string(ASTRALA_WP25_SCRATCH) + "/platform-data";
    std::error_code ec;
    std::filesystem::create_directories(data, ec);
    ::setenv("ASTRALA_DATA", data.c_str(), 1);
    ::unsetenv("ASTRALA_ENGINES_DIR");
    return ::astrala::test::run_all(argc, argv);
}
