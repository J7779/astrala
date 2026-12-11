// Python matched: astrala/insights.py (see insights.hpp). Deliberate differences: cpu_percent reads the host's CPU
// tick counters (Mach host_statistics) instead of summing `ps -A -o %cpu`; swap_gb reads sysctl vm.swapusage
// directly instead of parsing the sysctl program's text. Both need no child process.
#include "insights.hpp"

#if ASTRALA_MACOS
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif
#if ASTRALA_WINDOWS
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

#include "astrala/base/clock.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/json.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "astrala/textlib/regex.hpp"
#include "spec.hpp"

namespace astrala::feat_runs::insights {

namespace {

using Params = std::vector<db::Value>;

Json rows(db::Database& db, std::string_view sql, const Params& p = {}) {
    Json out = Json::array();
    auto r = db.query(sql, p);
    if (!r) return out;
    for (const auto& row : *r) {
        auto j = db::to_json(row, db::BlobPolicy::error);
        out.push_back(j ? *j : Json());
    }
    return out;
}

Result<Json> rows_r(db::Database& db, std::string_view sql, const Params& p = {}) {
    auto r = db.query(sql, p);
    if (!r) return std::unexpected(r.error());
    Json out = Json::array();
    for (const auto& row : *r) {
        auto j = db::to_json(row, db::BlobPolicy::error);
        if (!j) return std::unexpected(j.error());
        out.push_back(std::move(*j));
    }
    return out;
}

Json one(db::Database& db, std::string_view sql, const Params& p = {}) {
    auto r = db.one(sql, p);
    if (!r || !*r) return Json();
    auto j = db::to_json(**r, db::BlobPolicy::error);
    return j ? *j : Json();
}

constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool is_real(const Json& v) { return v.kind() == Json::Kind::real; }
double num(const Json& v) { return v.double_or(0); }
Json or0(const Json& v) { return v.truthy() ? v : Json(0); }

struct Where {
    std::string sql;
    Params args;
};

// _scope(scope, start, end, ts=, channels=, agent=, model=)
Where scope_where(const Scope& scope, double start, double end, std::string_view ts = "ts", const std::string& agent = {},
                  const std::string& model = {}) {
    Where w{std::format("WHERE {} >= ? AND {} <= ?", ts, ts), {db::Value(start), db::Value(end)}};
    if (scope) {
        w.sql += " AND user_id = ?";
        w.args.emplace_back(*scope);
    }
    if (!agent.empty()) {
        w.sql += " AND agent_id = ?";
        w.args.emplace_back(agent);
    }
    if (!model.empty()) {
        w.sql += " AND model = ?";
        w.args.emplace_back(model);
    }
    return w;
}

Params cat(Params a, const Params& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

Json range_json(double s, double e) { return Json::object({{"from", s}, {"to", e}}); }

// Python's str.lower() for the model-name heuristics: ASCII is what the patterns look at.
std::string lower(std::string_view s) { return text::to_lower_ascii(s); }

const textlib::Regex& rx(std::string_view pattern, int slot) {
    static std::mutex mu;
    static std::map<int, std::unique_ptr<textlib::Regex>> cache;
    std::lock_guard lock(mu);
    auto& p = cache[slot];
    if (!p) {
        auto r = textlib::Regex::compile(pattern, textlib::RegexOptions{.flags = 0, .allow_char_lookaround = true});
        p = std::make_unique<textlib::Regex>(std::move(*r));   // the patterns are constants, tested
    }
    return *p;
}

constexpr std::string_view kQuantRe =
    R"((?<![a-z0-9])(i?q\d(?:_[a-z0-9]{1,2})*|\d{1,2}[-_]?bits?|bf16|fp16|f16|fp32|f32|fp8|mxfp4|nvfp4|int[48]|awq|gptq|dwq)(?![a-z0-9]))";

}   // namespace

// ------------------------------------------------------------------------------------------------ helpers
double py_round(double x, int n) {
    if (!std::isfinite(x)) return x;
    char buf[400];
    auto [end, ec] = std::to_chars(buf, buf + sizeof buf, x, std::chars_format::fixed, n);
    if (ec != std::errc()) return x;
    double out = x;
    std::from_chars(buf, end, out);
    return out == 0 ? std::copysign(0.0, x) : out;
}

Json r_(const Json& v, int n) {
    if (v.is_null() || !v.is_number()) return Json();
    return Json(py_round(v.double_or(0), n));
}

std::string py_repr(const Json& v) {
    if (v.is_null()) return "None";
    return py_str(v);
}

std::expected<double, std::string> py_float(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1.0 : 0.0;
    if (v.is_number()) return v.double_or(0);
    const auto type = [&]() -> std::string_view {
        switch (v.kind()) {
            case Json::Kind::null: return "NoneType";
            case Json::Kind::array: return "list";
            case Json::Kind::object: return "dict";
            default: return "str";
        }
    }();
    if (!v.is_string()) return std::unexpected(std::format("float() argument must be a string or a real number, not '{}'", type));
    const std::string_view s = py_strip(v.str());
    std::string clean;
    for (std::size_t i = 0; i < s.size(); ++i) {   // one underscore between digits, as Python's float() accepts
        if (s[i] == '_' && i > 0 && i + 1 < s.size() && is_digit(s[i - 1]) && is_digit(s[i + 1])) continue;
        clean.push_back(s[i]);
    }
    const std::string low = text::to_lower_ascii(clean);
    std::string_view body = low;
    double sign = 1;
    if (!body.empty() && (body[0] == '+' || body[0] == '-')) {
        sign = body[0] == '-' ? -1 : 1;
        body.remove_prefix(1);
    }
    if (body == "inf" || body == "infinity") return sign * HUGE_VAL;
    if (body == "nan") return std::nan("");
    double d = 0;
    const bool ok_chars = !body.empty() && std::ranges::all_of(body, [](char c) {
        return is_digit(c) || c == '.' || c == 'e' || c == '+' || c == '-';
    });
    auto [p, ec] = std::from_chars(body.data(), body.data() + body.size(), d);
    if (!ok_chars || ec == std::errc::invalid_argument || p != body.data() + body.size())
        return std::unexpected(std::format("could not convert string to float: '{}'", v.str()));
    if (ec == std::errc::result_out_of_range) d = std::strtod(std::string(body).c_str(), nullptr);
    return sign * d;
}

std::expected<std::int64_t, std::string> py_int_strict(const Json& v) {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d)) return std::unexpected(std::string(std::isnan(d) ? "cannot convert float NaN to integer"
                                                                                : "cannot convert float infinity to integer"));
        if (std::fabs(d) > 9e18) return std::unexpected(std::string("int too large"));
        return static_cast<std::int64_t>(std::trunc(d));
    }
    if (v.is_string()) {
        if (auto i = py_int(v)) return *i;
        return std::unexpected(std::format("invalid literal for int() with base 10: '{}'", v.str()));
    }
    const std::string_view type = v.is_null() ? "NoneType" : v.is_array() ? "list" : "dict";
    return std::unexpected(std::format("int() argument must be a string, a bytes-like object or a real number, not '{}'", type));
}

std::pair<double, double> bounds(std::optional<double> start, std::optional<double> end, double now, double default_days) {
    double e = (end && *end > 0) ? *end : now;
    double s = (start && *start > 0) ? *start : e - default_days * 86400;
    s = std::max(s, e - kMaxSpanDays * 86400);
    if (s > e) std::swap(s, e);
    return {s, e};
}

bool has_table(db::Database& db, std::string_view name) {
    auto r = db.one("SELECT 1 AS x FROM sqlite_master WHERE type='table' AND name=?", {db::Value(std::string(name))});
    return r && *r;
}

bool has_column(db::Database& db, std::string_view table, std::string_view col) {
    if (table.empty() || !std::ranges::all_of(table, [](char c) { return (is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) || c == '_'; })) return false;
    for (const auto& r : rows(db, std::format("PRAGMA table_info({})", table)).items()) {
        if (r["name"].str() == col) return true;
    }
    return false;
}

std::int64_t bucket_size(double start, double end) { return end - start <= 2 * 86400 + 60 ? 3600 : 86400; }

