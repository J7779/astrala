// Aggregations for the Analytics page and exports of sessions and metrics. Port of astrala/analytics.py (_where,
// _hist, _avg, _median, _pct, summary, csv_safe, metrics_csv, metrics_json, _args_md, session_markdown,
// sessions_export). Local-time bucketing uses localtime_r / mktime as Python's naive datetime does.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <format>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "astrala/db/database.hpp"
#include "astrala/db/json.hpp"
#include "astrala/db/history.hpp"
#include "astrala/base/text.hpp"
#include "chats_internal.hpp"

namespace astrala::feat_chats {

namespace {

using db::Value;

constexpr double kRetentionDays = 28;          // db.RETENTION_DAYS
constexpr std::int64_t kMinTpsTokens = 8;      // analytics.MIN_TPS_TOKENS

struct TableCols {
    std::string_view name;
    std::vector<std::string_view> cols;
};
const std::vector<TableCols>& table_columns() {
    static const std::vector<TableCols> t = {
        {"replies", {"id", "ts", "session_id", "agent_id", "agent_name", "model", "provider", "subagent", "step", "prompt_tokens",
                     "cached_tokens", "output_tokens", "tps", "prompt_tps", "ttft", "elapsed", "context_size", "context_used",
                     "memory_gb", "finish_reason", "tool_calls", "error"}},
        {"tool_events", {"id", "ts", "session_id", "agent_id", "model", "name", "source", "ok", "duration", "subagent"}},
        {"approvals", {"id", "ts", "session_id", "agent_id", "model", "tool", "decision", "mode"}},
        {"downloads", {"id", "ts", "repo", "files", "bytes", "seconds", "status"}},
    };
    return t;
}

struct Where {
    std::string sql;
    std::vector<Value> args;
};

// analytics._where.
Where where_of(std::optional<double> start, std::optional<double> end, const std::optional<std::string>& agent,
               const std::optional<std::string>& model, std::string_view ts, bool has_agent, bool has_model,
               const std::optional<Scope>& scope) {
    std::vector<std::string> c;
    Where w;
    const Scope sc = scope.value_or(Scope{});
    if (sc.user) {
        c.emplace_back("user_id = ?");
        w.args.emplace_back(*sc.user);
    }
    if (has_agent) {
        if (sc.channel && !sc.channel->empty()) {
            c.emplace_back("channel = ?");
            w.args.emplace_back(*sc.channel);
        }
        if (sc.end_user && !sc.end_user->empty()) {
            c.emplace_back("end_user = ?");
            w.args.emplace_back(*sc.end_user);
        }
        if (sc.channels == true) c.emplace_back("channel IS NOT NULL");
        else if (sc.channels == false) c.emplace_back("channel IS NULL");
    }
    if (start && *start != 0) {
        c.push_back(std::string(ts) + " >= ?");
        w.args.emplace_back(*start);
    }
    if (end && *end != 0) {
        c.push_back(std::string(ts) + " <= ?");
        w.args.emplace_back(*end);
    }
    if (agent && !agent->empty() && has_agent) {
        c.emplace_back("agent_id = ?");
        w.args.emplace_back(*agent);
    }
    if (model && !model->empty() && has_model) {
        c.emplace_back("model = ?");
        w.args.emplace_back(*model);
    }
    for (std::size_t i = 0; i < c.size(); ++i) w.sql += (i == 0 ? "WHERE " : " AND ") + c[i];
    return w;
}

Result<std::vector<Json>> rows_json(db::Database& db, const std::string& sql, const std::vector<Value>& args) {
    auto rows = db.query(sql, args);
    if (!rows) return std::unexpected(rows.error());
    std::vector<Json> out;
    out.reserve(rows->size());
    for (const auto& r : *rows) {
        auto j = db::to_json(r, db::BlobPolicy::null);
        if (!j) return std::unexpected(j.error());
        out.push_back(std::move(*j));
    }
    return out;
}

// Python round(x, n) for floats: correctly rounded decimal, ties to even on the exact binary value.
double py_round(double x, int n) {
    const std::string s = std::format("{:.{}f}", x, n);
    return std::strtod(s.c_str(), nullptr);
}

double num(const Json& v) { return v.double_or(0.0); }
std::int64_t inum(const Json& v) { return v.is_number() ? v.int_or(static_cast<std::int64_t>(v.double_or(0))) : 0; }

// Sum of `x or 0` keeping Python's int/float distinction.
struct Sum {
    std::int64_t i = 0;
    double d = 0;
    bool real = false;
    void add(const Json& v) {
        if (!v.truthy() || !v.is_number()) return;
        if (v.is_int() && !real) i += v.int_or(0);
        else {
            if (!real) d = static_cast<double>(i);
            real = true;
            d += v.double_or(0);
        }
    }
    [[nodiscard]] Json json() const { return real ? Json(d) : Json(static_cast<long long>(i)); }
};

Json avg(const std::vector<double>& v) {
    if (v.empty()) return Json();
    double s = 0;
    for (const double x : v) s += x;
    return py_round(s / static_cast<double>(v.size()), 3);
}

Json median(std::vector<double> v) {
    if (v.empty()) return Json();
    std::ranges::sort(v);
    const std::size_t n = v.size();
    const double m = n % 2 == 1 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
    return py_round(m, 3);
}

Json pct(std::vector<double> v, double q) {
    if (v.empty()) return Json();
    std::ranges::sort(v);
    const auto idx = std::min(static_cast<std::size_t>(static_cast<double>(v.size()) * q), v.size() - 1);
    return py_round(v[idx], 3);
}

Json hist(const std::vector<double>& values, int bins, std::optional<double> lo_in, std::optional<double> hi_in) {
    Json out = Json::array();
    if (values.empty()) return out;
    const double lo = lo_in.value_or(*std::ranges::min_element(values));
    double hi = hi_in.value_or(*std::ranges::max_element(values));
    if (hi <= lo) hi = lo + 1;
    const double width = (hi - lo) / bins;
    std::vector<std::int64_t> n(static_cast<std::size_t>(bins), 0);
    for (const double v : values) {
        const double raw = std::trunc((v - lo) / width);
        long long i = raw > static_cast<double>(bins) ? bins : static_cast<long long>(raw);
        i = std::min<long long>(i, bins - 1);
        ++n[static_cast<std::size_t>(std::max<long long>(i, 0))];
    }
    for (int i = 0; i < bins; ++i)
        out.push_back(Json::object({{"x0", lo + i * width}, {"x1", lo + (i + 1) * width}, {"n", static_cast<long long>(n[static_cast<std::size_t>(i)])}}));
    return out;
}

// datetime.fromtimestamp(ts) truncated to the hour or the day, back to a timestamp (naive local time).
double bucket_key(double ts, bool hourly) {
    const auto secs = static_cast<std::time_t>(std::floor(ts));
    std::tm tm{};
#if ASTRALA_WINDOWS
    if (localtime_s(&tm, &secs) != 0) return ts;
#else
    if (localtime_r(&secs, &tm) == nullptr) return ts;
#endif
    tm.tm_min = 0;
    tm.tm_sec = 0;
    if (!hourly) tm.tm_hour = 0;
    tm.tm_isdst = -1;
    return static_cast<double>(std::mktime(&tm));
}

int local_hour(double ts) {
    const auto secs = static_cast<std::time_t>(std::floor(ts));
    std::tm tm{};
#if ASTRALA_WINDOWS
    if (localtime_s(&tm, &secs) != 0) return 0;
#else
    if (localtime_r(&secs, &tm) == nullptr) return 0;
#endif
    return tm.tm_hour;
}

// A dict key as json.dumps writes it (str as is, None -> "null", numbers as str()).
std::string key_text(const Json& v) {
    if (v.is_null()) return "null";
    if (v.is_bool()) return v.bool_or(false) ? "true" : "false";
    return py_str(v);
}

// Ordered dict keyed by a JSON value.
template <class T>
struct OrderedMap {
    std::vector<std::pair<Json, T>> items;
    std::map<std::string, std::size_t> index;
    T& at(const Json& key) {
        const std::string k = dumps(key);
        if (auto it = index.find(k); it != index.end()) return items[it->second].second;
        index.emplace(k, items.size());
        items.emplace_back(key, T{});
        return items.back().second;
    }
};

struct GroupAcc {
    std::int64_t replies = 0;
    Sum output_tokens, prompt_tokens;
    double elapsed = 0;
    std::vector<double> tps, ttft;
    Json label;
};

bool counts_for_tps(const Json& r) { return r["tps"].truthy() && inum(r["output_tokens"]) >= kMinTpsTokens; }

Json group(const std::vector<const Json*>& rows, std::string_view field, std::string_view label_field) {
    OrderedMap<GroupAcc> g;
    for (const Json* r : rows) {
        const Json& kv = (*r)[field];
        GroupAcc& x = g.at(kv.truthy() ? kv : Json("unknown"));
        ++x.replies;
        x.output_tokens.add((*r)["output_tokens"]);
        x.prompt_tokens.add((*r)["prompt_tokens"]);
        if ((*r)["elapsed"].truthy()) x.elapsed += num((*r)["elapsed"]);
        if (counts_for_tps(*r)) x.tps.push_back(num((*r)["tps"]));
        if (!(*r)["ttft"].is_null()) x.ttft.push_back(num((*r)["ttft"]));
        if (!label_field.empty() && (*r)[label_field].truthy()) x.label = (*r)[label_field];
    }
    std::vector<std::pair<double, Json>> out;
    for (auto& [k, v] : g.items) {
        out.emplace_back(num(v.output_tokens.json()),
                         Json::object({{"key", k}, {"label", v.label.truthy() ? v.label : k}, {"replies", static_cast<long long>(v.replies)},
                                       {"output_tokens", v.output_tokens.json()}, {"prompt_tokens", v.prompt_tokens.json()},
                                       {"tps", avg(v.tps)}, {"ttft", avg(v.ttft)}, {"seconds", py_round(v.elapsed, 1)}}));
    }
    std::ranges::stable_sort(out, [](const auto& a, const auto& b) { return -a.first < -b.first; });
    Json arr = Json::array();
    for (auto& [_, j] : out) arr.push_back(std::move(j));
    return arr;
}

// csv.writer (excel dialect) for one row.
std::string csv_row(const std::vector<std::string>& cells) {
    std::string out;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        if (i != 0) out += ',';
        const std::string& c = cells[i];
        const bool quote = c.find_first_of(",\"\r\n") != std::string::npos || (cells.size() == 1 && c.empty());
        if (!quote) {
            out += c;
            continue;
        }
        out += '"';
        for (const char ch : c) {
            if (ch == '"') out += '"';
            out += ch;
        }
        out += '"';
    }
    out += "\r\n";
    return out;
}

}   // namespace

