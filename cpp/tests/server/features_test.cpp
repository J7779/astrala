// WP-01 item 29: the server must start, serve and stop with ANY one feature package left out, so a package whose
// start-up depends on another package's optional service can never crash it. Runs over the feature table generated
// for this build (the same astrala::server::linked_features() astrala-server uses).
#include <array>
#include <deque>
#include <format>
#include <set>
#include <string>
#include <vector>

#include "astrala/app/feature.hpp"
#include "support.hpp"
#include "test.hpp"

namespace astrala::server {
std::vector<const astrala::app::Feature*> linked_features();
}

using astrala::Json;
using astrala::testing::TestApp;

namespace {
void start_and_probe(const std::vector<const astrala::app::Feature*>& features, const std::string& label, const std::string& mode) {
    const Json cfg = mode == "server"
                         ? Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}})
                         : Json::object();
    TestApp app({.features = features, .mode = mode, .config = cfg, .name = "without-" + label});
    if (!app.ok()) {
        ::astrala::test::report("start", std::format("without {} ({}): {}", label, mode, app.error()), std::source_location::current());
        return;
    }
    CHECK_EQ(app.get("/healthz").status, 200);
    CHECK_EQ(app.get("/readyz").status, 200);
    const auto status = app.get("/api/status");
    CHECK(status.status == 200 || status.status == 401);
    const Json report = status.json()["features"];
    if (report.is_object() && report["errors"].is_object() && !report["errors"].members().empty())
        std::fputs(std::format("  note: without {} ({}): feature errors {}\n", label, mode, report["errors"].dump()).c_str(), stderr);
}
}   // namespace

TEST(server_starts_with_each_feature_left_out) {
    const auto all = astrala::server::linked_features();
    std::set<std::string> names;
    for (const auto* f : all) names.emplace(f->name);
    std::fputs(std::format("  {} features in this build\n", all.size()).c_str(), stderr);
    start_and_probe(all, "nothing", "local");
    for (const auto* skip : all) {
        std::vector<const astrala::app::Feature*> rest;
        for (const auto* f : all) {
            if (f != skip) rest.push_back(f);
        }
        start_and_probe(rest, std::string(skip->name), "local");
    }
}

TEST(server_starts_with_each_feature_alone) {
    // The other direction: one package with every other optional service absent (local and server mode).
    for (const auto* only : astrala::server::linked_features()) {
        start_and_probe({only}, "all-but-" + std::string(only->name), "local");
        start_and_probe({only}, "all-but-" + std::string(only->name) + "-srv", "server");
    }
}

// Item 33: with EVERY linked feature marked critical, leaving out any one feature must not stop the server (local
// and server mode), once each feature names what it cannot work without in Feature::needs. Pass 1 finds the
// features that fail without the left-out one (printed: those must declare `needs`); pass 2 sets exactly that need
// on a copy and requires the server to serve.
TEST(leaving_out_a_package_never_trips_a_critical_feature) {
    const auto all = astrala::server::linked_features();
    std::deque<std::array<std::string_view, 1>> need_storage;
    auto critical_copies = [&](const astrala::app::Feature* skip, const std::vector<std::string>& needers, std::string_view need) {
        std::vector<astrala::app::Feature> out;
        for (const auto* f : all) {
            if (f == skip) continue;
            astrala::app::Feature c = *f;
            c.critical = true;
            if (std::ranges::find(needers, c.name) != needers.end()) {
                need_storage.push_back({need});
                c.needs = need_storage.back();
            }
            out.push_back(std::move(c));
        }
        return out;
    };
    auto pointers = [](const std::vector<astrala::app::Feature>& v) {
        std::vector<const astrala::app::Feature*> p;
        for (const auto& f : v) p.push_back(&f);
        return p;
    };
    std::string needed;
    for (const std::string mode : {"local", "server"}) {
        const Json cfg = mode == "server"
                             ? Json::object({{"mode", "server"}, {"server", Json::object({{"allow_insecure_http", true}})}})
                             : Json::object();
        auto start = [&](const std::vector<astrala::app::Feature>& copies, const std::string& label) {
            return std::make_unique<TestApp>(astrala::testing::TestAppOptions{.features = pointers(copies), .mode = mode, .config = cfg,
                                                              .name = std::format("crit-{}-{}", mode, label)});
        };
        {
            const auto copies = critical_copies(nullptr, {}, {});
            auto app = start(copies, "all");
            REQUIRE(app->ok());
            if (app->get("/healthz").status != 200)
                ::astrala::test::report("all features, all critical", app->get("/healthz").body, std::source_location::current());
        }
        for (const auto* skip : all) {
            const auto copies = critical_copies(skip, {}, {});
            auto app = start(copies, std::string(skip->name));
            REQUIRE(app->ok());
            if (app->get("/healthz").status == 200) continue;
            const auto errors = app->app().feature_report().errors;
            app.reset();
            std::vector<std::string> failing;
            for (const auto& [name, why] : errors) {
                needed += std::format("  ({}) {} needs {}: {}\n", mode, name, skip->name, why);
                failing.push_back(name);
            }
            // Pass 2: with the need declared on every feature that failed, the same build serves.
            const auto fixed = critical_copies(skip, failing, skip->name);
            auto again = start(fixed, std::format("needs-{}", skip->name));
            REQUIRE(again->ok());
            if (again->get("/healthz").status != 200)
                ::astrala::test::report("still refusing", std::format("({}) without {}, needs declared: {}", mode, skip->name,
                                                                       again->get("/healthz").body),
                                        std::source_location::current());
        }
    }
    std::fputs(std::format("  features that must declare Feature::needs:\n{}", needed.empty() ? "  (none)\n" : needed).c_str(), stderr);
}

ASTRALA_TEST_MAIN