std::string to_csv(const Json& rs, const std::vector<std::string>& cols) {
    std::string out = csv_row(cols);
    for (const auto& r : rs.items()) {
        std::vector<std::string> cells;
        for (const auto& c : cols) {
            const Json& v = r[c];
            cells.push_back(v.is_null() ? std::string() : v.is_string() ? csv_safe(v.str()) : py_str(v));
        }
        out += csv_row(cells);
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ 1. latency
namespace {
constexpr std::string_view kComponents[] = {"queue", "load", "prompt", "first_token", "generation", "tools"};
using Key = std::pair<bool, std::string>;   // (present, text): a nullable text key
Key key_of(const Json& v) { return v.is_null() ? Key{false, ""} : Key{true, py_str(v)}; }
}   // namespace

Result<Json> latency(db::Database& db, const Range& rg, const Scope& scope, const std::string& agent, const std::string& model, int tz) {
    auto [start, end] = bounds(rg.start, rg.end, rg.now);
    const Where w = scope_where(scope, start, end, "ts", agent, model);
    const bool queue_col = has_column(db, "replies", "queue_wait");
    const std::string cols = std::string("id, ts, model, session_id, subagent, prompt_tokens, cached_tokens, prompt_tps, ttft, elapsed, tool_calls") +
                             (queue_col ? ", queue_wait" : "");
    auto rr = rows_r(db, std::format("SELECT {} FROM replies {} AND error IS NULL ORDER BY ts", cols, w.sql), w.args);
    if (!rr) return std::unexpected(rr.error());
    const Json::Array& rs = rr->items();
    const Json loads = has_table(db, "insight_model_events")
                           ? rows(db, "SELECT ts, model, seconds FROM insight_model_events WHERE action='load' AND ts >= ? AND ts <= ? ORDER BY ts",
                                  {db::Value(start - 120), db::Value(end)})
                           : Json::array();
    std::map<std::int64_t, double> load_for;
    std::map<Key, std::vector<std::pair<double, std::int64_t>>> began;
    for (const auto& r : rs) began[key_of(r["model"])].emplace_back(num(r["ts"]) - num(r["elapsed"]), r["id"].int_or(0));
    for (auto& [k, v] : began) std::ranges::sort(v);
    for (const auto& ev : loads.items()) {
        auto it = began.find(key_of(ev["model"]));
        if (it == began.end()) continue;
        const auto& seq = it->second;
        const double t = num(ev["ts"]);
        auto i = static_cast<std::size_t>(std::ranges::lower_bound(seq, std::pair<double, std::int64_t>{t - 2, -1}) - seq.begin());
        while (i < seq.size() && seq[i].first <= t + 120) {
            if (!load_for.contains(seq[i].second)) {
                load_for[seq[i].second] = num(ev["seconds"]);
                break;
            }
            ++i;
        }
    }
    std::map<std::int64_t, double> tool_for;
    if (std::ranges::any_of(rs, [](const Json& r) { return r["tool_calls"].truthy(); })) {
        const Where tw = scope_where(scope, start, end + 3600);
        const Json tools = rows(db, std::format("SELECT session_id, subagent, ts, duration FROM tool_events {} AND session_id IS NOT NULL ORDER BY ts", tw.sql), tw.args);
        std::map<std::pair<Key, Key>, std::vector<const Json*>> tev, seq;
        for (const auto& t : tools.items()) tev[{key_of(t["session_id"]), key_of(t["subagent"])}].push_back(&t);
        for (const auto& r : rs) {
            if (r["session_id"].truthy()) seq[{key_of(r["session_id"]), key_of(r["subagent"])}].push_back(&r);
        }
        for (const auto& [key, list] : seq) {
            auto it = tev.find(key);
            if (it == tev.end() || it->second.empty()) continue;
            const auto& evs = it->second;
            std::size_t j = 0;
            for (std::size_t i = 0; i < list.size(); ++i) {
                const double nxt = i + 1 < list.size() ? num((*list[i + 1])["ts"]) : HUGE_VAL;
                const double ts = num((*list[i])["ts"]);
                while (j < evs.size() && num((*evs[j])["ts"]) <= ts) ++j;
                double total = 0;
                std::size_t k = j;
                while (k < evs.size() && num((*evs[k])["ts"]) <= nxt) {
                    total += num((*evs[k])["duration"]);
                    ++k;
                }
                j = k;
                if ((*list[i])["tool_calls"].truthy() && total != 0) tool_for[(*list[i])["id"].int_or(0)] = total;
            }
        }
    }
    auto parts = [&](const Json& r) {
        std::array<std::optional<double>, 6> p{};
        const Json& ttft = r["ttft"];
        const Json& el = r["elapsed"];
        std::optional<double> prompt;
        if (r["prompt_tps"].truthy() && r["prompt_tokens"].truthy()) {
            prompt = std::max(0.0, (num(r["prompt_tokens"]) - num(r["cached_tokens"])) / num(r["prompt_tps"]));
            if (!ttft.is_null()) prompt = std::min(*prompt, num(ttft));
        }
        const auto lit = load_for.find(r["id"].int_or(0));
        const std::optional<double> load = lit == load_for.end() ? std::nullopt : std::optional<double>(lit->second);
        std::optional<double> queue;
        if (queue_col && !r["queue_wait"].is_null()) queue = std::max(0.0, num(r["queue_wait"]) - load.value_or(0));
        p[0] = queue;
        p[1] = (load && *load != 0) ? *load : 0.0;
        p[2] = prompt;
        p[3] = ttft.is_null() ? std::nullopt : std::optional<double>(std::max(0.0, num(ttft) - prompt.value_or(0)));
        p[4] = el.is_null() ? std::nullopt : std::optional<double>(std::max(0.0, num(el) - num(ttft)));
        const auto tit = tool_for.find(r["id"].int_or(0));
        p[5] = tit == tool_for.end() ? 0.0 : tit->second;
        return p;
    };
    const std::int64_t step = bucket_size(start, end);
    const std::int64_t off = static_cast<std::int64_t>(tz) * 60;
    struct Acc {
        Json head;   // t or model
        std::int64_t n = 0;
        std::array<double, 6> sum{};
    };
    std::map<std::int64_t, Acc> series;
    std::vector<std::pair<std::string, Acc>> models;   // insertion order
    for (const auto& r : rs) {
        const auto p = parts(r);
        const auto b = static_cast<std::int64_t>(std::floor((num(r["ts"]) + static_cast<double>(off)) / static_cast<double>(step))) * step - off;
        auto& s = series[b];
        s.head = Json::object({{"t", b}});
        const std::string m = r["model"].truthy() ? py_str(r["model"]) : std::string("unknown");
        auto mit = std::ranges::find_if(models, [&](const auto& x) { return x.first == m; });
        if (mit == models.end()) {
            models.emplace_back(m, Acc{Json::object({{"model", m}}), 0, {}});
            mit = models.end() - 1;
        }
        for (Acc* a : {&s, &mit->second}) {
            a->n += 1;
            for (std::size_t c = 0; c < 6; ++c) a->sum[c] += p[c].value_or(0.0);
        }
    }
    auto means = [](const Acc& a) {
        Json x = a.head;
        x.set("n", a.n);
        double total = 0;
        for (std::size_t c = 0; c < 6; ++c) {
            x.set(kComponents[c], a.n ? Json(py_round(a.sum[c] / static_cast<double>(a.n), 3)) : Json(0));
            total += a.sum[c];
        }
        x.set("total", a.n ? Json(py_round(total / static_cast<double>(a.n), 3)) : Json(0));
        return x;
    };
    Json recent = Json::array();
    for (std::size_t i = rs.size() > kRecentReplies ? rs.size() - kRecentReplies : 0; i < rs.size(); ++i) {
        const auto p = parts(rs[i]);
        Json x = Json::object({{"id", rs[i]["id"]}, {"ts", rs[i]["ts"]}, {"model", rs[i]["model"]}});
        for (std::size_t c = 0; c < 6; ++c) x.set(kComponents[c], p[c] ? Json(py_round(*p[c], 3)) : Json());
        recent.push_back(std::move(x));
    }
    bool queue_seen = false;
    if (queue_col) queue_seen = std::ranges::any_of(rs, [](const Json& r) { return !r["queue_wait"].is_null(); });
    Json comps = Json::array();
    for (auto c : kComponents) comps.push_back(c);
    Json ser = Json::array();
    for (const auto& [k, a] : series) ser.push_back(means(a));
    std::vector<Json> bym;
    for (const auto& [k, a] : models) bym.push_back(means(a));
    std::ranges::stable_sort(bym, [](const Json& a, const Json& b) { return a["n"].int_or(0) > b["n"].int_or(0); });
    Json by_model = Json::array();
    for (auto& x : bym) by_model.push_back(std::move(x));
    Json missing = Json::array();
    if (!queue_seen) missing.push_back("queue");
    Json rng = range_json(start, end);
    rng.set("bucket", step == 3600 ? "hour" : "day");
    return Json::object({{"range", std::move(rng)},
                         {"components", std::move(comps)},
                         {"measured", Json::object({{"queue", queue_seen},
                                                    {"load", loads.size() > 0},
                                                    {"prompt", std::ranges::any_of(rs, [](const Json& r) { return r["prompt_tps"].truthy(); })},
                                                    {"tools", !tool_for.empty()}})},
                         {"missing", std::move(missing)},
                         {"series", std::move(ser)},
                         {"by_model", std::move(by_model)},
                         {"replies", std::move(recent)}});
}

// ------------------------------------------------------------------------------------------------ 2. usage
Result<Json> heatmap(db::Database& db, const Range& rg, const Scope& scope, int tz) {
    auto [start, end] = bounds(rg.start, rg.end, rg.now, 28);
    const Where w = scope_where(scope, start, end);
    const auto off = static_cast<long long>(tz) * 60;
    auto rr = rows_r(db, std::format("SELECT CAST(((ts + ?) / 86400) AS INTEGER) AS d, CAST((((ts + ?) % 86400) / 3600) AS INTEGER) AS h, "
                                     "COUNT(*) AS n, COALESCE(SUM(output_tokens), 0) AS tok FROM replies {} GROUP BY d, h", w.sql),
                     cat({db::Value(off), db::Value(off)}, w.args));
    if (!rr) return std::unexpected(rr.error());
    std::array<std::array<std::int64_t, 24>, 7> replies{}, tokens{};
    for (const auto& r : rr->items()) {
        const auto d = r["d"].int_or(0);
        const auto wd = static_cast<std::size_t>(((d + 3) % 7 + 7) % 7);
        const auto hr = static_cast<std::size_t>(std::clamp<std::int64_t>(r["h"].int_or(0), 0, 23));
        replies[wd][hr] += r["n"].int_or(0);
        tokens[wd][hr] += r["tok"].int_or(0);
    }
    Json rj = Json::array(), tj = Json::array();
    std::int64_t mx = 0, total = 0;
    for (std::size_t i = 0; i < 7; ++i) {
        Json a = Json::array(), b = Json::array();
        for (std::size_t h = 0; h < 24; ++h) {
            a.push_back(replies[i][h]);
            b.push_back(tokens[i][h]);
            mx = std::max(mx, replies[i][h]);
            total += replies[i][h];
        }
        rj.push_back(std::move(a));
        tj.push_back(std::move(b));
    }
    return Json::object({{"range", range_json(start, end)}, {"replies", std::move(rj)}, {"tokens", std::move(tj)}, {"max", mx}, {"total", total}});
}

Result<Json> memory_timeline(db::Database& db, const Range& rg) {
    auto [start, end] = bounds(rg.start, rg.end, rg.now, 1);
    const double step = std::max(60.0, (end - start) / kMaxPoints);
    auto samples = rows_r(db, "SELECT CAST(ts / ? AS INTEGER) AS b, MIN(ts) AS ts, AVG(used_gb) AS used_gb, MAX(total_gb) AS total_gb, "
                              "AVG(swap_gb) AS swap_gb, AVG(models_gb) AS models_gb FROM insight_memory WHERE ts >= ? AND ts <= ? "
                              "GROUP BY b ORDER BY b",
                          {db::Value(step), db::Value(start), db::Value(end)});
    if (!samples) return std::unexpected(samples.error());
    const Json events = rows(db, "SELECT ts, action, model, seconds, reason, freed_bytes FROM insight_model_events WHERE ts >= ? AND ts <= ? "
                                 "ORDER BY ts DESC LIMIT 500",
                             {db::Value(start), db::Value(end)});
    Json out = Json::array();
    for (const auto& s : samples->items())
        out.push_back(Json::object({{"ts", s["ts"]}, {"used_gb", r_(s["used_gb"], 2)}, {"total_gb", r_(s["total_gb"], 1)},
                                    {"swap_gb", r_(s["swap_gb"], 2)}, {"models_gb", r_(s["models_gb"], 2)}}));
    Json ev = Json::array();
    for (auto it = events.items().rbegin(); it != events.items().rend(); ++it) ev.push_back(*it);
    return Json::object({{"range", range_json(start, end)}, {"samples", std::move(out)}, {"events", std::move(ev)}});
}

Result<Json> context_growth(db::Database& db, const Range& rg, const Scope& scope, int limit) {
    auto [start, end] = bounds(rg.start, rg.end, rg.now);
    const Where w = scope_where(scope, start, end);
    auto top = rows_r(db, std::format("SELECT session_id, COUNT(*) AS n, MAX(context_used) AS peak, MAX(context_size) AS size FROM replies {} "
                                      "AND session_id IS NOT NULL AND subagent IS NULL AND context_used IS NOT NULL "
                                      "GROUP BY session_id ORDER BY n DESC, peak DESC LIMIT ?", w.sql),
                      cat(w.args, {db::Value(std::max(1, std::min(limit, 20)))}));
    if (!top) return std::unexpected(top.error());
    Json chats = Json::array();
    for (const auto& t : top->items()) {
        const Json pts = rows(db, std::format("SELECT ts, context_used, context_size FROM replies {} AND session_id = ? AND subagent IS NULL "
                                              "AND context_used IS NOT NULL ORDER BY ts LIMIT 200", w.sql),
                              cat(w.args, {db::Value(t["session_id"].str())}));
        Params tp{db::Value(t["session_id"].str())};
        if (scope) tp.emplace_back(*scope);
        const Json title = one(db, std::string("SELECT title FROM sessions WHERE id = ?") + (scope ? " AND user_id = ?" : ""), tp);
        Json points = Json::array();
        for (const auto& p : pts.items()) {
            Json pair = Json::array();
            pair.push_back(p["ts"]);
            pair.push_back(p["context_used"]);
            points.push_back(std::move(pair));
        }
        chats.push_back(Json::object({{"session_id", t["session_id"]},
                                      {"title", title["title"].truthy() ? title["title"] : Json("Untitled chat")},
                                      {"replies", t["n"]}, {"peak", t["peak"]}, {"size", t["size"]}, {"points", std::move(points)}}));
    }
    return Json::object({{"range", range_json(start, end)}, {"chats", std::move(chats)}});
}

const std::vector<std::string>& token_cols() {
    static const std::vector<std::string> cols{"key", "label", "replies", "prompt_tokens", "cached_tokens", "output_tokens", "total_tokens", "seconds", "avg_tps"};
    return cols;
}

Result<Json> tokens_by(db::Database& db, std::string_view dim, const Range& rg, const Scope& scope) {
    if (std::ranges::find(kTokenDims, dim) == std::end(kTokenDims)) return fail("invalid", "unknown grouping", 400);
    auto [start, end] = bounds(rg.start, rg.end, rg.now);
    Result<Json> rr = Json::array();
    std::map<Key, std::string> names;
    if (dim == "apikey") {
        if (!has_table(db, "api_requests")) return Json::object({{"dim", dim}, {"rows", Json::array()}});
        const Where w = scope_where(scope, start, end);
        rr = rows_r(db, std::format("SELECT key_id AS key, COUNT(*) AS replies, COALESCE(SUM(prompt_tokens),0) AS prompt_tokens, 0 AS cached_tokens, "
                                    "COALESCE(SUM(output_tokens),0) AS output_tokens, COALESCE(SUM(duration_ms),0)/1000.0 AS seconds, NULL AS avg_tps "
                                    "FROM api_requests {} AND key_id IS NOT NULL GROUP BY key_id", w.sql), w.args);
        if (has_table(db, "api_keys")) {
            for (const auto& r : rows(db, "SELECT id, name, prefix FROM api_keys").items())
                names[key_of(r["id"])] = r["name"].truthy() ? py_str(r["name"]) : py_repr(r["prefix"]);
        }
    } else {
        const std::string_view col = dim == "agent" ? "agent_id" : dim;
        const Where w = scope_where(scope, start, end);
        const std::string_view extra = dim == "channel" ? " AND channel IS NOT NULL" : "";
        rr = rows_r(db, std::format("SELECT {0} AS key, COUNT(*) AS replies, COALESCE(SUM(prompt_tokens),0) AS prompt_tokens, "
                                    "COALESCE(SUM(cached_tokens),0) AS cached_tokens, COALESCE(SUM(output_tokens),0) AS output_tokens, "
                                    "COALESCE(SUM(elapsed),0) AS seconds, AVG(CASE WHEN output_tokens >= {1} THEN tps END) AS avg_tps "
                                    "FROM replies {2}{3} GROUP BY {0}", col, kMinTpsTokens, w.sql, extra), w.args);
        if (dim == "agent") {
            for (const auto& r : rows(db, std::format("SELECT agent_id AS id, MAX(agent_name) AS name FROM replies {} GROUP BY agent_id", w.sql), w.args).items())
                if (r["name"].truthy()) names[key_of(r["id"])] = py_str(r["name"]);
        } else if (dim == "channel" && has_table(db, "web_keys")) {
            for (const auto& r : rows(db, "SELECT id, name, prefix, agent_id FROM web_keys").items()) {
                const Json& n = r["name"].truthy() ? r["name"] : r["prefix"].truthy() ? r["prefix"] : r["id"];
                names[key_of(r["id"])] = std::format("{} ({})", py_repr(n), py_repr(r["agent_id"]));
            }
        }
    }
    if (!rr) return std::unexpected(rr.error());
    std::vector<Json> out;
    for (const auto& r : rr->items()) {
        const Json key = r["key"].truthy() ? r["key"] : Json("unknown");
        auto nit = names.find(key_of(r["key"]));
        const Json label = (nit != names.end() && !nit->second.empty()) ? Json(nit->second) : key;
        const Json total = (r["prompt_tokens"].is_int() && r["output_tokens"].is_int())
                               ? Json(r["prompt_tokens"].int_or(0) + r["output_tokens"].int_or(0))
                               : Json(num(r["prompt_tokens"]) + num(r["output_tokens"]));
        out.push_back(Json::object({{"key", key}, {"label", label}, {"replies", r["replies"]}, {"prompt_tokens", r["prompt_tokens"]},
                                    {"cached_tokens", r["cached_tokens"]}, {"output_tokens", r["output_tokens"]}, {"total_tokens", total},
                                    {"seconds", r_(r["seconds"], 1)}, {"avg_tps", r_(r["avg_tps"], 1)}}));
    }
    std::ranges::stable_sort(out, [](const Json& a, const Json& b) { return num(a["total_tokens"]) > num(b["total_tokens"]); });
    Json arr = Json::array();
    for (auto& x : out) arr.push_back(std::move(x));
    return Json::object({{"dim", dim}, {"range", range_json(start, end)}, {"rows", std::move(arr)}});
}

std::pair<std::string, std::string> parse_quant(std::string_view model_id) {
    std::string_view name = model_id;
    if (auto p = name.find("::"); p != std::string_view::npos) name = name.substr(p + 2);
    if (auto p = name.rfind('/'); p != std::string_view::npos) name = name.substr(p + 1);
    const std::string low = lower(name);
    const auto& q = rx(kQuantRe, 1);
    std::vector<std::string> quants;
    if (auto all = q.find_all(low)) {
        for (const auto& m : *all) quants.emplace_back(m.group(1).value_or(""));
    }
    std::string base = q.sub("", low).value_or(low);
    base = rx(R"((?<![a-z0-9])(gguf|mlx)(?![a-z0-9]))", 2).sub("", base).value_or(base);
    base = rx(R"([\s:_./-]+)", 3).sub("-", base).value_or(base);
    while (!base.empty() && base.front() == '-') base.erase(base.begin());
    while (!base.empty() && base.back() == '-') base.pop_back();
    std::string qs = "default";
    if (!quants.empty()) {
        qs.clear();
        for (std::size_t i = 0; i < quants.size(); ++i) qs += (i ? "-" : "") + quants[i];
        for (auto& c : qs) c = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c;
        for (std::size_t p = qs.find("BIT"); p != std::string::npos; p = qs.find("BIT", p + 3)) qs.replace(p, 3, "bit");
    }
    return {base.empty() ? low : base, qs};
}

Result<Json> quantization(db::Database& db, const Range& rg, const Scope& scope) {
    auto [start, end] = bounds(rg.start, rg.end, rg.now, 28);
    const Where w = scope_where(scope, start, end);
    auto rr = rows_r(db, std::format("SELECT model, provider, COUNT(*) AS replies, AVG(CASE WHEN output_tokens >= {} THEN tps END) AS tps, "
                                     "AVG(prompt_tps) AS prompt_tps, AVG(ttft) AS ttft, MAX(memory_gb) AS memory_gb, AVG(memory_gb) AS avg_memory_gb "
                                     "FROM replies {} AND model IS NOT NULL GROUP BY model", kMinTpsTokens, w.sql), w.args);
    if (!rr) return std::unexpected(rr.error());
    std::vector<std::pair<std::string, std::vector<Json>>> groups;
    for (const auto& r : rr->items()) {
        auto [base, q] = parse_quant(py_str(r["model"]));
        auto it = std::ranges::find_if(groups, [&](const auto& g) { return g.first == base; });
        if (it == groups.end()) {
            groups.emplace_back(base, std::vector<Json>{});
            it = groups.end() - 1;
        }
        it->second.push_back(Json::object({{"model", r["model"]}, {"provider", r["provider"]}, {"quant", q}, {"replies", r["replies"]},
                                           {"tps", r_(r["tps"], 1)}, {"prompt_tps", r_(r["prompt_tps"], 1)}, {"ttft", r_(r["ttft"])},
                                           {"memory_gb", r_(r["memory_gb"], 2)}, {"avg_memory_gb", r_(r["avg_memory_gb"], 2)}}));
    }
    for (auto& [b, v] : groups) std::ranges::stable_sort(v, [](const Json& a, const Json& c) { return num(a["tps"]) > num(c["tps"]); });
    auto replies = [](const std::vector<Json>& v) {
        std::int64_t n = 0;
        for (const auto& x : v) n += x["replies"].int_or(0);
        return n;
    };
    std::ranges::stable_sort(groups, [&](const auto& a, const auto& b) {
        if (a.second.size() != b.second.size()) return a.second.size() > b.second.size();
        return replies(a.second) > replies(b.second);
    });
    Json out = Json::array();
    for (auto& [b, v] : groups) {
        Json vars = Json::array();
        for (auto& x : v) vars.push_back(std::move(x));
        out.push_back(Json::object({{"base", b}, {"variants", std::move(vars)}}));
    }
    return Json::object({{"range", range_json(start, end)}, {"groups", std::move(out)}});
}

Result<Json> ratings(db::Database& db, const Range& rg, const Scope& scope, int tz) {
    auto [start, end] = bounds(rg.start, rg.end, rg.now, 28);
    if (!has_table(db, "feedback"))
        return Json::object({{"range", range_json(start, end)}, {"series", Json::array()}, {"by_agent", Json::array()},
                             {"by_model", Json::array()}, {"totals", Json::object({{"up", 0}, {"down", 0}})}});
    std::string w = "WHERE f.ts >= ? AND f.ts <= ?";
    Params args{db::Value(start), db::Value(end)};
    if (scope) {
        w += " AND f.agent_id IN (SELECT id FROM agents WHERE owner_id = ?)";
        args.emplace_back(*scope);
    }
    const std::int64_t step = bucket_size(start, end);
    const auto off = static_cast<long long>(tz) * 60;
    auto series = rows_r(db, std::format("SELECT (CAST((f.ts + ?) / ? AS INTEGER) * ? - ?) AS t, SUM(f.rating='up') AS up, SUM(f.rating='down') AS down "
                                         "FROM feedback f {} GROUP BY t ORDER BY t", w),
                         cat({db::Value(off), db::Value(static_cast<long long>(step)), db::Value(static_cast<long long>(step)), db::Value(off)}, args));
    if (!series) return std::unexpected(series.error());
    const Json by_agent = rows(db, std::format("SELECT f.agent_id AS key, MAX(a.data) AS data, SUM(f.rating='up') AS up, SUM(f.rating='down') AS down "
                                               "FROM feedback f LEFT JOIN agents a ON a.id = f.agent_id {} GROUP BY f.agent_id", w), args);
    const Json by_model = rows(db, std::format("SELECT COALESCE(s.model, 'unknown') AS key, SUM(f.rating='up') AS up, SUM(f.rating='down') AS down "
                                               "FROM feedback f LEFT JOIN sessions s ON s.id = f.session_id {} GROUP BY key", w), args);
    auto row = [](const Json& r, Json label) {
        const auto up = r["up"].int_or(0), down = r["down"].int_or(0), n = up + down;
        return Json::object({{"key", r["key"]}, {"label", std::move(label)}, {"up", up}, {"down", down},
                             {"share_up", n ? Json(py_round(static_cast<double>(up) / static_cast<double>(n), 3)) : Json()}});
    };
    auto sorted = [](std::vector<Json> v) {
        std::ranges::stable_sort(v, [](const Json& a, const Json& b) {
            return a["up"].int_or(0) + a["down"].int_or(0) > b["up"].int_or(0) + b["down"].int_or(0);
        });
        Json arr = Json::array();
        for (auto& x : v) arr.push_back(std::move(x));
        return arr;
    };
    std::vector<Json> ag, md;
    for (const auto& r : by_agent.items()) {
        auto data = Json::parse(r["data"].truthy() ? r["data"].str() : std::string("{}"));
        const Json name = data && (*data)["name"].truthy() ? (*data)["name"] : r["key"];
        ag.push_back(row(r, name));
    }
    for (const auto& r : by_model.items()) md.push_back(row(r, r["key"]));
    Json ser = Json::array();
    std::int64_t up = 0, down = 0;
    for (const auto& s : series->items()) {
        ser.push_back(Json::object({{"t", s["t"]}, {"up", s["up"].int_or(0)}, {"down", s["down"].int_or(0)}}));
        up += s["up"].int_or(0);
        down += s["down"].int_or(0);
    }
    Json rng = range_json(start, end);
    rng.set("bucket", step == 3600 ? "hour" : "day");
    return Json::object({{"range", std::move(rng)}, {"series", std::move(ser)}, {"by_agent", sorted(std::move(ag))},
                         {"by_model", sorted(std::move(md))}, {"totals", Json::object({{"up", up}, {"down", down}})}});
}

// ------------------------------------------------------------------------------------------------ 3. energy
Json default_prefs() {
    Json prices = Json::array();
    prices.push_back(Json::object({{"name", "Example cloud API (small model)"}, {"input", 0.15}, {"output", 0.60}}));
    prices.push_back(Json::object({{"name", "Example cloud API (large model)"}, {"input", 3.00}, {"output", 15.00}}));
    return Json::object({{"watts", Json::object({{"small", 15}, {"medium", 30}, {"large", 50}, {"xl", 80}, {"unknown", 30}})},
                         {"electricity_per_kwh", 0.15},
                         {"currency", "$"},
                         {"prices", std::move(prices)},
                         {"compare", 0},
                         {"exclude_providers", Json::array()},
                         {"examples", true}});
}

std::string size_class(std::string_view model_id) {
    std::string_view name = model_id;
    if (auto p = name.find("::"); p != std::string_view::npos) name = name.substr(p + 2);
    std::string low = lower(name);
    std::ranges::replace(low, '_', '-');
    auto m = rx(R"((?<![a-z0-9.])(\d+(?:\.\d+)?)\s*b(?![a-z0-9]))", 4).search(low);
    if (!m || !*m) return "unknown";
    double n = 0;
    const auto g = (*m)->group(1).value_or("0");
    if (!std::ranges::all_of(g, [](char c) { return is_digit(c) || c == '.'; })) return "unknown";   // non-ASCII digits
    std::from_chars(g.data(), g.data() + g.size(), n);
    if (n <= 4.0) return "small";
    if (n <= 14.0) return "medium";
    if (n <= 40.0) return "large";
    return "xl";
}

namespace {
std::string trunc_cp(std::string_view s, std::size_t n) {
    std::size_t count = 0, i = 0;
    for (; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xc0) != 0x80) {
            if (count == n) break;
            ++count;
        }
    }
    return std::string(s.substr(0, i));
}
std::string fmt_bound(double v) { return v == std::floor(v) ? std::format("{}", static_cast<std::int64_t>(v)) : py_str(Json(v)); }
}   // namespace

