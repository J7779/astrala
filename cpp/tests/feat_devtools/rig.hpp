// WP-16 test rig: scratch folders under .test-data/cpp-wp16/<build>/, a git for building test repositories (run with
// the hardened environment, only inside scratch), and an application whose caller is chosen per request.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/app/feature.hpp"
#include "astrala/app/pipeline.hpp"
#include "astrala/app/principal.hpp"
#include "astrala/base/json.hpp"
#include "support.hpp"

namespace wp16 {

namespace stdfs = std::filesystem;
using astrala::Json;

// A fresh, empty folder <scratch>/<name>-<pid>-<n> (realpath).
[[nodiscard]] stdfs::path fresh(std::string_view name);
// The scratch HOME every git child sees in tests (an empty global config); set once per process.
void isolate_home();
// Runs the system git for test SETUP only (hardened environment, scratch cwd; aborts on a path outside scratch).
std::string sh_git(const stdfs::path& cwd, const std::vector<std::string>& args, int* code = nullptr);
void write(const stdfs::path& p, std::string_view text);
[[nodiscard]] std::string slurp(const stdfs::path& p);
[[nodiscard]] bool present(const stdfs::path& p);
// A repository with one commit of a.txt ("one\ntwo\nthree\n").
[[nodiscard]] stdfs::path make_repo(std::string_view name);

// Principals used by the route tests.
[[nodiscard]] astrala::app::Principal person(std::string id, astrala::app::Role role,
                                             astrala::app::Via via = astrala::app::Via::session);

// The application with feat_devtools; in server mode the header "X-As: <id>" picks the caller from `people`
// (no header: anonymous).
class DevApp {
public:
    struct Options {
        std::string mode = "server";
        std::vector<astrala::app::Principal> people;
        std::vector<const astrala::app::Feature*> extra;
    };
    explicit DevApp(Options options);
    ~DevApp();
    DevApp(const DevApp&) = delete;
    DevApp& operator=(const DevApp&) = delete;
    [[nodiscard]] bool ok() const noexcept { return app_ != nullptr; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] astrala::app::Services& services() { return app_->services(); }
    [[nodiscard]] const stdfs::path& folder() const noexcept { return folder_; }
    [[nodiscard]] stdfs::path data() const { return folder_ / "data"; }
    astrala::testing::HttpReply call(std::string_view as, std::string_view method, std::string_view target,
                                     std::string_view body = {});

private:
    std::unique_ptr<astrala::app::Feature> auth_;
    std::unique_ptr<astrala::app::Application> app_;
    stdfs::path folder_;
    std::string error_;
    std::uint16_t port_ = 0;
};

}   // namespace wp16
