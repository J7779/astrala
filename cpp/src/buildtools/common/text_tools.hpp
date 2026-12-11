// Pure text transforms of two developer tools, kept in the library so the tests call them directly:
//   - the route / authorization table of docs/SECURITY.md (tools/route_table.py render() and PUBLIC_NOTES), fed by
//     the rows `astrala-server --routes` prints;
//   - the app.html shell template made from static/index.html (tools/make_shell_template.py).
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::buildtools {

inline constexpr std::string_view kRouteTableBegin = "<!-- route-table:begin";
inline constexpr std::string_view kRouteTableEnd = "<!-- route-table:end -->";
inline constexpr std::size_t kMaxRouteRows = 20'000;

struct RouteRow {
    std::string path, method, role;
    bool explicit_rule = true;
    std::string who, csrf, limit;
};

struct RouteRows {
    std::vector<RouteRow> rows;
    bool explicit_known = true;   // false when the server's rows carry no "explicit" field
};

// Rows from the JSON array of `astrala-server --routes` ({"method","path","role"[,"explicit"]}), with the
// who / CSRF / rate-limit columns of route_table.py collect(), sorted by (path, method). Error "invalid" on a
// malformed row or an unknown role.
[[nodiscard]] Result<RouteRows> route_rows(const Json& server_rows);
// The Markdown table and its summary line (route_table.py render()).
[[nodiscard]] std::string render_route_table(const std::vector<RouteRow>& rows);
// `doc` with the text between the begin marker line and the end marker replaced by "\n" + table + "\n" (the begin
// marker line itself is kept as it is). Error "invalid" when a marker is missing.
[[nodiscard]] Result<std::string> replace_route_table(std::string_view doc, std::string_view table);

// astrala/templates/app.html from static/index.html. Errors "invalid": template syntax in the input, or no
// boot.js script tag.
[[nodiscard]] Result<std::string> make_shell_template(std::string_view index_html);
// Number of Unicode code points of UTF-8 text (Python len(str)).
[[nodiscard]] std::size_t code_points(std::string_view utf8) noexcept;

}   // namespace astrala::buildtools
