// Python matched: astrala/runs.py (clean_spec, build_request, parse_inputs, fill_template, valid_id, MODES,
// MAX_PROMPT), astrala/analytics.py (csv_safe), CPython Modules/_csv.c (excel dialect reader / QUOTE_MINIMAL writer).
#include "spec.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <set>

#include "astrala/base/text.hpp"

namespace astrala::feat_runs {

namespace {

Error invalid(std::string message) { return Error{"invalid", std::move(message), 400}; }

bool id_char(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}
bool tool_char(char c) noexcept { return id_char(c) || c == '.' || c == ':'; }

// re.match(r"^[set]{1,max}$", v): a single trailing newline is accepted by `$`.
template <class F>
bool match_class(std::string_view v, std::size_t max, F ok) noexcept {
    if (v.ends_with('\n')) v.remove_suffix(1);
    return !v.empty() && v.size() <= max && std::ranges::all_of(v, ok);
}

// str.splitlines() boundaries.
bool line_break(char32_t c) noexcept {
    return c == '\n' || c == '\r' || c == 0x0b || c == 0x0c || c == 0x1c || c == 0x1d || c == 0x1e || c == 0x85 ||
           c == 0x2028 || c == 0x2029;
}

std::vector<std::string_view> splitlines(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t start = 0, i = 0;
    while (i < s.size()) {
        auto cp = text::decode_utf8(s, i);
        const std::size_t len = cp ? cp->length : 1;
        if (cp && line_break(cp->value)) {
            out.push_back(s.substr(start, i - start));
            i += len;
            if (cp->value == '\r' && i < s.size() && s[i] == '\n') ++i;
            start = i;
            continue;
        }
        i += len;
    }
    if (start < s.size()) out.push_back(s.substr(start));
    return out;
}

}   // namespace

bool py_space(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0d) || (c >= 0x1c && c <= 0x20) || c == 0x85 || c == 0xa0 || c == 0x1680 ||
           (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

std::string_view py_strip(std::string_view s) noexcept {
    std::size_t b = 0, e = s.size();
    while (b < e) {
        auto cp = text::decode_utf8(s, b);
        if (!cp || !py_space(cp->value)) break;
        b += cp->length;
    }
    while (e > b) {
        std::size_t p = e - 1;
        while (p > b && (static_cast<unsigned char>(s[p]) & 0xc0) == 0x80) --p;
        auto cp = text::decode_utf8(s, p);
        if (!cp || p + cp->length != e || !py_space(cp->value)) break;
        e = p;
    }
    return s.substr(b, e - b);
}

std::size_t code_points(std::string_view s) noexcept {
    std::size_t n = 0;
    for (char c : s) {
        if ((static_cast<unsigned char>(c) & 0xc0) != 0x80) ++n;
    }
    return n;
}

bool truthy(const Json& v) noexcept { return v.truthy(); }

std::optional<std::int64_t> py_int(const Json& v) noexcept {
    if (v.is_bool()) return v.bool_or(false) ? 1 : 0;
    if (v.is_int()) return v.int_or(0);
    if (v.is_number()) {
        const double d = v.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9e18) return std::nullopt;
        return static_cast<std::int64_t>(std::trunc(d));
    }
    if (!v.is_string()) return std::nullopt;
    auto s = py_strip(v.str());
    bool neg = false;
    if (!s.empty() && (s[0] == '+' || s[0] == '-')) {
        neg = s[0] == '-';
        s.remove_prefix(1);
    }
    if (s.empty() || s.front() == '_' || s.back() == '_') return std::nullopt;
    std::int64_t out = 0;
    char prev = 0;
    for (char c : s) {
        if (c == '_') {
            if (prev == '_') return std::nullopt;
        } else if (c >= '0' && c <= '9') {
            if (out > (INT64_MAX - 9) / 10) return std::nullopt;
            out = out * 10 + (c - '0');
        } else {
            return std::nullopt;
        }
        prev = c;
    }
    return neg ? -out : out;
}

bool valid_id(std::string_view v) noexcept { return match_class(v, 64, id_char); }

Result<Json> clean_spec(const Json& body, bool schedule) {
    if (!body.is_object()) return std::unexpected(invalid("Send a JSON object."));
    const Json& prompt = body["prompt"];
    if (!prompt.is_string() || py_strip(prompt.str()).empty()) return std::unexpected(invalid("A prompt is required."));
    if (code_points(prompt.str()) > kMaxPrompt)
        return std::unexpected(invalid(std::format("The prompt is longer than {} characters.", kMaxPrompt)));
    Json spec = Json::object({{"prompt", prompt}});
    for (std::string_view k : {"model", "agent_id", "cwd", "session_id", "title"}) {
        const Json& v = body[k];
        if (v.is_null() || (v.is_string() && v.str().empty())) continue;
        if (!v.is_string() || code_points(v.str()) > kMaxSpecString) return std::unexpected(invalid(std::format("{} must be a string.", k)));
        if ((k == "agent_id" || k == "session_id") && !valid_id(v.str())) return std::unexpected(invalid(std::format("Bad {}.", k)));
        spec.set(k, k == "title" ? Json(std::string(py_strip(v.str()))) : v);
    }
    std::string mode = "ask";
    if (const Json& m = body["mode"]; m.truthy()) {
        if (!m.is_string() || (m.str() != "plan" && m.str() != "ask" && m.str() != "auto"))
            return std::unexpected(invalid("mode must be plan, ask or auto."));
        mode = m.str();
    }
    if (schedule && mode == "auto") mode = "ask";   // a scheduled run has nobody to ask
    spec.set("mode", mode);
    if (const Json& mt = body["max_turns"]; !mt.is_null()) {
        auto n = py_int(mt);
        if (!n) return std::unexpected(invalid("max_turns must be a whole number."));
        if (*n < 1 || *n > 200) return std::unexpected(invalid("max_turns must be between 1 and 200."));
        spec.set("max_turns", *n);
    }
    auto is_false = [](const Json& v) { return v.is_bool() && !v.bool_or(true); };
    if (is_false(body["tools"]) || is_false(body["tools_enabled"])) spec.set("tools_enabled", false);
    const Json allow = body["allow"].truthy() ? body["allow"] : Json::array();
    if (!allow.is_array() || allow.size() > kMaxAllow) return std::unexpected(invalid("allow must be a list of tool names."));
    std::set<std::string> names;
    for (const auto& a : allow.items()) {
        if (!a.is_string() || !match_class(a.str(), 128, tool_char)) return std::unexpected(invalid("allow must be a list of tool names."));
        names.insert(a.str());
    }
    Json sorted = Json::array();
    for (const auto& n : names) sorted.push_back(n);
    spec.set("allow", std::move(sorted));
    const Json* inter = body.find("interactive");
    spec.set("interactive", schedule ? false : (inter == nullptr ? true : inter->truthy()));
    return spec;
}

Json build_request(const Json& spec, const Json& history) {
    Json settings = Json::object({{"permission_mode", spec["mode"].truthy() ? spec["mode"] : Json("ask")}});
    if (spec["tools_enabled"].is_bool() && !spec["tools_enabled"].bool_or(true)) settings.set("tools_enabled", false);
    if (spec["max_turns"].truthy()) settings.set("max_steps", spec["max_turns"].int_or(0));
    Json messages = Json::array();
    for (const auto& m : history.items()) messages.push_back(m);
    messages.push_back(Json::object({{"role", "user"}, {"content", spec["prompt"]}}));
    Json allow = Json::array();
    for (const auto& a : spec["allow"].items()) allow.push_back(a);
    Json req = Json::object({{"messages", std::move(messages)}, {"settings", std::move(settings)}, {"auto_allow", std::move(allow)}});
    for (std::string_view k : {"model", "agent_id", "cwd", "session_id"}) {
        if (spec[k].truthy()) req.set(k, spec[k]);
    }
    return req;
}

// ------------------------------------------------------------------------------------------------ CSV reader
Result<std::vector<std::vector<std::string>>> read_csv(std::string_view text) {
    enum class St { start_record, start_field, in_field, in_quoted, quote_in_quoted, eat_crnl };
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string field;
    St st = St::start_record;
    auto save = [&]() -> Status {
        if (code_points(field) > kCsvFieldLimit)
            return std::unexpected(invalid(std::format("field larger than field limit ({})", kCsvFieldLimit)));
        row.push_back(std::move(field));
        field.clear();
        return {};
    };
    auto end_row = [&] {
        rows.push_back(std::move(row));
        row.clear();
    };
    // StringIO yields lines ending at '\n'; the C parser sees each character, then an end-of-line marker.
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        switch (st) {
        case St::start_record:
            if (c == '\n' || c == '\r') {
                st = c == '\n' ? St::start_record : St::eat_crnl;
                rows.emplace_back();   // an empty row (DictReader skips it)
                break;
            }
            st = St::start_field;
            [[fallthrough]];
        case St::start_field:
            if (c == '\n' || c == '\r') {
                if (auto s = save(); !s) return std::unexpected(s.error());
                end_row();
                st = c == '\n' ? St::start_record : St::eat_crnl;
            } else if (c == '"') {
                st = St::in_quoted;
            } else if (c == ',') {
                if (auto s = save(); !s) return std::unexpected(s.error());
            } else {
                field.push_back(c);
                st = St::in_field;
            }
            break;
        case St::in_field:
            if (c == '\n' || c == '\r') {
                if (auto s = save(); !s) return std::unexpected(s.error());
                end_row();
                st = c == '\n' ? St::start_record : St::eat_crnl;
            } else if (c == ',') {
                if (auto s = save(); !s) return std::unexpected(s.error());
                st = St::start_field;
            } else {
                field.push_back(c);
            }
            break;
        case St::in_quoted:
            if (c == '"') st = St::quote_in_quoted;
            else field.push_back(c);
            break;
        case St::quote_in_quoted:
            if (c == '"') {
                field.push_back('"');
                st = St::in_quoted;
            } else if (c == ',') {
                if (auto s = save(); !s) return std::unexpected(s.error());
                st = St::start_field;
            } else if (c == '\n' || c == '\r') {
                if (auto s = save(); !s) return std::unexpected(s.error());
                end_row();
                st = c == '\n' ? St::start_record : St::eat_crnl;
            } else {
                field.push_back(c);   // not strict: the character is kept
                st = St::in_field;
            }
            break;
        case St::eat_crnl:
            if (c == '\n') st = St::start_record;
            else if (c == '\r') st = St::eat_crnl;
            else return std::unexpected(invalid("new-line character seen in unquoted field"));
            break;
        }
        if (field.size() > kCsvFieldLimit * 4)
            return std::unexpected(invalid(std::format("field larger than field limit ({})", kCsvFieldLimit)));
    }
    // End of data: a record in progress is saved (not strict).
    if (st == St::in_quoted || st == St::quote_in_quoted || st == St::in_field || st == St::start_field) {
        if (auto s = save(); !s) return std::unexpected(s.error());
        end_row();
    }
    return rows;
}