Result<Json> clean_prefs(const Json& body_in, const Json& old) {
    Json out = default_prefs();
    if (old.is_object()) {
        for (const auto& [k, v] : old.members()) out.set(k, v);
    }
    const Json body = body_in.is_object() ? body_in : Json::object();
    auto numv = [](const Json& v, double lo, double hi) -> Result<double> {
        auto x = py_float(v);
        if (!x) return fail("invalid", x.error(), 400);
        if (!(lo <= *x && *x <= hi)) return fail("invalid", std::format("{} is out of range ({}–{}).", py_repr(v), fmt_bound(lo), fmt_bound(hi)), 400);
        return *x;
    };
    if (body.contains("watts")) {
        if (!body["watts"].is_object()) return fail("invalid", "watts must be an object.", 400);
        Json w = Json::object();
        for (std::string_view k : {"small", "medium", "large", "xl", "unknown"}) {
            const Json* given = body["watts"].find(k);
            const Json* prev = out["watts"].find(k);
            auto x = numv(given ? *given : prev ? *prev : Json(30), 0, 5000);
            if (!x) return std::unexpected(x.error());
            w.set(k, *x);
        }
        out.set("watts", std::move(w));
    }
    if (body.contains("electricity_per_kwh")) {
        auto x = numv(body["electricity_per_kwh"], 0, 100);
        if (!x) return std::unexpected(x.error());
        out.set("electricity_per_kwh", *x);
    }
    if (body.contains("currency")) out.set("currency", trunc_cp(body["currency"].truthy() ? py_str(body["currency"]) : std::string(), 4));
    if (body.contains("prices")) {
        const Json& ps = body["prices"];
        if (!ps.is_array() || ps.size() < 1 || ps.size() > 20) return fail("invalid", "prices must be a list of 1 to 20 rows.", 400);
        Json list = Json::array();
        for (const auto& p : ps.items()) {
            if (!p.is_object()) continue;
            auto in = numv(p.contains("input") ? p["input"] : Json(0), 0, 10000);
            if (!in) return std::unexpected(in.error());
            auto o = numv(p.contains("output") ? p["output"] : Json(0), 0, 10000);
            if (!o) return std::unexpected(o.error());
            list.push_back(Json::object({{"name", trunc_cp(p["name"].truthy() ? py_str(p["name"]) : std::string("Unnamed"), 80)},
                                         {"input", *in}, {"output", *o}}));
        }
        if (list.size() == 0) return fail("invalid", "prices must hold at least one row.", 400);
        out.set("prices", std::move(list));
    }
    if (body.contains("compare")) {
        auto x = numv(body["compare"], 0, 19);
        if (!x) return std::unexpected(x.error());
        out.set("compare", static_cast<std::int64_t>(std::trunc(*x)));
    }
    const auto n_prices = static_cast<std::int64_t>(out["prices"].size());
    out.set("compare", std::min(out["compare"].int_or(0), n_prices - 1));
    if (body.contains("exclude_providers")) {
        const Json& ex = body["exclude_providers"];
        if (!ex.is_array()) return fail("invalid", "exclude_providers must be a list.", 400);
        Json list = Json::array();
        for (const auto& x : ex.items()) {
            if (list.size() >= 50) break;
            list.push_back(trunc_cp(py_repr(x), 64));
        }
        out.set("exclude_providers", std::move(list));
    }
    if (body.size() > 0) out.set("examples", false);
    return out;
}

