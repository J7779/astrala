// Helpers shared by the db tests: scratch folders under .test-data/cpp-db/<build>/ and small Result checks.
#pragma once

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#if ASTRALA_WINDOWS
#include <process.h>
#else
#include <unistd.h>
#endif

#include "astrala/db/database.hpp"
#include "test.hpp"

namespace astrala::db::testing {

#if ASTRALA_WINDOWS
inline int getpid() noexcept { return ::_getpid(); }
#else
using ::getpid;
#endif

// A fresh, empty folder for one test (removed first if it exists).
inline std::filesystem::path scratch(std::string_view name) {
    static std::atomic<int> counter{0};
    const auto dir = std::filesystem::path(ASTRALA_DB_SCRATCH) / std::format("{}-{}-{}", name, testing::getpid(), counter++);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    return dir;
}

inline std::string read_file(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

inline void write_file(const std::filesystem::path& p, std::string_view data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

inline Database open_db(const std::filesystem::path& p, const OpenOptions& o = {}) {
    auto d = Database::open(p, o);
    if (!d) {
        std::fputs(std::format("open failed: {} {}\n", d.error().code, d.error().message).c_str(), stderr);
    }
    REQUIRE(d.has_value());
    return std::move(*d);
}

inline Database memory_db() { return open_db(":memory:"); }

}   // namespace astrala::db::testing

// Asserts a Result is a value, printing the error otherwise.
#define REQUIRE_OK(expr)                                                                                          \
    do {                                                                                                          \
        const auto& astrala_r = (expr);                                                                           \
        if (!astrala_r.has_value()) {                                                                             \
            ::astrala::test::report("REQUIRE_OK " #expr, astrala_r.error().code + ": " + astrala_r.error().message, \
                                    std::source_location::current());                                             \
            throw ::astrala::test::Abort{};                                                                       \
        }                                                                                                         \
    } while (false)
