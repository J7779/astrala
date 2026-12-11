// Core item 31 follow-up (2026-12-09): the /v1 gate (v1_principal) refuses an in-process run principal (Via::run) for
// every state-changing method with feat_auth's CSRF answer (403 "CSRF token missing or invalid."), as
// AuthCore::check_csrf_parts does; a session or a read passes that step. A run never arrives over HTTP (the pipeline
// drops one), so the test swaps the principal into the handler's context.
#include <format>

#include "astrala/app/feature.hpp"
#include "astrala/feat_apicompat/apicompat.hpp"
#include "support.hpp"
#include "test.hpp"

using namespace astrala;
using testing::TestApp;
using testing::TestAppOptions;

namespace {

// The request's context with another principal in place of whoever the pipeline found.
class AsPrincipal final : public app::Context {
public:
    AsPrincipal(app::Context& inner, app::Principal p) : in_(inner), p_(std::move(p)) {}
    std::string_view method() const noexcept override { return in_.method(); }
    std::string_view path() const noexcept override { return in_.path(); }
    std::string_view raw_query() const noexcept override { return in_.raw_query(); }
    std::optional<std::string_view> header(std::string_view n) const noexcept override { return in_.header(n); }
    std::optional<std::string_view> cookie(std::string_view n) const noexcept override { return in_.cookie(n); }
    std::string_view client_ip() const noexcept override { return in_.client_ip(); }
    bool is_https() const noexcept override { return in_.is_https(); }
    std::string_view listener() const noexcept override { return in_.listener(); }
    const http::Request& raw() const noexcept override { return in_.raw(); }
    std::string_view path_param(std::string_view n) const noexcept override { return in_.path_param(n); }
    std::optional<std::string_view> query(std::string_view n) const noexcept override { return in_.query(n); }
    std::expected<std::optional<std::int64_t>, app::HttpError> query_int(std::string_view n) const override { return in_.query_int(n); }
    std::expected<std::optional<double>, app::HttpError> query_float(std::string_view n) const override { return in_.query_float(n); }
    std::expected<std::optional<bool>, app::HttpError> query_bool(std::string_view n) const override { return in_.query_bool(n); }
    std::expected<std::int64_t, app::HttpError> path_int(std::string_view n) const override { return in_.path_int(n); }
    std::expected<Json, app::HttpError> json_object() override { return in_.json_object(); }
    std::expected<Json, app::HttpError> json_any() override { return in_.json_any(); }
    std::expected<std::string, app::HttpError> bytes(std::size_t limit) override { return in_.bytes(limit); }
    std::expected<Form, app::HttpError> form(std::span<const std::string_view> f, std::size_t limit) override { return in_.form(f, limit); }
    const app::Principal* principal() const noexcept override { return &p_; }
    const app::Principal& me() const noexcept override { return p_; }
    std::string_view uid() const noexcept override { return p_.id; }
    std::string_view csp_nonce() const noexcept override { return in_.csp_nonce(); }
    void set_frame_ancestors(std::string v) override { in_.set_frame_ancestors(std::move(v)); }
    void add_response_header(std::string n, std::string v) override { in_.add_response_header(std::move(n), std::move(v)); }
    app::Services& services() const noexcept override { return in_.services(); }

private:
    app::Context& in_;
    app::Principal p_;
};

app::Principal admin(app::Via via) {
    app::Principal p;
    p.id = "admin1";
    p.role = app::Role::admin;
    p.via = via;
    return p;
}

// /test/v1/{via} (GET, POST, DELETE): the /v1 gate alone, as admin1 with the given kind of principal.
const app::Feature& probe_feature() {
    static const app::Feature f = [] {
        app::Feature x;
        x.name = "test_v1_gate_probe";
        x.order = 200;
        x.install = [](app::Routes& routes, app::Services&) -> Status {
            auto handler = [](app::Context& ctx) -> app::HandlerResult {
                AsPrincipal as(ctx, admin(ctx.path_param("via") == "run" ? app::Via::run : app::Via::session));
                auto who = feat_apicompat::v1_principal(as, nullptr);
                if (!who) return std::unexpected(who.error());
                return app::Reply(app::JsonReply{Json::object({{"ok", true}, {"via", std::string(app::via_name(who->principal.via))}}), 200, {}});
            };
            if (auto s = routes.get("/test/v1/{via}", handler); !s) return s;
            if (auto s = routes.post("/test/v1/{via}", handler); !s) return s;
            return routes.del("/test/v1/{via}", handler);
        };
        return x;
    }();
    return f;
}

}   // namespace

TEST(v1_gate_refuses_a_run_principal_for_writes) {
    TestAppOptions o;
    o.mode = "server";
    o.principal = admin(app::Via::session);
    o.features = {&probe_feature()};
    o.scratch = std::string(ASTRALA_APP_ROOT) + "/.test-data/cpp-mcpfix/apicompat";
    o.name = "viarun";
    TestApp app(std::move(o));
    REQUIRE(app.ok());
    constexpr std::string_view csrf = "X-Requested-With: astrala\r\n";
    for (auto method : {"POST", "DELETE"}) {
        auto r = std::string_view(method) == "POST" ? app.post("/test/v1/run", "{}", csrf) : app.del("/test/v1/run", csrf);
        CHECK_EQ(r.status, 403);
        CHECK_EQ(r.jstr("detail"), std::string("CSRF token missing or invalid."));
        // Control: a session principal passes the same step (the stand-in auth accepts its CSRF token).
        auto s = std::string_view(method) == "POST" ? app.post("/test/v1/session", "{}", csrf) : app.del("/test/v1/session", csrf);
        CHECK_EQ(s.status, 200);
    }
    // A read is not a state change.
    auto read = app.get("/test/v1/run");
    CHECK_EQ(read.status, 200);
    CHECK_EQ(read.jstr("via"), std::string("run"));
}
