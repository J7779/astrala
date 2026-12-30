// Port of tests/ui/test_ui_selftools.py (Playwright) onto the C++ CDP kit (uikit.hpp): management tools in local mode
// with a scripted fake model (the "custom" provider kind):
// * Settings -> Management tools at 1280 light and 390 dark: an area switch for the Code page agent reaches the API,
//   "Try it" runs a read tool and the activity list shows it; no console errors;
// * the Code page: with the Agents area on, the fake model calls astrala_agent_create then astrala_agent_update; the
//   first approval card is allowed (the agent is created), the second denied (unchanged).
// The scripted model is the SCRIPT part of cpp/tests/integration_suite/test_selftools_server.cpp (the C++ port of
// tests/integration/test_selftools_server.py start_scripted) on the HTTP kit's FakeHttpServer.
// Deliberate differences: screenshots go to the scratch folder.
#ifdef UI_HAVE_KIT
#include <optional>
#include <regex>

#include "kit/fake_http.hpp"
#include "ui2_support.hpp"

using namespace ui2;
namespace kit = astrala::kit;

namespace {

constexpr std::string_view MODEL = "custom-fake::scripted";
constexpr std::string_view SCRIPT = "SELFTOOLS-SCRIPT";

std::string content_of(const Json& m) {
    const Json& c = m["content"];
    if (!c.truthy()) return "";
    return c.is_string() ? c.str() : kit::py_str(c);
}

astrala::http::Response scripted(astrala::http::Request& q) {
    const std::string path = kit::path_of(q);
    if (q.method() == "GET") {
        if (path == "/v1/models")
            return kit::json_reply(Json::object({{"object", "list"}, {"data", Json(Json::Array{Json::object({{"id", "scripted"}, {"object", "model"}})})}}));
        return kit::json_reply(Json::object({{"error", "not found"}}), 404);
    }
    const std::string raw = kit::body_of(q);
    const Json body = Json::parse(raw.empty() ? std::string("{}") : raw).value_or(Json::object());
    const auto& msgs = body["messages"].items();
    long last_user = -1;
    for (std::size_t i = 0; i < msgs.size(); ++i)
        if (msgs[i]["role"].str() == "user") last_user = static_cast<long>(i);
    std::vector<std::string> results;
    for (std::size_t i = static_cast<std::size_t>(last_user + 1); i < msgs.size(); ++i)
        if (msgs[i]["role"].str() == "tool") results.push_back(content_of(msgs[i]));
    std::set<std::string> names;
    for (const auto& t : body["tools"].items()) names.insert(t["function"]["name"].str());
    const std::string last_text = last_user >= 0 ? content_of(msgs[static_cast<std::size_t>(last_user)]) : "";
    std::optional<std::pair<std::string, Json>> call;
    if (last_text.contains(SCRIPT)) {
        if (results.empty() && names.contains("astrala_agent_create")) {
            call = {"astrala_agent_create", Json::object({{"name", "Made by a tool"}, {"instructions", "Answer briefly."}})};
        } else if (results.size() == 1 && names.contains("astrala_agent_update")) {
            static const std::regex re(R"re("created":"([0-9a-f]+)")re");
            std::smatch m;
            if (std::regex_search(results[0], m, re))
                call = {"astrala_agent_update", Json::object({{"agent", m[1].str()}, {"changes", Json::object({{"description", "Updated by a tool"}})}})};
        }
    }
    std::string out;
    auto delta = [&](const Json& d, const Json& finish) {
        const Json chunk = Json::object({{"id", "x"}, {"object", "chat.completion.chunk"}, {"model", "scripted"},
                                         {"choices", Json(Json::Array{Json::object({{"index", 0}, {"delta", d}, {"finish_reason", finish}})})}});
        out += "data: " + astrala::python_json_dumps(chunk) + "\n\n";
    };
    if (call) {
        const Json tc = Json::object({{"index", 0}, {"id", std::format("call_{}", results.size())}, {"type", "function"},
                                      {"function", Json::object({{"name", call->first}, {"arguments", astrala::python_json_dumps(call->second)}})}});
        delta(Json::object({{"tool_calls", Json(Json::Array{tc})}}), Json());
        delta(Json::object(), Json("tool_calls"));
    } else {
        delta(Json::object({{"content", results.empty() ? "Hello." : "All done."}}), Json());
        delta(Json::object(), Json("stop"));
    }
    out += "data: [DONE]\n\n";
    return kit::raw_reply(out, "text/event-stream");
}

struct StWorld {
    std::uint16_t port = free_port();
    kit::FakeHttpServer fake{"scripted", scripted, port};
    Local l{"selftools-ui", Json::object({{"default_model", MODEL}, {"preload_on_open", false}}),
            Json::object({{"custom-fake", Json::object({{"kind", "custom"}, {"name", "Fake"}, {"url", std::format("http://127.0.0.1:{}", port)},
                                                        {"enabled", true}, {"api_key", "test-key"}})}})};
    bool ok = l.start();
};

StWorld& world() {
    static StWorld w;
    return w;
}

void open_page(Browser& b, int width, std::string_view scheme, std::string_view hash) {
    REQUIRE(b.new_page({.width = width, .height = 860, .scheme = std::string(scheme)}));
    REQUIRE(b.goto_url(world().l.srv.base() + "/?nosplash" + std::string(hash)));   // ui_common.goto
    REQUIRE(b.wait_visible("#app"));
}

void settings_section(int width, std::string_view scheme) {
    StWorld& w = world();
    REQUIRE(w.ok);
    Browser b;
    REQUIRE(b.ok());
    open_page(b, width, scheme, "#/code");
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('selftools'))");
    REQUIRE(b.wait_visible(".selftools-sec .selftools-levels"));
    CHECK(uikit::count_is([&] { return b.count_text(".selftools-sec", "Code page agent"); }, 1));
    CHECK(uikit::count_is([&] { return b.count_text(".selftools-sec", "Allow destructive tools over MCP"); }, 1));
    const std::string sel = ".selftools-sec select[aria-label='Models for the Code page agent']";
    CHECK(b.select_option(sel, "read"));
    b.wait_ms(500);
    CHECK_EQ(http(w.l.srv.port(), "GET", "/api/selftools/state").json()["prefs"]["app"]["models"].str(), std::string("read"));
    CHECK(b.select_option(sel, "off"));
    b.wait_ms(300);
    CHECK(b.select_option(".selftools-try select", "astrala_status"));
    CHECK(b.click_role("button", "Run", false, ".selftools-try"));
    REQUIRE(b.wait_visible(".selftools-out:not([hidden])"));
    CHECK(b.inner_text(".selftools-out").contains("\"mode\":\"local\""));
    CHECK(wait_has_text(b, ".selftools-audit code", "astrala_status"));
    (void)b.screenshot(shot(std::format("selftools-settings-{}-{}.png", width, scheme)));
    CHECK(no_horizontal_overflow(b));
    CHECK(report(b.errors()));
}

}   // namespace