bool known_metrics_table(std::string_view table) noexcept {
    return std::ranges::any_of(table_columns(), [&](const TableCols& t) { return t.name == table; });
}

std::string csv_safe(std::string_view cell) {
    if (!cell.empty() && std::string_view("=+-@\t\r\n").find(cell.front()) != std::string_view::npos) return "'" + std::string(cell);
    return std::string(cell);
}

Result<Json> analytics_summary(db::Database& db, std::optional<double> start_in, std::optional<double> end_in,
                               const std::optional<std::string>& agent, const std::optional<std::string>& model,
                               const std::optional<Scope>& scope, double now) {
    const double end = end_in && *end_in != 0 ? *end_in : now;
    const double start = start_in && *start_in != 0 ? *start_in : now - kRetentionDays * 86400;
    const Where w = where_of(start, end, agent, model, "ts", true, true, scope);
    auto replies = rows_json(db, "SELECT * FROM replies " + w.sql + " ORDER BY ts", w.args);
    if (!replies) return std::unexpected(replies.error());
    auto tools = rows_json(db, "SELECT * FROM tool_events " + w.sql + " ORDER BY ts", w.args);
    if (!tools) return std::unexpected(tools.error());
    auto approvals = rows_json(db, "SELECT * FROM approvals " + w.sql + " ORDER BY ts", w.args);
    if (!approvals) return std::unexpected(approvals.error());
    const Where w2 = where_of(start, end, std::nullopt, std::nullopt, "ts", false, true, scope);
    auto downloads = rows_json(db, "SELECT * FROM downloads " + w2.sql + " ORDER BY ts", w2.args);
    if (!downloads) return std::unexpected(downloads.error());
    const Where ws = where_of(start, end, agent, model, "updated", true, true, scope);
    auto sessions = rows_json(db, "SELECT id, agent_id, agent_name, model, created, updated, message_count FROM sessions " + ws.sql, ws.args);
    if (!sessions) return std::unexpected(sessions.error());

    const double span = end - start;
    const bool hourly = span <= 2 * 86400 + 60;
    struct Bucket {
        double t;
        std::int64_t replies = 0;
        Sum output_tokens, prompt_tokens, cached_tokens;
        std::vector<double> tps, ttft;
        std::set<std::string> sessions;
        std::int64_t tool_calls = 0, tool_failures = 0, errors = 0;
        Sum download_bytes;
    };
    std::map<double, Bucket> buckets;
    double t = bucket_key(start, hourly);
    for (int guard = 0; t <= end && guard < 1000; ++guard) {
        buckets.try_emplace(t, Bucket{.t = t});
        t = bucket_key(hourly ? t + 3600 : t + 86400 + 3700, hourly);   // +3700 steps over DST changes
    }
    auto slot = [&](const Json& ts) -> Bucket* {
        auto it = buckets.find(bucket_key(num(ts), hourly));
        return it == buckets.end() ? nullptr : &it->second;
    };
    for (const Json& r : *replies) {
        Bucket* b = slot(r["ts"]);
        if (b == nullptr) continue;
        ++b->replies;
        b->output_tokens.add(r["output_tokens"]);
        b->prompt_tokens.add(r["prompt_tokens"]);
        b->cached_tokens.add(r["cached_tokens"]);
        if (counts_for_tps(r)) b->tps.push_back(num(r["tps"]));
        if (!r["ttft"].is_null()) b->ttft.push_back(num(r["ttft"]));
        if (r["session_id"].truthy()) b->sessions.insert(dumps(r["session_id"]));
        if (r["error"].truthy()) ++b->errors;
    }
    for (const Json& e : *tools) {
        if (Bucket* b = slot(e["ts"])) {
            ++b->tool_calls;
            if (!e["ok"].truthy()) ++b->tool_failures;
        }
    }
    for (const Json& d : *downloads) {
        if (Bucket* b = slot(d["ts"])) b->download_bytes.add(d["bytes"]);
    }
    Json series = Json::array();
    for (const auto& [key, b] : buckets) {
        series.push_back(Json::object({{"t", b.t}, {"replies", static_cast<long long>(b.replies)}, {"output_tokens", b.output_tokens.json()},
                                       {"prompt_tokens", b.prompt_tokens.json()}, {"cached_tokens", b.cached_tokens.json()},
                                       {"tool_calls", static_cast<long long>(b.tool_calls)}, {"tool_failures", static_cast<long long>(b.tool_failures)},
                                       {"errors", static_cast<long long>(b.errors)}, {"download_bytes", b.download_bytes.json()},
                                       {"tps", avg(b.tps)}, {"ttft", avg(b.ttft)}, {"sessions", static_cast<long long>(b.sessions.size())}}));
    }

    struct ToolAcc {
        std::int64_t calls = 0, failures = 0;
        std::vector<double> duration;
        Json source;
    };
    OrderedMap<ToolAcc> tool_groups;
    for (const Json& e : *tools) {
        ToolAcc& x = tool_groups.at(e["name"]);
        ++x.calls;
        if (!e["ok"].truthy()) ++x.failures;
        x.source = e["source"];
        if (!e["duration"].is_null()) x.duration.push_back(num(e["duration"]));
    }
    std::vector<std::pair<std::int64_t, Json>> tool_rows;
    for (auto& [k, v] : tool_groups.items) {
        tool_rows.emplace_back(v.calls, Json::object({{"name", k}, {"source", v.source}, {"calls", static_cast<long long>(v.calls)},
                                                     {"failures", static_cast<long long>(v.failures)},
                                                     {"fail_rate", py_round(static_cast<double>(v.failures) / static_cast<double>(v.calls), 3)},
                                                     {"avg_duration", avg(v.duration)}}));
    }
    std::ranges::stable_sort(tool_rows, [](const auto& a, const auto& b) { return a.first > b.first; });

    OrderedMap<std::int64_t> decisions;
    for (const Json& ap : *approvals) ++decisions.at(ap["decision"]);
    OrderedMap<OrderedMap<std::int64_t>> by_tool;
    for (const Json& ap : *approvals) ++by_tool.at(ap["tool"]).at(ap["decision"]);

    std::vector<double> tps_all, ttft_all, ctx_pct;
    std::vector<const Json*> all, with_sub;
    Json max_mem;
    for (const Json& r : *replies) {
        all.push_back(&r);
        if (r["subagent"].truthy()) with_sub.push_back(&r);
        if (counts_for_tps(r)) tps_all.push_back(num(r["tps"]));
        if (!r["ttft"].is_null()) ttft_all.push_back(num(r["ttft"]));
        if (r["context_used"].truthy() && r["context_size"].truthy())
            ctx_pct.push_back(100.0 * num(r["context_used"]) / num(r["context_size"]));
        if (r["memory_gb"].truthy() && (max_mem.is_null() || num(r["memory_gb"]) > num(max_mem))) max_mem = r["memory_gb"];
    }
    Json hours = Json::array();
    std::vector<std::int64_t> hour_counts(24, 0);
    for (const Json& r : *replies) ++hour_counts[static_cast<std::size_t>(local_hour(num(r["ts"])))];
    for (const auto h : hour_counts) hours.push_back(static_cast<long long>(h));
    std::vector<double> lengths;
    for (const Json& s : *sessions) lengths.push_back(num(s["message_count"]));
    OrderedMap<std::int64_t> finish;
    for (const Json& r : *replies) {
        const Json& f = r["finish_reason"];
        ++finish.at(f.truthy() ? f : Json(r["error"].truthy() ? "error" : "unknown"));
    }
    struct CtxAcc {
        Json max_used = Json(0);
        Json size;
        std::vector<double> avg;
    };
    OrderedMap<CtxAcc> ctx_by_model;
    for (const Json& r : *replies) {
        if (!r["context_used"].truthy()) continue;
        CtxAcc& x = ctx_by_model.at(r["model"].truthy() ? r["model"] : Json("unknown"));
        if (num(r["context_used"]) > num(x.max_used)) x.max_used = r["context_used"];
        if (r["context_size"].truthy()) x.size = r["context_size"];
        x.avg.push_back(num(r["context_used"]));
    }

    Sum out_tok, prompt_tok, cached_tok, dl_bytes;
    double gen = 0;
    std::int64_t errors = 0, sub_replies = 0, tool_failures = 0;
    for (const Json& r : *replies) {
        out_tok.add(r["output_tokens"]);
        prompt_tok.add(r["prompt_tokens"]);
        cached_tok.add(r["cached_tokens"]);
        if (r["elapsed"].truthy()) gen += num(r["elapsed"]);
        if (r["error"].truthy()) ++errors;
        if (r["subagent"].truthy() && r["subagent"].string_or("") != "compact") ++sub_replies;
    }
    for (const Json& e : *tools) if (!e["ok"].truthy()) ++tool_failures;
    for (const Json& d : *downloads) dl_bytes.add(d["bytes"]);
    std::int64_t denied = 0;
    for (const auto& [k, v] : decisions.items) if (k.string_or("") == "deny" && k.is_string()) denied = v;

    Json totals = Json::object({
        {"replies", static_cast<long long>(replies->size())}, {"sessions", static_cast<long long>(sessions->size())},
        {"output_tokens", out_tok.json()}, {"prompt_tokens", prompt_tok.json()}, {"cached_tokens", cached_tok.json()},
        {"avg_tps", avg(tps_all)}, {"median_tps", median(tps_all)}, {"p95_tps", pct(tps_all, 0.95)},
        {"avg_ttft", avg(ttft_all)}, {"median_ttft", median(ttft_all)}, {"p95_ttft", pct(ttft_all, 0.95)},
        {"gen_seconds", py_round(gen, 1)}, {"tool_calls", static_cast<long long>(tools->size())},
        {"tool_failures", static_cast<long long>(tool_failures)}, {"approvals", static_cast<long long>(approvals->size())},
        {"denied", static_cast<long long>(denied)}, {"errors", static_cast<long long>(errors)},
        {"download_bytes", dl_bytes.json()}, {"downloads", static_cast<long long>(downloads->size())},
        {"avg_session_length", avg(lengths)}, {"subagent_replies", static_cast<long long>(sub_replies)}, {"max_memory_gb", max_mem},
    });

    Json ctx_models = Json::array();
    for (auto& [k, v] : ctx_by_model.items)
        ctx_models.push_back(Json::object({{"model", k}, {"max_used", v.max_used}, {"size", v.size}, {"avg_used", avg(v.avg)}}));
    Json tools_out = Json::array();
    for (auto& [_, j] : tool_rows) tools_out.push_back(std::move(j));
    auto sorted_counts = [](const OrderedMap<std::int64_t>& m, std::string_view name) {
        std::vector<std::pair<std::int64_t, Json>> v;
        for (const auto& [k, n] : m.items) v.emplace_back(n, Json::object({{std::string(name), k}, {"n", static_cast<long long>(n)}}));
        std::ranges::stable_sort(v, [](const auto& a, const auto& b) { return a.first > b.first; });
        Json out = Json::array();
        for (auto& [_, j] : v) out.push_back(std::move(j));
        return out;
    };
    Json approvals_by_tool = Json::array();
    for (const auto& [k, m] : by_tool.items) {
        Json row = Json::object({{"tool", k}});
        for (const auto& [d, n] : m.items) row.set(key_text(d), static_cast<long long>(n));
        approvals_by_tool.push_back(std::move(row));
    }
    Json dl = Json::array();
    const std::size_t from = downloads->size() > 50 ? downloads->size() - 50 : 0;
    for (std::size_t i = from; i < downloads->size(); ++i) {
        const Json& d = (*downloads)[i];
        dl.push_back(Json::object({{"ts", d["ts"]}, {"repo", d["repo"]}, {"bytes", d["bytes"]}, {"seconds", d["seconds"]}, {"status", d["status"]}}));
    }
    // analytics._filters: the pickers name only the scoped account's agents and models (Python fix of 2026-12-09).
    const std::optional<std::string> filter_user = scope ? scope->user : std::nullopt;
    const std::string fw = filter_user ? "WHERE user_id = ?" : "";
    std::vector<Value> fa;
    if (filter_user) fa.emplace_back(*filter_user);
    auto agents = rows_json(db, "SELECT agent_id AS id, MAX(agent_name) AS name FROM replies " + fw + " GROUP BY agent_id ORDER BY name", fa);
    if (!agents) return std::unexpected(agents.error());
    auto models = rows_json(db, "SELECT DISTINCT model FROM replies " + (fw.empty() ? std::string("WHERE") : fw + " AND") +
                                    " model IS NOT NULL ORDER BY model", fa);
    if (!models) return std::unexpected(models.error());
    Json agents_j = Json::array(), models_j = Json::array();
    for (auto& a : *agents) agents_j.push_back(std::move(a));
    for (const auto& m : *models) models_j.push_back(m["model"]);

    std::vector<const Json*> provider_rows = all;
    return Json::object({
        {"range", Json::object({{"from", start_in && *start_in != 0 ? Json(*start_in) : Json(start)}, {"to", end_in && *end_in != 0 ? Json(*end_in) : Json(end)},
                                {"bucket", hourly ? "hour" : "day"}})},
        {"retention_days", static_cast<long long>(kRetentionDays)}, {"totals", std::move(totals)}, {"series", std::move(series)},
        {"tps_hist", hist(tps_all, 12, 0.0, std::nullopt)}, {"ttft_hist", hist(ttft_all, 12, 0.0, std::nullopt)},
        {"context_hist", hist(ctx_pct, 10, 0.0, 100.0)}, {"context_by_model", std::move(ctx_models)},
        {"by_model", group(all, "model", "")}, {"by_provider", group(all, "provider", "")},
        {"by_agent", group(all, "agent_id", "agent_name")}, {"by_subagent", group(with_sub, "subagent", "")},
        {"tools", std::move(tools_out)}, {"approvals", sorted_counts(decisions, "decision")},
        {"approvals_by_tool", std::move(approvals_by_tool)},
        {"session_lengths", lengths.empty() ? Json::array() : hist(lengths, 10, 0.0, std::nullopt)},
        {"hours", std::move(hours)}, {"finish_reasons", sorted_counts(finish, "reason")}, {"downloads", std::move(dl)},
        {"filters", Json::object({{"agents", std::move(agents_j)}, {"models", std::move(models_j)}})},
    });
}