Result<Json> energy_cost(db::Database& db, const Json& prefs_in, const Range& rg, const Scope& scope) {
    auto prefs = clean_prefs(Json::object(), prefs_in);
    if (!prefs) return std::unexpected(prefs.error());
    auto [start, end] = bounds(rg.start, rg.end, rg.now, 28);
    const Where w = scope_where(scope, start, end);
    auto rr = rows_r(db, std::format("SELECT model, provider, COUNT(*) AS replies, COALESCE(SUM(elapsed),0) AS seconds, COALESCE(SUM(prompt_tokens),0) AS prompt, "
                                     "COALESCE(SUM(output_tokens),0) AS output FROM replies {} GROUP BY model, provider", w.sql), w.args);
    if (!rr) return std::unexpected(rr.error());
    const auto ci = static_cast<std::size_t>(std::max<std::int64_t>((*prefs)["compare"].int_or(0), 0));
    const Json price = (*prefs)["prices"][ci];
    double seconds = 0, wh_t = 0, elec_t = 0, cloud_t = 0, saved_t = 0;
    std::int64_t prompt_t = 0, output_t = 0;
    std::vector<Json> out;
    for (const auto& r : rr->items()) {
        const std::string cls = size_class(r["model"].truthy() ? py_str(r["model"]) : std::string());
        const Json& wj = (*prefs)["watts"].contains(cls) ? (*prefs)["watts"][cls] : (*prefs)["watts"]["unknown"];
        const double watts = num(wj);
        const double wh = num(r["seconds"]) * watts / 3600.0;
        const double elec = wh / 1000.0 * num((*prefs)["electricity_per_kwh"]);
        const std::string provider = r["provider"].truthy() ? py_str(r["provider"]) : std::string();
        bool counted = true;
        for (const auto& x : (*prefs)["exclude_providers"].items()) {
            if (x.is_string() && x.str() == provider) counted = false;
        }
        const double cloud = counted ? (num(r["prompt"]) * num(price["input"]) + num(r["output"]) * num(price["output"])) / 1e6 : 0.0;
        out.push_back(Json::object({{"model", r["model"].truthy() ? r["model"] : Json("unknown")}, {"provider", r["provider"]}, {"class", cls},
                                    {"watts", watts}, {"replies", r["replies"]}, {"seconds", r_(r["seconds"], 1)}, {"wh", py_round(wh, 3)},
                                    {"electricity", py_round(elec, 4)}, {"cloud", py_round(cloud, 4)},
                                    {"saved", counted ? Json(py_round(cloud - elec, 4)) : Json()}, {"counted", counted},
                                    {"prompt_tokens", r["prompt"]}, {"output_tokens", r["output"]}}));
        seconds += num(r["seconds"]);
        wh_t += wh;
        elec_t += elec;
        cloud_t += cloud;
        saved_t += counted ? cloud - elec : 0;
        prompt_t += r["prompt"].int_or(0);
        output_t += r["output"].int_or(0);
    }
    std::ranges::stable_sort(out, [](const Json& a, const Json& b) { return num(a["wh"]) > num(b["wh"]); });
    Json by = Json::array();
    for (auto& x : out) by.push_back(std::move(x));
    return Json::object({{"range", range_json(start, end)}, {"estimate", true}, {"prefs", *prefs}, {"compare", price},
                         {"totals", Json::object({{"seconds", py_round(seconds, 4)}, {"wh", py_round(wh_t, 4)}, {"electricity", py_round(elec_t, 4)},
                                                  {"cloud", py_round(cloud_t, 4)}, {"saved", py_round(saved_t, 4)}, {"prompt", prompt_t},
                                                  {"output", output_t}})},
                         {"by_model", std::move(by)}});
}

