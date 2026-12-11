// WP-19: chat-template preview. Every render runs in WP-25's `template` helper under the real ProcessHelperHost
// (sandbox-exec, no network) with the repository's .venv Python; the hostile templates of fixtures/templates.json
// (frozen; written once from the Python reference astrala/modelsx.py render_template) are refused or cut off with Python's
// text, and this process renders the next template normally afterwards.
#include <chrono>
#include <format>

#include "astrala/feat_helpers/host.hpp"
#include "astrala/feat_modelsx/tools.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::feat_modelsx;

namespace {

std::unique_ptr<feat_helpers::ProcessHelperHost> make_host(const std::string& name) {
    const auto base = wp19::scratch(name);
    feat_helpers::HostOptions o;
    o.root = wp19::repo();
    o.logs = base / "logs";
    (void)fs::create_directories(o.logs, 0700);
    o.work = base / "work";
    o.helpers_dir = WP19_HELPERS_DIR;   // the C++ `template` helper of this build
    o.read_environment = false;
    o.sandbox = true;
    return std::make_unique<feat_helpers::ProcessHelperHost>(std::move(o));
}

Json cases() {
    auto raw = fs::read_file(std::filesystem::path(WP19_FIXTURES) / "templates.json", 1U << 20U);
    if (!raw) return Json::object();
    auto j = Json::parse(*raw);
    return j ? *j : Json::object();
}

constexpr std::string_view kStopped = "The template needed more than 5 s or too much memory and was stopped.";
constexpr std::string_view kTookLonger = "The template took longer than 5 s to render and was stopped.";

}   // namespace

TEST(template_hostile_cases_match_python) {
    auto host = make_host("tpl-hostile");
    const Json all = cases();
    REQUIRE(all.size() >= 20U);
    for (const auto& [name, c] : all.members()) {
        RenderRequest rq;
        rq.template_text = c["template"].str();
        const auto t0 = std::chrono::steady_clock::now();
        auto r = render_template(*host, rq);
        const auto secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        CHECK(secs < 12.0);
        if (c.contains("text")) {
            if (!r) ::astrala::test::report("render", std::format("{}: {}", name, r.error().message), std::source_location::current());
            else CHECK_EQ(*r, c["text"].str());
            continue;
        }
        if (r) {
            ::astrala::test::report("refused", std::format("{} rendered: {}", name, r->substr(0, 200)), std::source_location::current());
            continue;
        }
        CHECK_EQ(r.error().status, 400);
        const std::string want = c["error"].str();
        // A process stopped for time or memory: Python reports either text depending on which limit hit first.
        const bool stopped_ok = (want == kStopped || want == kTookLonger) && (r.error().message == kStopped || r.error().message == kTookLonger);
        if (!stopped_ok && r.error().message != want)
            ::astrala::test::report("text", std::format("{}: C++ [{}] vs Python [{}]", name, r.error().message, want), std::source_location::current());
    }
    // The server process is unaffected: the next ordinary render works.
    RenderRequest ok;
    ok.template_text = all["chatml"]["template"].str();
    auto again = render_template(*host, ok);
    CHECK(again.has_value());
    if (again) CHECK(again->ends_with("<|im_start|>assistant\n"));
}

TEST(template_limits_before_any_process) {
    auto host = make_host("tpl-limits");
    RenderRequest rq;
    rq.template_text = std::string(kMaxTemplateChars + 1, 'x');
    auto r = render_template(*host, rq);
    REQUIRE(!r);
    CHECK_EQ(r.error().message, "The template is too long.");
    rq.template_text = std::string(kMaxTemplateChars, 'x');   // exactly at the limit: rendered (plain text)
    auto r2 = render_template(*host, rq);
    CHECK(r2.has_value());
    rq.template_text = "{{ messages|length }}";
    rq.messages = Json::array();
    for (int i = 0; i < 50; ++i) rq.messages.push_back(Json::object({{"role", "user"}, {"content", std::string(100'000, 'a')}}));
    auto r3 = render_template(*host, rq);
    REQUIRE(!r3);
    CHECK_EQ(r3.error().message, "The messages are too long.");
    rq.messages = Json::array();
    rq.messages.push_back(Json::object({{"role", "user"}, {"content", "hi"}}));
    rq.add_generation_prompt = false;
    rq.template_text = "{{ messages[0].content }}{{ add_generation_prompt }}";
    auto r4 = render_template(*host, rq);
    REQUIRE(r4.has_value());
    CHECK_EQ(*r4, "hiFalse");
}
