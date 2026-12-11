// feat_runs internals shared by the route files and register.cpp.
#pragma once

#include <memory>
#include <mutex>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "astrala/feat_runs/runs.hpp"
#include "manager.hpp"

namespace astrala::feat_runs {

// STATE["mgr"]: the running manager (null before startup and after shutdown).
class RunsState {
public:
    [[nodiscard]] std::shared_ptr<RunManager> manager() const {
        std::lock_guard lock(mu_);
        return mgr_;
    }
    void set(std::shared_ptr<RunManager> m) {
        std::lock_guard lock(mu_);
        mgr_ = std::move(m);
    }

private:
    mutable std::mutex mu_;
    std::shared_ptr<RunManager> mgr_;
};


[[nodiscard]] Json public_run(const Json& row, bool full);
[[nodiscard]] Json public_schedule(const Json& row);
// fire(s): the new run id, or nullopt when the previous run is still in progress (or the stored spec is bad).
std::optional<std::string> fire_schedule(RunManager& m, app::Services& svc, const Json& schedule_row);
// tick(now): due schedules fire once; missed times are counted. Returns how many fired.
std::int64_t tick_schedules(RunManager& m, app::Services& svc, double now);
void on_run_finished(app::Services& svc, const Json& row);
// The RunsApi of the public header, over the state's manager (provided by runs_install).
[[nodiscard]] std::shared_ptr<RunsApi> make_runs_api(std::shared_ptr<RunsState> st, app::Services& svc);
[[nodiscard]] Status install_runs_routes(app::Routes& routes, const std::shared_ptr<RunsState>& state);

// Insights (insights_routes.cpp): install adds the routes, startup starts the sampler and alert loop.
[[nodiscard]] Status insights_install(app::Routes& routes, app::Services& svc);
[[nodiscard]] Status insights_startup(app::Services& svc);
[[nodiscard]] Json insights_maintenance(app::Services& svc);
// One persist_events pass (also run every 5 s by the sampler): rows added to insight_model_events.
std::int64_t insights_persist_events(app::Services& svc);

// The two features (register.cpp); astrala_features_runs() lists both.
const app::Feature& astrala_feature_runs();
const app::Feature& astrala_feature_insights();

}   // namespace astrala::feat_runs
