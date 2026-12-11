// What a client may ask for in a run, batch inputs (CSV / JSON lines), prompt templates, and the CSV writer of the
// exports. Python matched: astrala/runs.py (clean_spec, build_request, parse_inputs, fill_template, valid_id),
// astrala/analytics.py (csv_safe), Python's csv module (excel dialect reader and writer).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::feat_runs {

inline constexpr std::size_t kMaxPrompt = 200'000;          // runs.MAX_PROMPT (code points)
inline constexpr std::size_t kMaxSpecString = 4096;         // model / agent_id / cwd / session_id / title
inline constexpr std::size_t kMaxAllow = 50;
inline constexpr std::size_t kMaxInputsBytes = 2'000'000;   // "The input list is larger than 2 MB." (code points)
inline constexpr std::size_t kMaxBatchInputs = 500;
inline constexpr std::size_t kCsvFieldLimit = 131'072;      // csv.field_size_limit() default
inline constexpr std::size_t kMaxTemplateKey = 64;          // {{ key }} placeholder length

// Python str.isspace() for a code point.
[[nodiscard]] bool py_space(char32_t c) noexcept;
// str.strip() (Unicode whitespace) on UTF-8 text.
[[nodiscard]] std::string_view py_strip(std::string_view s) noexcept;
// len(str) of UTF-8 text.
[[nodiscard]] std::size_t code_points(std::string_view s) noexcept;
// Python truthiness of a Json value.
[[nodiscard]] bool truthy(const Json& v) noexcept;
// int(v) for a JSON value as Python does (int, integral float truncated, bool, decimal text); nullopt = TypeError/ValueError.
[[nodiscard]] std::optional<std::int64_t> py_int(const Json& v) noexcept;

// runs.valid_id: ^[A-Za-z0-9_-]{1,64}$ with re.match (a single trailing "\n" is accepted, as Python's `$`).
[[nodiscard]] bool valid_id(std::string_view v) noexcept;

// runs.clean_spec: the validated spec (key order as Python) or an Error "invalid" with Python's text.
[[nodiscard]] Result<Json> clean_spec(const Json& body, bool schedule = false);
// runs.build_request: the /api/chat-shaped request of a run.
[[nodiscard]] Json build_request(const Json& spec, const Json& history);

// runs.parse_inputs: (columns, rows) from CSV with a header row, or JSON lines.
struct Inputs {
    std::vector<std::string> columns;
    std::vector<Json> rows;   // objects, keys in column order of first appearance
};
[[nodiscard]] Result<Inputs> parse_inputs(const Json& text, std::string_view format, std::size_t limit = kMaxBatchInputs);
// The excel-dialect CSV reader (csv.reader): rows of fields. Errors: "invalid" (field larger than the limit, a
// lone CR inside an unquoted field).
[[nodiscard]] Result<std::vector<std::vector<std::string>>> read_csv(std::string_view text);
// runs.fill_template: {{column}} placeholders; without any placeholder the row is appended as JSON.
[[nodiscard]] std::string fill_template(std::string_view tmpl, const Json& row);

// analytics.csv_safe for one cell: text starting with = + - @ TAB CR gets a leading apostrophe.
[[nodiscard]] std::string csv_safe(std::string_view cell);
// One CSV row as csv.writer (excel dialect, QUOTE_MINIMAL, "\r\n" line ends).
[[nodiscard]] std::string csv_row(const std::vector<std::string>& cells);
// str(v) of a JSON scalar as Python prints it in a CSV cell ("" for null).
[[nodiscard]] std::string py_str(const Json& v);

}   // namespace astrala::feat_runs