Result<Inputs> parse_inputs(const Json& textj, std::string_view format, std::size_t limit) {
    if (!textj.is_string() || py_strip(textj.str()).empty()) return std::unexpected(invalid("The input list is empty."));
    const std::string& text = textj.str();
    if (code_points(text) > kMaxInputsBytes) return std::unexpected(invalid("The input list is larger than 2 MB."));
    Inputs out;
    if (format == "csv") {
        auto rows = read_csv(text);
        if (!rows) return std::unexpected(rows.error());
        std::size_t r = 0;
        while (r < rows->size() && (*rows)[r].empty()) ++r;   // DictReader skips empty rows before the header
        std::vector<std::string> header = r < rows->size() ? (*rows)[r] : std::vector<std::string>{};
        for (const auto& h : header) {
            if (!h.empty()) out.columns.push_back(h);
        }
        if (out.columns.empty()) return std::unexpected(invalid("The CSV needs a header row."));
        for (++r; r < rows->size(); ++r) {
            const auto& fields = (*rows)[r];
            if (fields.empty()) continue;
            // dict(zip(fieldnames, row)): later duplicates win; missing fields are None -> "".
            Json obj = Json::object();
            for (const auto& c : out.columns) {
                std::string v;
                for (std::size_t k = 0; k < header.size() && k < fields.size(); ++k) {
                    if (header[k] == c) v = fields[k];
                }
                obj.set(c, v);
            }
            out.rows.push_back(std::move(obj));
            if (out.rows.size() > limit) return std::unexpected(invalid(std::format("At most {} inputs per batch.", limit)));
        }
    } else if (format == "jsonl" || format == "json") {
        std::size_t n = 0;
        for (auto line : splitlines(text)) {
            ++n;
            if (py_strip(line).empty()) continue;
            auto v = Json::parse(line);
            if (!v) return std::unexpected(invalid(std::format("Line {} is not valid JSON.", n)));
            Json obj = v->is_object() ? *v : Json::object({{"input", *v}});
            for (const auto& [k, _] : obj.members()) {
                if (std::ranges::find(out.columns, k) == out.columns.end()) out.columns.push_back(k);
            }
            out.rows.push_back(std::move(obj));
            if (out.rows.size() > limit) return std::unexpected(invalid(std::format("At most {} inputs per batch.", limit)));
        }
    } else {
        return std::unexpected(invalid("format must be csv or jsonl."));
    }
    if (out.rows.empty()) return std::unexpected(invalid("The input list has no rows."));
    return out;
}

