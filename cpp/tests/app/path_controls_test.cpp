// Control characters in request paths (builder finalize, 2026-12-10). The HTTP parser keeps decoded control characters
// other than NUL in the path (http/parser.hpp normalize_path_flagged), so everything that echoes a path must escape
// them: a log line stays one line (text: \r \n \xNN escapes; JSON: one JSON object per line), no header carries a
// raw CR or LF (redirect targets are percent-encoded, header values with controls are refused), and the error page
// and JSON bodies quote them.
#include <filesystem>
#include <format>

#include "astrala/app/store_impl.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/log.hpp"
#include "astrala/base/text.hpp"
#include "astrala/http/response.hpp"
#include "astrala/http/router.hpp"
#include "internal.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using namespace astrala::app;
using astrala::testing::TestApp;

namespace {

constexpr PolicyRule kEchoPolicy[] = {{methods(Method::get), R"(^/api/echo/[^/]+$)", Role::public_}};
const Feature& echo_feature() {
    static const Feature f{
        .name = "echo", .order = 100, .policy = kEchoPolicy, .schema = {},
        .install = [](Routes& routes, Services& svc) -> Status {
            return routes.get("/api/echo/{name}", [&svc](Context& ctx) -> HandlerResult {
                svc.log().write(LogLevel::warning, "astrala.test", std::format("echo {}", ctx.path()));
                return Reply(JsonReply{Json::object({{"path", Json(std::string(ctx.path()))}}), 200, {}});
            });
        },
        .startup = {}, .shutdown = {}, .maintenance = {},
    };
    return f;
}

struct Capture {
    std::string file;
    log::Options saved = log::options();
    Capture(std::string path, log::Format format) : file(std::move(path)) {
        std::error_code ec;
        std::filesystem::remove(file, ec);
        log::Options o = saved;
        o.to_stderr = false;
        o.file = file;
        o.min_level = log::Level::debug;
        o.format = format;
        log::configure(o);
    }
    ~Capture() { log::configure(saved); }
    [[nodiscard]] std::string text() const { return fs::read_file(file, 1 << 22).value_or(""); }
};

AccessLog& access_of(TestApp& app) { return dynamic_cast<ServicesImpl&>(app.services()).access_log(); }

// Every line of a captured log: no line may start with text an attacker put after a CR or LF.
bool lines_are_clean(const std::string& text, bool json) {
    for (auto line : text::split(text, '\n')) {
        if (line.empty()) continue;
        if (json) {
            if (!Json::parse(line)) return false;
        } else if (!(line.starts_with("DEBUG:") || line.starts_with("INFO:") || line.starts_with("WARNING:") || line.starts_with("ERROR:") ||
                     line.starts_with("CRITICAL:"))) {
            return false;
        }
        if (line.find('\r') != std::string_view::npos) return false;
    }
    return true;
}

constexpr std::string_view kEvil = "/api/echo/a%0D%0AINFO:%20forged%20line%0Ax%09%1B[31m";
constexpr std::string_view kEvilMissing = "/nothing%0D%0ASet-Cookie:%20pwn=1%0D%0A";

}   // namespace

TEST(path_controls_are_kept_and_escaped_in_text_logs) {
    TestApp app({.features = {&echo_feature()}, .name = "path_controls_text"});
    REQUIRE(app.ok());
    Capture cap(app.folder() + "/text.log", log::Format::text);
    auto r = app.get(kEvil);
    REQUIRE(r.status == 200);
    CHECK_EQ(r.jstr("path"), std::string("/api/echo/a\r\nINFO: forged line\nx\t\x1b[31m"));   // kept decoded (Starlette)
    for (const auto& [k, v] : r.headers) {
        CHECK(k.find("forged") == std::string::npos);
        CHECK(v.find('\r') == std::string::npos && v.find('\n') == std::string::npos);
    }
    auto miss = app.get(kEvilMissing, "Accept: text/html\r\n");
    CHECK_EQ(miss.status, 404);
    CHECK(miss.headers_named("set-cookie").empty() || miss.header("set-cookie").find("pwn") == std::string::npos);
    CHECK(miss.body.find("Set-Cookie: pwn") == std::string::npos);
    access_of(app).flush_for_test();
    const std::string text = cap.text();
    CHECK(lines_are_clean(text, false));
    CHECK(text.find("echo /api/echo/a\\r\\nINFO: forged line\\nx\\t\\x1B[31m") != std::string::npos);
    CHECK(text.find('\x1b') == std::string::npos);
}

TEST(path_controls_are_escaped_in_json_logs) {
    TestApp app({.features = {&echo_feature()}, .name = "path_controls_json"});
    REQUIRE(app.ok());
    Capture cap(app.folder() + "/json.log", log::Format::json);
    CHECK_EQ(app.get(kEvil).status, 200);
    CHECK_EQ(app.get(kEvilMissing).status, 404);
    access_of(app).flush_for_test();
    const std::string text = cap.text();
    CHECK(!text.empty());
    CHECK(lines_are_clean(text, true));
    bool found = false;
    for (auto line : text::split(text, '\n')) {
        auto j = Json::parse(line);
        if (j && (*j)["msg"].string_or("") == "echo /api/echo/a\r\nINFO: forged line\nx\t\x1b[31m") found = true;
    }
    CHECK(found);
}

TEST(path_controls_never_reach_a_header) {
    // Redirect targets built from a path are percent-encoded (trailing-slash and token redirects use encode_path).
    CHECK_EQ(http::encode_path("/a\r\nSet-Cookie: x=1"), std::string("/a%0D%0ASet-Cookie:%20x=1"));
    CHECK_EQ(http::encode_path("/b\x7f\x01"), std::string("/b%7F%01"));
    // A header value with CR, LF or another control is refused, so no handler can split a response by mistake.
    http::Response resp = http::Response::text("x", 200);
    CHECK(!resp.try_header("X-Path", "/a\r\nSet-Cookie: x=1", false).has_value());
    CHECK(!resp.try_header("Location", "/a\nb", false).has_value());
    CHECK(resp.try_header("X-Path", "/a%0D%0Ab", false).has_value());
}