// ------------------------------------------------------------------------------------------------ 4. live
namespace {
struct CpuTicks {
    std::uint64_t busy = 0, total = 0;
};
std::optional<CpuTicks> cpu_ticks() {
#if ASTRALA_MACOS
    host_cpu_load_info_data_t info{};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    const mach_port_t host = mach_host_self();
    const kern_return_t kr = host_statistics(host, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&info), &count);
    mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) return std::nullopt;
    CpuTicks t;
    t.busy = std::uint64_t{info.cpu_ticks[CPU_STATE_USER]} + info.cpu_ticks[CPU_STATE_SYSTEM] + info.cpu_ticks[CPU_STATE_NICE];
    t.total = t.busy + info.cpu_ticks[CPU_STATE_IDLE];
    return t;
#elif ASTRALA_WINDOWS
    // GetSystemTimes: kernel time includes idle time.
    FILETIME idle{}, kernel{}, user{};
    if (::GetSystemTimes(&idle, &kernel, &user) == FALSE) return std::nullopt;
    const auto u64 = [](const FILETIME& f) { return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    CpuTicks t;
    t.total = u64(kernel) + u64(user);
    t.busy = t.total - std::min(u64(idle), t.total);
    return t;
#else
    // Linux: the "cpu" line of /proc/stat: user nice system idle iowait irq softirq steal ...
    std::ifstream in("/proc/stat");
    std::string label;
    std::uint64_t user = 0, nice = 0, system = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    if (!(in >> label >> user >> nice >> system >> idle) || label != "cpu") return std::nullopt;
    in >> iowait >> irq >> softirq >> steal;
    CpuTicks t;
    t.busy = user + nice + system + irq + softirq + steal;
    t.total = t.busy + idle + iowait;
    return t;
#endif
}
}   // namespace

