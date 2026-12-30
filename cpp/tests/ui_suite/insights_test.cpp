// Port of tests/ui/test_ui_insights.py (Playwright) onto the C++ CDP kit (uikit.hpp).
// Deliberate differences: client.Client.chat is a plain POST /api/chat read to the end (tools are off, so no
// permission prompts arrive); watch()'s "only /static/locales/ 404s" exemption is kept as in Python.
#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <string>

#include "test.hpp"
#include "uikit.hpp"

using namespace uikit;

namespace {

constexpr std::string_view kFake = "ollama::fake-native";
constexpr std::array<std::string_view, 6> kTabs{"overview", "performance", "usage", "cost", "system", "alerts"};

Json settings() { return Json::object({{"default_model", kFake}, {"tools_enabled", false}, {"preload_on_open", false}}); }

// watch(): console errors and page errors; "Failed to load resource" lines are forgiven only when every failed
// response was under /static/locales/.
std::vector<std::string> real_errors(Browser& b) {
    bool only_locales = true, any_bad = false;
    std::vector<std::string> out;
    for (const auto& e : b.errors()) {
        if (e.starts_with("Failed to load resource")) {
            any_bad = true;
            if (!e.contains("/static/locales/")) only_locales = false;
        }
    }
    for (const auto& e : b.errors())
        if (!(any_bad && only_locales && e.starts_with("Failed to load resource"))) out.push_back(e);
    for (const auto& e : out) std::fputs(std::format("  error: {}\n", e).c_str(), stderr);
    return out;
}

void open_tabs(const Server& srv, int width, std::string_view scheme, bool with_data) {
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = width, .height = width > 500 ? 900 : 844, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/analytics"));
    REQUIRE(b.wait_visible("#page-analytics:not([hidden]) .tabs .tab", 10s));
    for (const auto name : kTabs) {
        CHECK(b.click(std::format("#page-analytics .tab[data-id='{}']", name)));
        CHECK(b.wait_js("!document.querySelector('#page-analytics .ins-loading')", 10s));
        b.wait_ms(300);
        std::string body = b.inner_text("#page-analytics .analytics");
        const bool filled = body.find_first_not_of(" \n\t") != std::string::npos;
        if (!filled) std::fputs(std::format("  tab {} is empty\n", name).c_str(), stderr);
        CHECK(filled);
        const int failed = static_cast<int>(b.eval("[...document.querySelectorAll('#page-analytics .analytics .empty .ms')]"
                                                   ".filter((e) => e.textContent.includes('error')).length").int_or(0));
        if (failed != 0) std::fputs(std::format("  {} failed to load\n", name).c_str(), stderr);
        CHECK(failed == 0);
        if (with_data && name == "performance") CHECK(b.count("#page-analytics .chart-box svg.chart rect") > 3);
        if (with_data && name == "usage") {
            CHECK(b.count("svg.chart.heat rect[fill='var(--chart-1)']") >= 1);
            CHECK(b.click("#page-analytics .seg button", "Provider"));
            b.wait_ms(300);
            CHECK(b.count(".ins-table tbody tr") >= 1);
        }
        if (name == "cost") CHECK(uikit::count_is([&] { return b.count_text("body", "Estimates, not measurements."); }, 1));
        if (name == "system") {
            CHECK(b.wait_visible(".live-grid .kpi", 6s));
            CHECK(uikit::count_is([&] { return b.count(".live-grid .kpi"); }, 5));
        }
    }
    // live polling stops once the System tab is left
    CHECK(b.click("#page-analytics .tab[data-id='system']"));
    CHECK(b.wait_visible(".live-grid .kpi", 6s));
    CHECK(b.click("#page-analytics .tab[data-id='alerts']"));
    b.wait_ms(300);
    b.enable_network();
    const auto before = b.requests().size();
    b.wait_ms(4500);
    int polled = 0;
    const auto all = b.requests();
    for (std::size_t i = before; i < all.size(); ++i) polled += all[i].first.contains("/api/insights/live") ? 1 : 0;
    if (polled != 0) std::fputs("  the live dashboard kept polling after its tab was left\n", stderr);
    CHECK(polled == 0);
    CHECK(real_errors(b).empty());
}

void tabs(int width, std::string_view scheme, bool with_data) {
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama("ollama", po), lmstudio("lmstudio", pl);
    REQUIRE(ollama.ok() && lmstudio.ok());
    Server srv(make_data(std::format("insights-ui-{}-{}-{}", with_data ? "data" : "empty", width, scheme), settings(),
                         fake_provider_config(po, pl)));
    REQUIRE(srv.start());
    if (with_data)
        for (int i = 0; i < 2; ++i) {
            const Reply r = http(srv.port(), "POST", "/api/chat",
                                 Json::object({{"request_id", std::format("insights{}{}", i, width)}, {"model", kFake},
                                               {"messages", Json(Json::Array{Json::object({{"role", "user"}, {"content", std::format("hello {}", i)}})})}}).dump(),
                                 {}, 60s);
            CHECK_EQ(r.status, 200);
        }
    open_tabs(srv, width, scheme, with_data);
}

}   // namespace

TEST(test_insights_tabs_with_data_1280_light) { tabs(1280, "light", true); }
TEST(test_insights_tabs_with_data_1280_dark) { tabs(1280, "dark", true); }
TEST(test_insights_tabs_with_data_390_light) { tabs(390, "light", true); }
TEST(test_insights_tabs_with_data_390_dark) { tabs(390, "dark", true); }
TEST(test_insights_tabs_without_data_1280_dark) { tabs(1280, "dark", false); }
TEST(test_insights_tabs_without_data_390_light) { tabs(390, "light", false); }

TEST(test_alert_banner_and_alert_form) {
    const std::uint16_t po = free_port(), pl = free_port();
    FakeBackend ollama("ollama", po), lmstudio("lmstudio", pl);
    REQUIRE(ollama.ok() && lmstudio.ok());
    Server srv(make_data("insights-ui-alerts", settings(), fake_provider_config(po, pl)));
    REQUIRE(srv.start());
    (void)http(srv.port(), "POST", "/api/insights/alerts", R"({"kind": "disk_free_below", "threshold": 100000})");
    Browser b;
    REQUIRE(b.ok());
    REQUIRE(b.new_page({.width = 1280, .height = 900, .nosplash_script = false}));
    REQUIRE(b.goto_url(srv.base() + "/?nosplash#/analytics"));
    REQUIRE(b.wait_visible("#page-analytics .tab[data-id='alerts']"));
    CHECK(b.click("#page-analytics .tab[data-id='alerts']"));
    CHECK(b.click_role("button", "Check now"));
    CHECK(b.wait_visible(".ins-banner", 8s));
    std::string banner = b.inner_text(".ins-banner");
    std::ranges::transform(banner, banner.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    CHECK(banner.contains("alert"));
    CHECK_EQ(b.eval("[...document.querySelectorAll('.alert-row .chip')].filter((e) => e.innerText.includes('firing')).length").int_or(0), 1);
    CHECK(b.fill(".alert-form input[aria-label='Threshold']", "90"));
    CHECK(b.select_option(".alert-form select", "error_rate_above"));
    CHECK(b.click(".alert-form button", "Add"));
    CHECK(b.wait_js("document.querySelectorAll('.alert-row').length === 2", 8s));
    CHECK(b.click("button", "Generate now"));
    CHECK(b.wait_text("astrala-report-manual", 8s));
    CHECK(real_errors(b).empty());
}