Result<std::string> metrics_csv(db::Database& db, std::string_view table_in, const std::optional<std::string>& agent,
                                std::optional<double> start, std::optional<double> end, const std::optional<std::string>& model,
                                const std::optional<Scope>& scope) {
    const TableCols* tc = &table_columns().front();
    for (const auto& t : table_columns()) if (t.name == table_in) tc = &t;
    const bool dl = tc->name == "downloads";
    const Where w = where_of(start, end, agent, model, "ts", !dl, !dl, scope);
    std::string cols;
    for (std::size_t i = 0; i < tc->cols.size(); ++i) cols += (i == 0 ? "" : ", ") + std::string(tc->cols[i]);
    auto rows = db.query("SELECT " + cols + " FROM " + std::string(tc->name) + " " + w.sql + " ORDER BY ts", w.args);
    if (!rows) return std::unexpected(rows.error());
    std::vector<std::string> header;
    for (const auto c : tc->cols) header.emplace_back(c == "ts" ? "time" : c);
    std::string out = csv_row(header);
    for (const auto& r : *rows) {
        std::vector<std::string> cells;
        for (const auto c : tc->cols) {
            const Value& v = r[c];
            if (c == "ts" && v.truthy()) {
                cells.push_back(local_iso_seconds(v.as_double().value_or(0)));
                continue;
            }
            auto j = db::to_json(v, db::BlobPolicy::null);
            const Json jv = j ? std::move(*j) : Json();
            if (jv.is_null()) cells.emplace_back();
            else if (jv.is_string()) cells.push_back(csv_safe(jv.str()));
            else cells.push_back(py_str(jv));
        }
        out += csv_row(cells);
    }
    return out;
}

