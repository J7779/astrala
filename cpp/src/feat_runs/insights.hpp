// Python matched: astrala/insights.py (every function; the C++ names are the Python names).
// Scope: Python's scope dict is only ever {"user": id} or None here (features/insights.py _scope / _role_scope), so it
// is an optional account id.
#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/db/database.hpp"

namespace astrala::feat_runs::insights {

using Scope = std::optional<std::string>;   // account id, or nullopt = everyone

inline constexpr double kMaxSpanDays = 92;
inline constexpr int kMinTpsTokens = 8;
inline constexpr std::size_t kRecentReplies = 200;
inline constexpr double kMaxPoints = 400;
inline constexpr std::int64_t kMaxAlerts = 50;
inline constexpr double kRetentionDays = 28;   // db.RETENTION_DAYS

// Python round(x, n) on a double (correctly rounded, ties to even on the exact binary value).
[[nodiscard]] double py_round(double x, int n);
// _r(v, n): null stays null, otherwise round(float(v), n) as a real.
[[nodiscard]] Json r_(const Json& v, int n = 3);
// str(v) for messages: None, True, repr of floats.
[[nodiscard]] std::string py_repr(const Json& v);
// float(v): the value, or the message Python's ValueError / TypeError carries.
[[nodiscard]] std::expected<double, std::string> py_float(const Json& v);
// int(v) as Python does for JSON values (bool, int, float truncated, decimal text).
[[nodiscard]] std::expected<std::int64_t, std::string> py_int_strict(const Json& v);

[[nodiscard]] std::pair<double, double> bounds(std::optional<double> start, std::optional<double> end, double now,
                                               double default_days = 7);
[[nodiscard]] bool has_table(db::Database& db, std::string_view name);
[[nodiscard]] bool has_column(db::Database& db, std::string_view table, std::string_view col);
[[nodiscard]] std::int64_t bucket_size(double start, double end);
// to_csv(rows, cols) (csv.writer defaults; text cells through _csv_safe).
[[nodiscard]] std::string to_csv(const Json& rows, const std::vector<std::string>& cols);

struct Range {
    std::optional<double> start, end;
    double now = 0;
};

[[nodiscard]] Result<Json> latency(db::Database& db, const Range& r, const Scope& scope, const std::string& agent,
                                   const std::string& model, int tz);
[[nodiscard]] Result<Json> heatmap(db::Database& db, const Range& r, const Scope& scope, int tz);
[[nodiscard]] Result<Json> memory_timeline(db::Database& db, const Range& r);
[[nodiscard]] Result<Json> context_growth(db::Database& db, const Range& r, const Scope& scope, int limit = 8);
inline constexpr std::string_view kTokenDims[] = {"provider", "model", "agent", "channel", "apikey"};
[[nodiscard]] const std::vector<std::string>& token_cols();
[[nodiscard]] Result<Json> tokens_by(db::Database& db, std::string_view dim, const Range& r, const Scope& scope);
[[nodiscard]] std::pair<std::string, std::string> parse_quant(std::string_view model_id);
[[nodiscard]] Result<Json> quantization(db::Database& db, const Range& r, const Scope& scope);
[[nodiscard]] Result<Json> ratings(db::Database& db, const Range& r, const Scope& scope, int tz);

[[nodiscard]] Json default_prefs();
[[nodiscard]] std::string size_class(std::string_view model_id);
// clean_prefs: Error{"invalid"} with Python's text (400).
[[nodiscard]] Result<Json> clean_prefs(const Json& body, const Json& old);
[[nodiscard]] Result<Json> energy_cost(db::Database& db, const Json& prefs, const Range& r, const Scope& scope);

[[nodiscard]] Json cpu_percent();      // null when unknown
[[nodiscard]] Json swap_gb();          // {"total_gb", "used_gb"} or null
[[nodiscard]] Json system_memory_gb(int digits);   // {"total_gb", "used_gb"} or null
[[nodiscard]] Result<Json> recent_rate(db::Database& db, double now, double window = 60.0);
[[nodiscard]] Result<Json> admin_usage(db::Database& db, const Range& r, std::int64_t quota_default);

[[nodiscard]] Json alert_kinds();      // ALERT_KINDS (ordered)
[[nodiscard]] bool is_host_kind(std::string_view kind);
[[nodiscard]] Result<Json> clean_alert(const Json& body);
[[nodiscard]] Result<Json> evaluate(db::Database& db, const Json& alert, const Scope& scope, double now,
                                    const std::filesystem::path& disk_path);

[[nodiscard]] bool report_name_ok(std::string_view name);
[[nodiscard]] Json report_default();
[[nodiscard]] Result<Json> clean_report_schedule(const Json& body, const Json& old);
[[nodiscard]] Result<Json> report_data(db::Database& db, double start, double end);
[[nodiscard]] Result<std::string> render_report(const Json& data, std::string_view fmt);
[[nodiscard]] Result<Json> write_report(db::Database& db, const std::filesystem::path& folder, std::string_view kind,
                                        std::string_view fmt, std::int64_t keep, double now, std::optional<int> days);
[[nodiscard]] Json list_reports(const std::filesystem::path& folder);
std::int64_t prune_reports(const std::filesystem::path& folder, std::int64_t keep);
[[nodiscard]] std::optional<std::filesystem::path> report_path(const std::filesystem::path& folder, std::string_view name);
[[nodiscard]] Json purge(db::Database& db, double now, double days = kRetentionDays);

}   // namespace astrala::feat_runs::insights
