// WP-19 modelsx: one-click model benchmark. Python reference: astrala/bench.py (Bench) and the bench routes of
// astrala/features/modelsx.py. Runs through the scheduler (ProviderManager::acquire / stream), so it never puts two
// large models in memory; a loaded idle copy is unloaded first for a cold load time. The licence gate
// (check_before_start "load") is consulted before anything is loaded.
#include <cmath>
#include <format>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/feat_modelsx/tools.hpp"
#include "astrala/feat_providers/manager.hpp"

namespace astrala::feat_modelsx {

namespace fp = astrala::feat_providers;
using Clock = std::chrono::steady_clock;

namespace {
double seconds_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

db::Value to_value(const Json& v) {
    if (v.is_null()) return db::Value();
    if (v.is_int()) return db::Value(v.int_or(0));
    if (v.is_number()) return db::Value(v.double_or(0));
    if (v.is_bool()) return db::Value(v.bool_or(false));
    return db::Value(py_str(v));
}

std::optional<std::int64_t> peek(fp::ProviderManager& m, std::string_view model_id) {
    const auto [pid, name] = fp::split_id(model_id);
    const auto p = m.provider(pid);
    if (!p) return std::nullopt;
    const Json st = p->status(name);
    const Json& b = st["memory_bytes"];
    if (b.truthy()) return b.int_or(0);
    return std::nullopt;
}
}   // namespace

Bench::Bench(BenchDeps deps) : d_(std::move(deps)) {}

Bench::~Bench() {
    worker_.request_stop();
    if (worker_.joinable()) worker_.join();
}

bool Bench::busy() const {
    std::lock_guard lock(mu_);
    return running_;
}

Json Bench::job() const {
    std::lock_guard lock(mu_);
    return job_;
}

void Bench::join() {
    if (worker_.joinable()) worker_.join();
}

Result<Json> Bench::start(std::string_view model_id, std::string_view user, std::optional<std::string> quant) {
    std::lock_guard lock(mu_);
    if (running_) return std::unexpected(Error{"conflict", "A benchmark is already running.", 409});
    if (worker_.joinable()) worker_.join();   // the previous job has finished (running_ is false)
    job_ = Json::object({{"model", std::string(model_id)},
                         {"state", "running"},
                         {"step", "queued"},
                         {"started", d_.now ? d_.now() : 0.0},
                         {"result", Json()},
                         {"error", Json()}});
    running_ = true;
    worker_ = std::jthread([this, m = std::string(model_id), u = std::string(user), q = std::move(quant)](std::stop_token st) {
        run(m, u, q, st);
    });
    return job_;
}

bool Bench::cancel() {
    std::lock_guard lock(mu_);
    if (!running_) return false;
    worker_.request_stop();
    return true;
}

void Bench::step(std::optional<std::string> s) {
    std::lock_guard lock(mu_);
    job_.set("step", s ? Json(*s) : Json());
}

void Bench::run(std::string model_id, std::string user, std::optional<std::string> quant, std::stop_token stop) {
    Json row = Json::object({{"ts", d_.now ? d_.now() : 0.0},
                             {"user_id", user},
                             {"model", model_id},
                             {"quant", quant ? Json(*quant) : Json()},
                             {"ok", 1}});
    std::mutex peak_mu;
    std::int64_t peak = 0;   // guarded by peak_mu
    auto sample = [&] {
        if (!d_.manager) return;
        if (auto b = peek(*d_.manager, model_id)) {
            std::lock_guard l(peak_mu);
            peak = std::max(peak, *b);
        }
    };
    std::jthread sampler([&](std::stop_token s) {
        std::mutex mu;
        std::condition_variable_any cv;
        std::unique_lock l(mu);
        while (!s.stop_requested()) {
            sample();
            cv.wait_for(l, s, kBenchSample, [] { return false; });
        }
    });
    std::string state = "done";
    std::optional<std::string> error;
    auto body = [&]() -> std::optional<std::string> {
        if (!d_.manager) return std::string("The model manager is not available in this build.");
        auto& m = *d_.manager;
        if (d_.before_start) {
            if (auto no = d_.before_start(Json::object({{"model", model_id}, {"user", user}}))) return std::string(*no);
        }
        bool ready_idle = false;
        for (const auto& s : m.loaded_public().items()) {
            if (s["model"].str() == model_id && s["state"].str() == "ready" && s["generating"].int_or(0) == 0) ready_idle = true;
        }
        if (ready_idle) {
            step("unloading for a cold load");
            (void)m.unload(model_id, "benchmark");
        }
        step("loading");
        const auto t0 = Clock::now();
        app::StreamOptions opts;
        opts.user = user;
        {
            auto lease = m.acquire(model_id, opts, stop);
            if (stop.stop_requested()) return std::string("cancelled");
            if (!lease) return std::string(lease.error().message);
            row.set("load_s", Json(py_round(seconds_since(t0), 3)));
            sample();
        }
        for (const auto& [size, tokens] : kBenchPrompts) {
            step(std::format("{} prompt", size));
            app::ChatRequest rq;
            rq.messages = Json::array();
            rq.messages.push_back(Json::object({{"role", "user"}, {"content", bench_prompt(tokens)}}));
            rq.params = Json::object({{"max_tokens", static_cast<long long>(kBenchMaxTokens)}, {"temperature", 0}, {"reasoning", "off"}});
            const auto g0 = Clock::now();
            std::optional<double> ttft;
            std::optional<app::GenerationStats> stats;
            std::optional<std::string> err;
            m.stream(model_id, rq, opts, [&](const app::ProviderEvent& ev) {
                using K = app::ProviderEvent::Kind;
                if ((ev.kind == K::text || ev.kind == K::reasoning) && !ttft) ttft = seconds_since(g0);
                if (ev.kind == K::done) stats = ev.stats;
                if (ev.kind == K::error) err = ev.text.empty() ? std::string("error") : ev.text;
                return !stop.stop_requested();
            }, stop);
            if (stop.stop_requested()) return std::string("cancelled");
            if (err) return std::string(*err);
            const double elapsed = seconds_since(g0);
            const app::GenerationStats st = stats.value_or(app::GenerationStats{});
            const std::int64_t out_tok = st.output_tokens.value_or(0);
            std::optional<double> tg = st.tps && *st.tps != 0 ? st.tps : std::nullopt;
            if (!tg && out_tok != 0) tg = static_cast<double>(out_tok) / std::max(1e-6, elapsed - ttft.value_or(0));
            if (st.ttft && *st.ttft != 0) ttft = st.ttft;
            std::optional<double> pp = st.prompt_tps && *st.prompt_tps != 0 ? st.prompt_tps : std::nullopt;
            if (!pp && ttft && *ttft != 0 && st.prompt_tokens && *st.prompt_tokens != 0)
                pp = static_cast<double>(*st.prompt_tokens) / *ttft;
            sample();
            auto opt = [](std::optional<double> v) { return v ? Json(*v) : Json(); };
            row.set(std::format("ttft_{}", size), opt(ttft));
            row.set(std::format("pp_{}", size), opt(pp));
            row.set(std::format("tg_{}", size), opt(tg));
            if (size == "long") row.set("prompt_tokens_long", st.prompt_tokens ? Json(static_cast<long long>(*st.prompt_tokens)) : Json());
        }
        return std::nullopt;
    };
    if (auto failed = body()) {
        const std::string msg = *failed;
        if (stop.stop_requested() || msg == "cancelled") {
            row.set("ok", Json(0));
            row.set("error", Json("cancelled"));
            state = "cancelled";
        } else {
            row.set("ok", Json(0));
            row.set("error", Json(py_head(msg, 300)));
            state = "error";
            error = py_head(msg, 300);
        }
    }
    sampler.request_stop();
    sampler.join();
    {
        std::lock_guard l(peak_mu);
        row.set("peak_bytes", peak != 0 ? Json(static_cast<long long>(peak)) : Json());
    }
    for (auto& [k, v] : *row.mutable_members()) {
        if (v.kind() == Json::Kind::real) v = Json(py_round(v.double_or(0), 4));
    }
    if (d_.db != nullptr) {
        db::NamedParams params;
        for (const auto& [k, v] : row.members()) params.emplace_back(k, to_value(v));
        if (auto id = d_.db->insert("mx_bench", params)) row.set("id", Json(static_cast<long long>(*id)));
    }
    std::lock_guard lock(mu_);
    job_.set("state", Json(state));
    if (error) job_.set("error", Json(*error));
    job_.set("result", row);
    job_.set("step", Json());
    job_.set("finished", Json(d_.now ? d_.now() : 0.0));
    running_ = false;
}

Result<Json> Bench::history(std::optional<std::string> model_id, std::int64_t limit) const {
    if (d_.db == nullptr) return Json::array();
    auto rows = model_id && !model_id->empty()
                    ? d_.db->query("SELECT * FROM mx_bench WHERE model = ? ORDER BY ts DESC LIMIT ?", {db::Value(*model_id), db::Value(limit)})
                    : d_.db->query("SELECT * FROM mx_bench ORDER BY ts DESC LIMIT ?", {db::Value(limit)});
    if (!rows) return std::unexpected(rows.error());
    return db::to_json(*rows);
}

Result<Json> Bench::table() const {
    if (d_.db == nullptr) return Json::array();
    auto rows = d_.db->query(
        "SELECT b.* FROM mx_bench b JOIN (SELECT model, MAX(ts) AS ts FROM mx_bench WHERE ok = 1 GROUP BY model) x "
        "ON b.model = x.model AND b.ts = x.ts ORDER BY b.tg_short DESC");
    if (!rows) return std::unexpected(rows.error());
    return db::to_json(*rows);
}

}   // namespace astrala::feat_modelsx