Result<Json> metrics_json(db::Database& db, const std::optional<std::string>& agent, std::optional<double> start,
                          std::optional<double> end, const std::optional<std::string>& model, const std::optional<Scope>& scope,
                          double now) {
    Json out = Json::object({{"exported", local_iso_seconds(now)}, {"agent", agent && !agent->empty() ? Json(*agent) : Json("all")},
                             {"retention_days", static_cast<long long>(kRetentionDays)}});
    for (const auto& t : table_columns()) {
        const bool dl = t.name == "downloads";
        const Where w = where_of(start, end, agent, model, "ts", !dl, !dl, scope);
        std::string cols;
        for (std::size_t i = 0; i < t.cols.size(); ++i) cols += (i == 0 ? "" : ", ") + std::string(t.cols[i]);
        auto rows = rows_json(db, "SELECT " + cols + " FROM " + std::string(t.name) + " " + w.sql + " ORDER BY ts", w.args);
        if (!rows) return std::unexpected(rows.error());
        Json arr = Json::array();
        for (auto& r : *rows) arr.push_back(std::move(r));
        out.set(t.name, std::move(arr));
    }
    return out;
}

namespace {

std::vector<std::string_view> split_nl(std::string_view s) { return text::split(s, '\n'); }

std::string text_of(const Json& v) { return v.is_string() ? v.str() : (v.truthy() ? py_str(v) : std::string()); }

struct Md {
    std::string h;
    std::vector<std::string> lines;
    std::map<std::string, const Json*> results;