Json cpu_percent() {
    static std::mutex mu;
    static double cached_at = -1e18;
    static Json cached;
    static std::optional<CpuTicks> last;
    std::lock_guard lock(mu);
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - cached_at < 1.5) return cached;
    auto a = last;
    if (!a || now - cached_at > 30) {
        a = cpu_ticks();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    auto b = cpu_ticks();
    Json v;
    if (a && b && b->total > a->total) {
        const double pct = 100.0 * static_cast<double>(b->busy - a->busy) / static_cast<double>(b->total - a->total);
        v = Json(py_round(std::min(100.0, pct), 1));
    }
    last = b;
    cached = v;
    cached_at = now;
    return v;
}

Json swap_gb() {
#if ASTRALA_MACOS
    xsw_usage sw{};
    std::size_t len = sizeof sw;
    if (::sysctlbyname("vm.swapusage", &sw, &len, nullptr, 0) != 0) return Json();
    // sysctl prints megabytes with two decimals; insights.py parses that text and divides by 1024.
    const double total_mb = py_round(static_cast<double>(sw.xsu_total) / 1048576.0, 2);
    const double used_mb = py_round(static_cast<double>(sw.xsu_used) / 1048576.0, 2);
#elif ASTRALA_WINDOWS
    // The page file: commit limit minus physical memory (what Windows can page out), and the commit charge above RAM.
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (::GlobalMemoryStatusEx(&ms) == FALSE) return Json();
    const std::uint64_t total = ms.ullTotalPageFile > ms.ullTotalPhys ? ms.ullTotalPageFile - ms.ullTotalPhys : 0;
    const std::uint64_t committed = ms.ullTotalPageFile - ms.ullAvailPageFile;
    const std::uint64_t used = std::min(total, committed > ms.ullTotalPhys ? committed - ms.ullTotalPhys : 0);
    const double total_mb = py_round(static_cast<double>(total) / 1048576.0, 2);
    const double used_mb = py_round(static_cast<double>(used) / 1048576.0, 2);
#else
    // Linux: SwapTotal / SwapFree of /proc/meminfo (kB), rounded like the macOS figures.
    std::ifstream in("/proc/meminfo");
    std::string key, unit;
    std::uint64_t value = 0, total_kb = 0, free_kb = 0;
    bool have_total = false;
    while (in >> key >> value) {
        std::getline(in, unit);
        if (key == "SwapTotal:") {
            total_kb = value;
            have_total = true;
        } else if (key == "SwapFree:") {
            free_kb = value;
        }
    }
    if (!have_total) return Json();
    const double total_mb = py_round(static_cast<double>(total_kb) / 1024.0, 2);
    const double used_mb = py_round(static_cast<double>(total_kb - std::min(free_kb, total_kb)) / 1024.0, 2);
#endif
    return Json::object({{"total_gb", py_round(total_mb / 1024, 2)}, {"used_gb", py_round(used_mb / 1024, 2)}});
}

Json system_memory_gb(int digits) {
    auto m = proc::system_memory();
    if (!m) return Json();
    constexpr double gib = 1073741824.0;
    return Json::object({{"total_gb", py_round(static_cast<double>(m->total) / gib, 1)},
                         {"used_gb", py_round(static_cast<double>(m->used) / gib, digits)}});
}

Result<Json> recent_rate(db::Database& db, double now, double window) {
    const Json r = one(db, "SELECT COUNT(*) AS n, COALESCE(SUM(output_tokens),0) AS tok, MAX(ts) AS last FROM replies WHERE ts >= ?",
                       {db::Value(now - window)});
    const Json last = one(db, "SELECT tps, model FROM replies WHERE ts >= ? AND tps IS NOT NULL ORDER BY ts DESC LIMIT 1", {db::Value(now - 600)});
    return Json::object({{"window", window}, {"replies", r["n"]}, {"tokens_per_s", py_round(num(r["tok"]) / window, 2)},
                         {"last_reply_tps", r_(last["tps"], 1)}, {"last_model", last["model"]}});
}

// ------------------------------------------------------------------------------------------------ 5. admin
Result<Json> admin_usage(db::Database& db, const Range& rg, std::int64_t quota_default) {
    auto [start, end] = bounds(rg.start, rg.end, rg.now, 28);
    const double now = rg.now;
    std::vector<std::pair<std::string, Json>> users;
    if (has_table(db, "users")) {
        for (const auto& u : rows(db, "SELECT id, email, name, role, quota_tokens_day FROM users").items()) users.emplace_back(py_str(u["id"]), u);
    }
    auto user = [&](const Json& id) -> Json {
        for (const auto& [k, u] : users) {
            if (!id.is_null() && k == py_str(id)) return u;
        }
        return Json();
    };
    auto label_of = [](const Json& u, const Json& fallback) {
        return u["email"].truthy() ? u["email"] : u["name"].truthy() ? u["name"] : fallback;
    };
    auto pu = rows_r(db, "SELECT user_id AS key, COUNT(*) AS replies, COALESCE(SUM(prompt_tokens),0) AS prompt_tokens, "
                         "COALESCE(SUM(output_tokens),0) AS output_tokens, SUM(error IS NOT NULL) AS errors, COALESCE(SUM(elapsed),0) AS seconds "
                         "FROM replies WHERE ts >= ? AND ts <= ? GROUP BY user_id ORDER BY output_tokens DESC",
                     {db::Value(start), db::Value(end)});
    if (!pu) return std::unexpected(pu.error());
    Json per_user = Json::array();
    std::int64_t total = 0, errors = 0;
    for (const auto& r0 : pu->items()) {
        Json r = r0;
        r.set("label", label_of(user(r0["key"]), r0["key"]));
        r.set("error_rate", r0["replies"].int_or(0) ? Json(py_round(num(r0["errors"]) / num(r0["replies"]), 3)) : Json());
        r.set("seconds", r_(r0["seconds"], 1));
        total += r0["replies"].int_or(0);
        errors += r0["errors"].int_or(0);
        per_user.push_back(std::move(r));
    }
    const Range whole{start, end, now};
    auto pk = tokens_by(db, "apikey", whole, std::nullopt);
    if (!pk) return std::unexpected(pk.error());
    Json per_key = (*pk)["rows"];
    if (per_key.size() > 0 && has_table(db, "api_keys")) {
        std::map<std::string, Json> owners;
        for (const auto& k : rows(db, "SELECT id, user_id FROM api_keys").items()) owners[py_str(k["id"])] = k["user_id"];
        std::map<std::string, Json> errs;
        for (const auto& e : rows(db, "SELECT key_id, COUNT(*) AS n, SUM(status >= 400) AS bad FROM api_requests WHERE ts >= ? AND ts <= ? GROUP BY key_id",
                                  {db::Value(start), db::Value(end)}).items())
            errs[py_str(e["key_id"])] = e;
        for (auto& r : *per_key.mutable_items()) {
            const auto oit = owners.find(py_str(r["key"]));
            const Json o = oit == owners.end() ? Json() : oit->second;
            const Json u = user(o);
            r.set("owner", u["email"].truthy() ? u["email"] : o);
            const auto eit = errs.find(py_str(r["key"]));
            const Json e = eit == errs.end() ? Json() : eit->second;
            r.set("error_rate", e["n"].truthy() ? Json(py_round(num(e["bad"]) / num(e["n"]), 3)) : Json());
        }
    }
    auto pc = tokens_by(db, "channel", whole, std::nullopt);
    auto ta = tokens_by(db, "agent", whole, std::nullopt);
    if (!pc || !ta) return std::unexpected((!pc ? pc : ta).error());
    Json top = Json::array();
    for (std::size_t i = 0; i < (*ta)["rows"].size() && i < 10; ++i) top.push_back((*ta)["rows"][i]);
    Json by_model = rows(db, "SELECT model AS key, COUNT(*) AS replies, SUM(error IS NOT NULL) AS errors FROM replies "
                             "WHERE ts >= ? AND ts <= ? GROUP BY model ORDER BY errors DESC, replies DESC LIMIT 50",
                         {db::Value(start), db::Value(end)});
    for (auto& r : *by_model.mutable_items())
        r.set("error_rate", r["replies"].int_or(0) ? Json(py_round(num(r["errors"]) / num(r["replies"]), 3)) : Json());
    const Json tools = one(db, "SELECT COUNT(*) AS n, SUM(ok = 0) AS bad FROM tool_events WHERE ts >= ? AND ts <= ?", {db::Value(start), db::Value(end)});
    std::map<std::string, std::int64_t> used;
    for (const auto& r : rows(db, "SELECT user_id, COALESCE(SUM(COALESCE(prompt_tokens,0)+COALESCE(output_tokens,0)),0) AS n FROM replies WHERE ts > ? GROUP BY user_id",
                              {db::Value(now - 86400)}).items())
        used[py_str(r["user_id"])] = r["n"].int_or(0);
    std::vector<std::pair<double, Json>> quotas;
    for (const auto& [uid, u] : users) {
        const std::int64_t q = u["quota_tokens_day"].is_null() ? quota_default : u["quota_tokens_day"].int_or(0);
        const std::int64_t n = used.contains(uid) ? used[uid] : 0;
        const Json share = q ? Json(py_round(static_cast<double>(n) / static_cast<double>(q), 3)) : Json();
        const double key = q ? -num(share) : -static_cast<double>(n) / 1e12;
        quotas.emplace_back(key, Json::object({{"key", uid}, {"label", label_of(u, Json(uid))}, {"role", u["role"]}, {"quota", q},
                                               {"used_24h", n}, {"share", share}}));
    }
    std::ranges::stable_sort(quotas, [](const auto& a, const auto& b) { return a.first < b.first; });
    Json qj = Json::array();
    for (auto& [k, v] : quotas) qj.push_back(std::move(v));
    return Json::object({{"range", range_json(start, end)},
                         {"per_user", std::move(per_user)},
                         {"per_api_key", std::move(per_key)},
                         {"per_published_key", (*pc)["rows"]},
                         {"top_agents", std::move(top)},
                         {"errors_by_model", std::move(by_model)},
                         {"quotas", std::move(qj)},
                         {"error_rates", Json::object({{"replies", total ? Json(py_round(static_cast<double>(errors) / static_cast<double>(total), 3)) : Json()},
                                                       {"tools", tools["n"].truthy() ? Json(py_round(num(tools["bad"]) / num(tools["n"]), 3)) : Json()}})}});
}

