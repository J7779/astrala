// Port of tests/unit/test_dataops.py test_refuses_oversized_member_total_and_count (dataops.validate_zip with
// custom Limits) onto feat_dataops. Builder port-u2. Python builds a zip with a 5000-byte member and limits of
// 4000; here the Python-written minimal archive (fixtures/archive/attacks/ok.zip: db/astrala.db 16 bytes,
// config/config.json, manifest.json) is checked against limits just under its sizes: same three refusals.
#include <filesystem>
#if ASTRALA_WINDOWS
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

#include "astrala/db/schema.hpp"
#include "dataops.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_dataops;
namespace stdfs = std::filesystem;

TEST(dataops_ported_refuses_oversized_member_total_and_count) {
    const stdfs::path ok = stdfs::path(ASTRALA_DATAOPS_FIXTURES) / "archive" / "attacks" / "ok.zip";
    const stdfs::path data = stdfs::path(ASTRALA_DATAOPS_FIXTURES) / ".." / ".." / ".." / ".." / ".test-data" / "port-u2" / ("dataops-" + std::to_string(::getpid()));
    std::error_code ec;
    stdfs::create_directories(data, ec);
    const Env env{data, db::kCoreSchemaVersion, "3.0.0"};
    REQUIRE(validate_zip(ok, env).has_value());
    auto member = validate_zip(ok, env, Limits{.max_member_bytes = 10});
    REQUIRE(!member.has_value());
    CHECK(member.error().message.find("larger than allowed") != std::string::npos);
    auto total = validate_zip(ok, env, Limits{.max_total_bytes = 10});
    REQUIRE(!total.has_value());
    CHECK(total.error().message.find("expands") != std::string::npos);
    auto count = validate_zip(ok, env, Limits{.max_members = 2});
    REQUIRE(!count.has_value());
    CHECK(count.error().message.find("too many") != std::string::npos);
    stdfs::remove_all(data, ec);
}