    void add_lines(const std::string& pad, std::string_view text_value) {
        for (const auto l : split_nl(text_value)) lines.push_back(pad + std::string(l));
    }

    void render(const Json& messages, int depth) {
        std::string pad;
        for (int i = 0; i < depth; ++i) pad += "> ";
        std::map<std::string, const Json*> local;
        for (const Json& m : messages.items())
            if (m["role"].string_or("") == "tool") local[dumps(m["tool_call_id"])] = &m;
        for (const Json& m : messages.items()) {
            if (!m.is_object()) continue;
            const std::string_view role = m["role"].string_or("");
            if (role == "user") {
                lines.push_back(pad + h + "# User");
                lines.emplace_back();
                add_lines(pad, text_of(m["content"]));
                lines.emplace_back();
                if (truthy(m, "images")) {
                    lines.push_back(std::format("{}_[{} image(s) attached]_", pad, m["images"].size()));
                    lines.emplace_back();
                }
            } else if (role == "summary") {
                lines.push_back(pad + h + "# Summary of earlier conversation");
                lines.emplace_back();
                add_lines(pad, text_of(m["content"]));
                lines.emplace_back();
            } else if (role == "notice") {
                lines.push_back(pad + "> _" + py_str(m["content"]) + "_");
                lines.emplace_back();
            } else if (role == "assistant") {
                lines.push_back(pad + h + "# Assistant" + (truthy(m, "topic") ? " (" + py_str(m["topic"]) + ")" : std::string()));
                lines.emplace_back();
                if (truthy(m, "reasoning_content")) {
                    lines.push_back(pad + "<details><summary>Reasoning</summary>");
                    lines.emplace_back();
                    add_lines(pad, text_of(m["reasoning_content"]));
                    lines.emplace_back();
                    lines.push_back(pad + "</details>");
                    lines.emplace_back();
                }
                if (truthy(m, "content")) {
                    add_lines(pad, text_of(m["content"]));
                    lines.emplace_back();
                }
                for (const Json& c : m["tool_calls"].items()) {
                    if (!c.is_object()) continue;
                    lines.push_back(pad + "**Tool call: `" + py_str(c["name"]) + "`**");
                    lines.emplace_back();
                    lines.push_back(pad + "```json");
                    add_lines(pad, dumps_indent(c["arguments"], 1));
                    lines.push_back(pad + "```");
                    lines.emplace_back();
                    if (truthy(c, "sub")) render(c["sub"], depth + 1);
                    const std::string key = dumps(c["id"]);
                    const Json* res = nullptr;
                    if (auto it = local.find(key); it != local.end()) res = it->second;
                    else if (auto it2 = results.find(key); it2 != results.end()) res = it2->second;
                    if (res != nullptr) {
                        const std::string body(cp_prefix(text_of((*res)["content"]), 4000));
                        lines.push_back(pad + "Result" + (truthy(*res, "is_error") ? " (error)" : "") + ":");
                        lines.emplace_back();
                        lines.push_back(pad + "```");
                        add_lines(pad, body);
                        lines.push_back(pad + "```");
                        lines.emplace_back();
                    }
                }
                if (truthy(m, "sources")) {
                    std::string s = pad + "Sources: ";
                    bool first = true;
                    for (const Json& src : m["sources"].items()) {
                        if (!first) s += "; ";
                        first = false;
                        s += "[" + py_str(src["n"]) + "] " + py_str(src["title"]);
                    }
                    lines.push_back(std::move(s));
                    lines.emplace_back();
                }
                const Json& st = m["stats"];
                if (st.is_object() && truthy(st, "output_tokens")) {
                    std::string bits = py_str(st["output_tokens"]) + " tokens";
                    if (truthy(st, "tps")) bits += " · " + py_str(st["tps"]) + " tok/s";
                    if (st.contains("ttft") && !st["ttft"].is_null()) bits += " · first token " + py_str(st["ttft"]) + " s";
                    lines.push_back(pad + "_" + bits + "_");
                    lines.emplace_back();
                }
            }
        }
    }
};

}   // namespace