// ------------------------------------------------------------------------------------------------ 6. alerts
Json alert_kinds() {
    return Json::object({{"tps_below", "Speed below (tok/s) for a model"},
                         {"error_rate_above", "Error rate above (%)"},
                         {"queue_wait_above", "Mean queue wait above (s)"},
                         {"disk_free_below", "Free disk space below (GB)"}});
}

bool is_host_kind(std::string_view kind) { return kind == "disk_free_below"; }

Result<Json> clean_alert(const Json& body) {
    const Json& kind = body["kind"];
    if (!kind.is_string() || !alert_kinds().contains(kind.str())) return fail("invalid", "Unknown alert kind.", 400);
    auto threshold = py_float(body["threshold"]);
    if (!threshold) return fail("invalid", "threshold must be a number.", 400);
    auto window = py_float(body["window_hours"].is_null() ? Json(24) : body["window_hours"]);
    if (!window) return fail("invalid", "threshold must be a number.", 400);
    if (!(0 <= *threshold && *threshold <= 1e6) || std::isnan(*threshold)) return fail("invalid", "threshold is out of range.", 400);
    if (!(0.25 <= *window && *window <= 24 * 28)) return fail("invalid", "window_hours must be between 0.25 and 672.", 400);
    Json model = body["model"].truthy() ? body["model"] : Json();
    if (kind.str() == "tps_below" && !model.truthy()) return fail("invalid", "Choose the model this speed alert watches.", 400);
    if (!model.is_null() && (!model.is_string() || code_points(model.str()) > 300)) return fail("invalid", "Bad model id.", 400);
    const Json* en = body.find("enabled");
    return Json::object({{"kind", kind}, {"threshold", *threshold}, {"window_hours", *window},
                         {"model", kind.str() == "tps_below" ? model : Json()}, {"enabled", (en == nullptr || en->truthy()) ? 1 : 0}});
}

Result<Json> evaluate(db::Database& db, const Json& alert, const Scope& scope, double now, const std::filesystem::path& disk_path) {
    const double start = now - num(alert["window_hours"]) * 3600;
    const std::string kind = alert["kind"].str();
    const double thr = num(alert["threshold"]);
    Json value;
    std::string msg;
    bool firing = false;
    if (kind == "tps_below") {
        const Where w = scope_where(scope, start, now, "ts", {}, alert["model"].is_string() ? alert["model"].str() : std::string());
        const Json r = one(db, std::format("SELECT AVG(tps) AS v FROM replies {} AND output_tokens >= {} AND tps IS NOT NULL", w.sql, kMinTpsTokens), w.args);
        value = r_(r["v"], 1);
        msg = std::format("{}: {} tok/s (alert below {:g})", py_repr(alert["model"]), py_repr(value), thr);
        firing = !value.is_null() && num(value) < thr;
    } else if (kind == "error_rate_above") {
        const Where w = scope_where(scope, start, now);
        const Json r = one(db, std::format("SELECT COUNT(*) AS n, SUM(error IS NOT NULL) AS bad FROM replies {}", w.sql), w.args);
        value = r["n"].truthy() ? Json(py_round(100.0 * num(r["bad"]) / num(r["n"]), 1)) : Json();
        msg = std::format("Error rate {}% (alert above {:g}%)", py_repr(value), thr);
        firing = !value.is_null() && num(value) > thr;
    } else if (kind == "queue_wait_above") {
        if (has_column(db, "replies", "queue_wait")) {
            const Where w = scope_where(scope, start, now);
            value = r_(one(db, std::format("SELECT AVG(queue_wait) AS v FROM replies {} AND queue_wait IS NOT NULL", w.sql), w.args)["v"], 2);
        }
        msg = !value.is_null() ? std::format("Mean queue wait {} s (alert above {:g} s)", py_repr(value), thr) : "Queue wait is not recorded yet";
        firing = !value.is_null() && num(value) > thr;
    } else {
        auto d = proc::disk_space(disk_path.empty() ? std::filesystem::path(".") : disk_path);
        if (d) value = Json(py_round(static_cast<double>(d->free) / 1e9, 1));
        msg = std::format("{} GB free on the data disk (alert below {:g} GB)", py_repr(value), thr);
        firing = !value.is_null() && num(value) < thr;
    }
    return Json::object({{"firing", firing}, {"value", value}, {"message", msg}, {"ts", now}});
}

// ------------------------------------------------------------------------------------------------ 6b. reports
bool report_name_ok(std::string_view name) {
    // ^astrala-report-(daily|weekly|manual)-\d{8}-\d{6}\.(json|csv|md)$  ($ also before a final newline; \d ASCII
    // here because file names that matter are ASCII; a non-ASCII digit name is refused, never served).
    std::string_view s = name;
    if (s.ends_with('\n')) s.remove_suffix(1);
    constexpr std::string_view pre = "astrala-report-";
    if (!s.starts_with(pre)) return false;
    s.remove_prefix(pre.size());
    bool kind = false;
    for (std::string_view k : {"daily-", "weekly-", "manual-"}) {
        if (s.starts_with(k)) {
            s.remove_prefix(k.size());
            kind = true;
            break;
        }
    }
    if (!kind || s.size() < 16) return false;
    for (std::size_t i = 0; i < 15; ++i) {
        if (i == 8 ? s[i] != '-' : !is_digit(s[i])) return false;
    }
    s.remove_prefix(15);
    return s == ".json" || s == ".csv" || s == ".md";
}

Json report_default() { return Json::object({{"frequency", "off"}, {"format", "md"}, {"keep", 14}}); }

Result<Json> clean_report_schedule(const Json& body, const Json& old) {
    Json out = report_default();
    if (old.is_object()) {
        for (const auto& [k, v] : old.members()) out.set(k, v);
    }
    if (body.contains("frequency")) {
        const Json& f = body["frequency"];
        if (!(f == Json("off") || f == Json("daily") || f == Json("weekly"))) return fail("invalid", "frequency must be off, daily or weekly.", 400);
        out.set("frequency", f);
    }
    if (body.contains("format")) {
        const Json& f = body["format"];
        if (!(f == Json("json") || f == Json("csv") || f == Json("md"))) return fail("invalid", "format must be json, csv or md.", 400);
        out.set("format", f);
    }
    if (body.contains("keep")) {
        auto k = py_int_strict(body["keep"]);
        if (!k) return fail("invalid", k.error(), 400);
        if (*k < 1 || *k > 365) return fail("invalid", "keep must be between 1 and 365.", 400);
        out.set("keep", *k);
    }
    return out;
}

namespace {
std::int64_t micros(double t) { return static_cast<std::int64_t>(std::floor(t * 1e6)); }
}   // namespace