std::string fill_template(std::string_view tmpl, const Json& row) {
    std::string out;
    bool used = false;
    std::size_t i = 0;
    while (i < tmpl.size()) {
        if (tmpl.substr(i, 2) == "{{") {
            const std::size_t q = tmpl.find_first_of("{}", i + 2);
            if (q != std::string_view::npos && q > i + 2 && tmpl[q] == '}' && q + 1 < tmpl.size() && tmpl[q + 1] == '}') {
                const auto region = tmpl.substr(i + 2, q - i - 2);
                const auto key = py_strip(region);
                if (code_points(key) <= kMaxTemplateKey) {
                    used = true;
                    const Json& v = row[key];
                    if (v.is_string()) out += v.str();
                    else if (row.find(key) == nullptr) out += "";
                    else out += python_json_dumps(v, PythonDumpOptions{.ensure_ascii = false});
                    i = q + 2;
                    continue;
                }
            }
        }
        out.push_back(tmpl[i]);
        ++i;
    }
    if (!used) out += "\n\nInput:\n" + python_json_dumps(row, PythonDumpOptions{.ensure_ascii = false});
    return out;
}

// ------------------------------------------------------------------------------------------------ CSV writer
std::string csv_safe(std::string_view cell) {
    if (!cell.empty() && (cell[0] == '=' || cell[0] == '+' || cell[0] == '-' || cell[0] == '@' || cell[0] == '\t' || cell[0] == '\r'))
        return "'" + std::string(cell);
    return std::string(cell);
}

std::string csv_row(const std::vector<std::string>& cells) {
    std::string out;
    for (std::size_t i = 0; i < cells.size(); ++i) {
        if (i) out.push_back(',');
        const auto& c = cells[i];
        const bool quote = c.find_first_of(",\"\r\n") != std::string::npos || (cells.size() == 1 && c.empty());
        if (!quote) {
            out += c;
            continue;
        }
        out.push_back('"');
        for (char ch : c) {
            if (ch == '"') out.push_back('"');
            out.push_back(ch);
        }
        out.push_back('"');
    }
    out += "\r\n";
    return out;
}

std::string py_str(const Json& v) {
    if (v.is_null()) return "";
    if (v.is_string()) return v.str();
    if (v.is_bool()) return v.bool_or(false) ? "True" : "False";
    if (v.is_int()) return std::to_string(v.int_or(0));
    if (v.is_number()) return python_float_repr(v.double_or(0), false);
    return python_json_dumps(v, PythonDumpOptions{.ensure_ascii = false});
}

}   // namespace astrala::feat_runs