TEST(ui_selftools_test_settings_section_1280_light) { settings_section(1280, "light"); }
TEST(ui_selftools_test_settings_section_390_dark) { settings_section(390, "dark"); }

TEST(ui_selftools_test_approval_card_for_a_management_tool_in_the_code_page) {
    StWorld& w = world();
    REQUIRE(w.ok);
    CHECK_EQ(http(w.l.srv.port(), "PUT", "/api/selftools/prefs", R"({"app": {"agents": "write"}})").status, 200);
    Browser b;
    REQUIRE(b.ok());
    open_page(b, 1280, "light", "#/code");
    REQUIRE(b.wait_visible("#composer-input"));
    CHECK(b.fill("#composer-input", SCRIPT));
    b.press("Enter");
    REQUIRE(b.wait_role("button", "Allow", true, {}, 30s));
    CHECK(b.count_text("body", "create agent 'Made by a tool'") >= 1);   // what will change is shown
    (void)b.screenshot(shot("selftools-approval-1280.png"));
    CHECK(b.click_role("button", "Allow", true));
    REQUIRE(b.wait_role("button", "Deny", true, {}, 30s));
    b.wait_ms(300);
    CHECK(b.click_js("[...document.querySelectorAll('button')].filter((e) => e.getClientRects().length && (e.getAttribute('aria-label') || [...e.childNodes]"
                     ".filter((n) => !(n.nodeType === 1 && n.getAttribute('aria-hidden') === 'true')).map((n) => n.textContent).join('')).trim() === 'Deny').pop()"));   // .last
    CHECK(b.wait_detached("#page-chat .streaming", 30s));
    Json made;
    for (const auto& a : http(w.l.srv.port(), "GET", "/api/agents").json()["agents"].items())
        if (a["name"].str() == "Made by a tool") {
            CHECK(made.is_null());
            made = a;
        }
    REQUIRE(!made.is_null());
    CHECK_EQ(http(w.l.srv.port(), "GET", "/api/agents/" + made["id"].str()).json()["description"].str(), std::string(""));   // the update was denied
    bool denied = false;
    for (const auto& r : http(w.l.srv.port(), "GET", "/api/selftools/audit").json()["rows"].items())
        if (r["tool"].str() == "astrala_agent_update" && r["outcome"].str() == "denied") denied = true;
    CHECK(denied);
    CHECK(report(b.errors()));
}
#endif