Result<Json> report_data(db::Database& db, double start, double end) {
    auto t = db.one(std::format("SELECT COUNT(*) AS replies, COALESCE(SUM(prompt_tokens),0) AS prompt_tokens, COALESCE(SUM(output_tokens),0) AS output_tokens, "
                                "SUM(error IS NOT NULL) AS errors, COALESCE(SUM(elapsed),0) AS gen_seconds, "
                                "AVG(CASE WHEN output_tokens >= {} THEN tps END) AS avg_tps, AVG(ttft) AS avg_ttft, "
                                "COUNT(DISTINCT session_id) AS sessions FROM replies WHERE ts >= ? AND ts <= ?", kMinTpsTokens),
                    {db::Value(start), db::Value(end)});
    if (!t) return std::unexpected(t.error());
    const Json tj = *t ? db::to_json(**t, db::BlobPolicy::error).value_or(Json::object()) : Json::object();
    const Json tools = one(db, "SELECT COUNT(*) AS n, SUM(ok = 0) AS failed FROM tool_events WHERE ts >= ? AND ts <= ?", {db::Value(start), db::Value(end)});
    Json totals = Json::object();
    for (const auto& [k, v] : tj.members()) totals.set(k, is_real(v) ? Json(py_round(v.double_or(0), 2)) : or0(v));
    totals.set("tool_calls", or0(tools["n"]));
    totals.set("tool_failures", or0(tools["failed"]));
    const Range rg{start, end, end};
    auto bm = tokens_by(db, "model", rg, std::nullopt);
    auto ba = tokens_by(db, "agent", rg, std::nullopt);
    if (!bm || !ba) return std::unexpected((!bm ? bm : ba).error());
    auto first25 = [](const Json& rs) {
        Json out = Json::array();
        for (std::size_t i = 0; i < rs.size() && i < 25; ++i) out.push_back(rs[i]);
        return out;
    };
    return Json::object({{"from", clock::format_iso_local(micros(start), clock::Timespec::seconds)}, {"to", clock::format_iso_local(micros(end), clock::Timespec::seconds)},
                         {"totals", std::move(totals)}, {"by_model", first25((*bm)["rows"])}, {"by_agent", first25((*ba)["rows"])}});
}

Result<std::string> render_report(const Json& data, std::string_view fmt) {
    if (fmt == "json") return python_json_dumps(data, PythonDumpOptions{.ensure_ascii = false, .indent = 1});
    if (fmt == "csv") {
        Json rs = Json::array();
        for (const auto& [k, v] : data["totals"].members()) rs.push_back(Json::object({{"section", "totals"}, {"key", k}, {"label", k}, {"value", v}}));
        for (std::string_view sec : {"by_model", "by_agent"}) {
            for (const auto& r : data[sec].items())
                rs.push_back(Json::object({{"section", sec}, {"key", r["key"]}, {"label", r["label"]}, {"value", r["total_tokens"]},
                                           {"replies", r["replies"]}, {"output_tokens", r["output_tokens"]}, {"avg_tps", r["avg_tps"]}}));
        }
        return to_csv(rs, {"section", "key", "label", "value", "replies", "output_tokens", "avg_tps"});
    }
    std::vector<std::string> lines{"# Astrala usage report", "", std::format("{} to {}", py_repr(data["from"]), py_repr(data["to"])), "",
                                   "| Measure | Value |", "|---|---|"};
    for (const auto& [k, v] : data["totals"].members()) {
        std::string key = k;
        std::ranges::replace(key, '_', ' ');
        lines.push_back(std::format("| {} | {} |", key, v.is_null() ? std::string("–") : py_repr(v)));
    }
    for (auto [sec, title] : {std::pair<std::string_view, std::string_view>{"by_model", "By model"}, {"by_agent", "By agent"}}) {
        lines.insert(lines.end(), {"", std::format("## {}", title), "", "| Name | Replies | Output tokens | Total tokens | Mean tok/s |", "|---|---:|---:|---:|---:|"});
        if (data[sec].size() == 0) lines.emplace_back("| (none) | | | | |");
        for (const auto& r : data[sec].items()) {
            std::string label = py_repr(r["label"]);
            std::ranges::replace(label, '|', '/');
            lines.push_back(std::format("| {} | {} | {} | {} | {} |", label, py_repr(r["replies"]), py_repr(r["output_tokens"]),
                                        py_repr(r["total_tokens"]), r["avg_tps"].truthy() ? py_repr(r["avg_tps"]) : std::string("–")));
        }
    }
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) out += (i ? "\n" : "") + lines[i];
    return out + "\n";
}

Result<Json> write_report(db::Database& db, const std::filesystem::path& folder, std::string_view kind, std::string_view fmt, std::int64_t keep,
                          double now, std::optional<int> days) {
    const double span = static_cast<double>(days && *days ? *days : (kind == "weekly" ? 7 : 1)) * 86400;
    auto data = report_data(db, now - span, now);
    if (!data) return std::unexpected(data.error());
    auto content = render_report(*data, fmt);
    if (!content) return std::unexpected(content.error());
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (ec) return fail("io", ec.message(), 500);
    const auto c = clock::to_local(micros(now));
    const std::string name = std::format("astrala-report-{}-{:04}{:02}{:02}-{:02}{:02}{:02}.{}", kind, c.year, c.month, c.day, c.hour, c.minute, c.second, fmt);
    if (auto w = fs::write_file_atomic(folder / name, *content, 0644); !w) return std::unexpected(w.error());
    prune_reports(folder, keep);
    return Json::object({{"name", name}, {"size", static_cast<std::int64_t>(content->size())}});
}

Json list_reports(const std::filesystem::path& folder) {
    std::error_code ec;
    if (!std::filesystem::is_directory(folder, ec)) return Json::array();
    std::vector<std::pair<std::string, Json>> out;
    for (auto it = std::filesystem::directory_iterator(folder, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto& p = it->path();
        const std::string name = p.filename().string();
        if (it->is_symlink(ec) || !it->is_regular_file(ec) || !report_name_ok(name)) continue;
#if ASTRALA_WINDOWS
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (::GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa) == FALSE) continue;
        const std::uint64_t size = (static_cast<std::uint64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
        const std::uint64_t ft = (static_cast<std::uint64_t>(fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
        const double mtime = (static_cast<double>(ft) - 116444736000000000.0) / 1e7;   // 100 ns since 1601 -> s since 1970
        const auto stamp_at = name.find_first_of("0123456789");
        out.emplace_back(name.substr(stamp_at, 15), Json::object({{"name", name}, {"size", static_cast<std::int64_t>(size)}, {"ts", mtime}}));
#else
        struct stat st{};
        if (::stat(p.c_str(), &st) != 0) continue;
#if ASTRALA_MACOS
        const auto& mt = st.st_mtimespec;
#else
        const auto& mt = st.st_mtim;
#endif
        const double mtime = static_cast<double>(mt.tv_sec) + static_cast<double>(mt.tv_nsec) / 1e9;
        const auto stamp_at = name.find_first_of("0123456789");
        out.emplace_back(name.substr(stamp_at, 15), Json::object({{"name", name}, {"size", static_cast<std::int64_t>(st.st_size)}, {"ts", mtime}}));
#endif
    }
    std::ranges::stable_sort(out, [](const auto& a, const auto& b) { return a.first > b.first; });
    Json arr = Json::array();
    for (auto& [k, v] : out) arr.push_back(std::move(v));
    return arr;
}

std::int64_t prune_reports(const std::filesystem::path& folder, std::int64_t keep) {
    const Json items = list_reports(folder);
    std::int64_t n = 0;
    for (std::size_t i = static_cast<std::size_t>(std::max<std::int64_t>(1, keep)); i < items.size(); ++i) {
        std::error_code ec;
        if (std::filesystem::remove(folder / items[i]["name"].str(), ec) && !ec) ++n;
    }
    return n;
}

std::optional<std::filesystem::path> report_path(const std::filesystem::path& folder, std::string_view name) {
    if (!report_name_ok(name) || name.ends_with('\n')) return std::nullopt;
    const auto p = folder / std::string(name);
    std::error_code ec;
    if (std::filesystem::is_symlink(p, ec) || !std::filesystem::is_regular_file(p, ec)) return std::nullopt;
    const auto parent = std::filesystem::canonical(p, ec).parent_path();
    if (ec) return std::nullopt;
    const auto root = std::filesystem::canonical(folder, ec);
    if (ec || parent != root) return std::nullopt;
    return p;
}

Json purge(db::Database& db, double now, double days) {
    const double cut = now - days * 86400;
    auto count = [](const Result<db::ExecResult>& r) { return r ? r->rowcount : 0; };
    return Json::object({{"memory", count(db.execute("DELETE FROM insight_memory WHERE ts < ?", {db::Value(cut)}))},
                         {"model_events", count(db.execute("DELETE FROM insight_model_events WHERE ts < ?", {db::Value(cut)}))},
                         {"alert_state", count(db.execute("DELETE FROM insight_alert_state WHERE alert_id NOT IN (SELECT id FROM insight_alerts)"))}});
}

}   // namespace astrala::feat_runs::insights