std::string session_markdown(const Json& chat, int level, double now) {
    Md md;
    md.h = std::string(static_cast<std::size_t>(level), '#');
    const Json& upd = chat["updated"];
    const std::string when = local_stamp(upd.truthy() ? num(upd) : now);
    md.lines.push_back(md.h + " " + (chat["title"].truthy() ? py_str(chat["title"]) : std::string("Chat")));
    md.lines.emplace_back();
    md.lines.push_back("_" + (chat["agent_name"].truthy() ? py_str(chat["agent_name"]) : std::string("Astrala")) + " · " +
                       (chat["model"].truthy() ? py_str(chat["model"]) : std::string("unknown model")) + " · " + when + "_");
    md.lines.emplace_back();
    for (const Json& m : chat["messages"].items())
        if (m["role"].string_or("") == "tool") md.results[dumps(m["tool_call_id"])] = &m;
    md.render(chat["messages"], 0);
    return std::string(py_rstrip(text::join(md.lines, "\n"))) + "\n";
}

Result<std::pair<std::string, std::string>> sessions_export(db::Database& db, bool markdown, const std::optional<std::string>& agent,
                                                            const std::optional<Scope>& scope, double now) {
    const Where w = where_of(std::nullopt, std::nullopt, agent, std::nullopt, "ts", true, true, scope);
    auto rows = db.query("SELECT transcript FROM sessions " + w.sql + " ORDER BY updated DESC", w.args);
    if (!rows) return std::unexpected(rows.error());
    std::vector<Json> chats;
    for (const auto& r : *rows) {
        auto j = Json::parse(r.text_or("transcript", "{}"));
        if (!j) return std::unexpected(j.error());
        chats.push_back(std::move(*j));
    }
    if (markdown) {
        std::string out = std::format("# Astrala sessions ({})\n\n_Exported {}_\n\n---\n\n", chats.size(), local_stamp(now));
        for (std::size_t i = 0; i < chats.size(); ++i) {
            if (i != 0) out += "\n\n---\n\n";
            out += session_markdown(chats[i], 2, now);
        }
        return std::pair{std::move(out), std::string("text/markdown; charset=utf-8")};
    }
    Json arr = Json::array();
    for (auto& c : chats) arr.push_back(std::move(c));
    Json doc = Json::object({{"exported", local_iso_seconds(now)}, {"agent", agent && !agent->empty() ? Json(*agent) : Json("all")},
                             {"sessions", std::move(arr)}});
    return std::pair{dumps_indent(doc, 1), std::string("application/json")};
}

}   // namespace astrala::feat_chats
