// Feature registration. CONTRACT header (lead): the C++ form of astrala/features/__init__.py (POLICY, SCHEMA,
// install, startup, shutdown, maintenance). Every package that serves routes provides one or more Features from its
// own library `cpp/src/feat_<name>/` through ONE function in its `register.cpp`:
//
//     // cpp/src/feat_imagegen/register.cpp
//     const astrala::app::Feature& astrala_feature_imagegen();      // declared by the generated table
//
// The astrala-server target (WP-01) globs the cpp/src/feat_*/ folders, generates a table that calls each
// astrala_feature_<folder>() and links every astrala_feat_* library: adding a feature never edits a shared file.
// A package whose library registers several Python modules returns a FeatureSet instead (astrala_features_<folder>).
// See cpp/docs/ARCHITECTURE.md §5.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/app/context.hpp"
#include "astrala/app/policy.hpp"
#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::app {

class Services;

// Options of one route.
struct RouteOptions {
    bool stream = false;            // the handler may return a StreamReply (no gzip, no Content-Length)
    std::size_t max_body = 0;       // 0 = the pipeline's limit; otherwise a smaller cap for this route
    // Added 2026-12-09: the handler reads the body as a stream (ctx.request().save_body_to_temp / read_body), never
    // buffered whole; the cap (min of the caller's cap and max_body) is enforced while reading (413 at the cap).
    bool streaming_body = false;
    // Added 2026-12-09: the 413 text when THIS route's max_body is the cap that was hit (Python routes: "Too large:
    // the limit is N MB."); answered as {"detail": text}. Empty = the generic body-limit answer. The caller's own cap
    // (anonymous 1 MB, max_body_mb) keeps the generic answer, as Python's BodyLimitMiddleware.
    std::string_view too_large_message;
};

// Where a feature adds its routes. Path templates use FastAPI syntax: "/api/chats/{chat_id}/meta",
// "/files/{path:path}" (catch-all). Literal segments win over parameters; otherwise registration order.
class Routes {
public:
    Routes() = default;
    Routes(const Routes&) = delete;
    Routes& operator=(const Routes&) = delete;
    virtual ~Routes() = default;

    // "conflict" when the same method and template is already registered; "invalid" for a malformed template.
    [[nodiscard]] virtual Status add(MethodSet methods, std::string_view path_template, Handler handler,
                                     RouteOptions options = {}) = 0;
    [[nodiscard]] Status get(std::string_view path, Handler h, RouteOptions o = {}) { return add(methods(Method::get), path, std::move(h), o); }
    [[nodiscard]] Status post(std::string_view path, Handler h, RouteOptions o = {}) { return add(methods(Method::post), path, std::move(h), o); }
    [[nodiscard]] Status put(std::string_view path, Handler h, RouteOptions o = {}) { return add(methods(Method::put), path, std::move(h), o); }
    [[nodiscard]] Status del(std::string_view path, Handler h, RouteOptions o = {}) { return add(methods(Method::del), path, std::move(h), o); }
    [[nodiscard]] Status patch(std::string_view path, Handler h, RouteOptions o = {}) { return add(methods(Method::patch), path, std::move(h), o); }
};

// One idempotent schema step, run at every start in feature order (feature SCHEMA strings, copied verbatim from the
// Python module). `sql` may hold several statements (sqlite3.executescript semantics). When `add_column` is set the
// step is "ALTER TABLE <table> ADD COLUMN <column> <type>" applied only if the column is missing.
struct SchemaStep {
    std::string_view sql;
    std::string_view add_column_table;      // empty unless this is a column-adding step
    std::string_view add_column_name;
    std::string_view add_column_type;
};

using InstallFn = std::function<Status(Routes& routes, Services& services)>;
using HookFn = std::function<Status(Services& services)>;
using MaintenanceFn = std::function<Json(Services& services)>;   // result stored under status "feature_maintenance"

struct Feature {
    std::string_view name;                  // the Python module name ("imagegen"); unique
    int order = 0;                          // ARCHITECTURE §5: core 0..99, features 100 + features.MODULES index
    std::span<const PolicyRule> policy;     // appended to the table in feature order (existing rules win)
    std::span<const SchemaStep> schema;
    InstallFn install;                      // required: add routes, read config
    HookFn startup;                         // optional: providers, agent loop and tools exist now; start loops
    HookFn shutdown;                        // optional: called in reverse order
    MaintenanceFn maintenance;              // optional: daily, on the maintenance thread (blocking is fine)
    // ---- added 2026-12-09 (item 33; additive, at the end: every feature library must be rebuilt) -----------------
    // A feature the server must not run without (sign-in, licence gate, guardrails, anything that registers a guard,
    // a request / response gate or a before-start / before-seat check). If its policy rows, schema, install or
    // startup fail (an error, any exception), the server still starts so the owner can see why, but answers 503
    // "Astrala could not start a required part: <name>. See the log." to everything except /healthz and /readyz
    // (both 503, not ready) and, in local mode, /api/status (features.errors); in-process dispatch is refused and no
    // feature startup (runs, schedules, triggers, model preload) runs. A crash in a hook ends the process (crash
    // reporter), which is closed too. core.md "Item 33".
    bool critical = false;
    // Features this one cannot work without. One that is not in this build at all is a build choice, not a failure:
    // the feature is then not installed ("install: needs feature \"x\", which is not in this build" in
    // features.errors) and, even when critical, does not stop the server. A need that IS in the build but failed is
    // not excused: the dependent's own install decides.
    std::span<const std::string_view> needs = {};
};

// Several features from one library (e.g. WP-10 registers "media" and "apicompat").
using FeatureSet = std::span<const Feature* const>;

// What the startup sequence reports at /api/status → "features".
struct FeatureReport {
    std::vector<std::string> loaded;
    std::vector<std::pair<std::string, std::string>> errors;   // name -> "<hook>: <message>"
    [[nodiscard]] Json to_json() const;                        // {"loaded": [...], "errors": {...}}
};

}   // namespace astrala::app
