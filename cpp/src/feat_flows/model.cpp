// Topic flows: templates, entities, the model (clean_*), validation, intent parsing, state and the flow_state store.
// Python reference: astrala/flows.py (template_vars, render, render_value, extract, _safe_find, _s, _nid, _var, _num,
// clean_node, clean_flow, clean_flows, edges, validate_flow, validate_flows, runnable, default_system_flows,
// intent_prompt, parse_intent, new_state, _clean_vars, clean_state, StateStore) and astrala/features/flows.py
// (payload). Python's TypeError on some hostile shapes is reproduced as Error{"internal"} (FastAPI answers 500).
#include <algorithm>
#include <charconv>
#include <cmath>
#include <ctime>
#include <format>
#include <map>

#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_flows/flows.hpp"
#include "astrala/textlib/regex.hpp"
#include "pytext.hpp"

namespace astrala::feat_flows {

namespace {

constexpr std::string_view kIdRe = R"(^[A-Za-z0-9_-]{1,40}$)";
constexpr std::string_view kVarRe = R"(^(?:global\.)?[A-Za-z_]\w{0,39}$)";
constexpr std::string_view kTemplateRe = R"(\{\s*((?:sys\.|global\.)?[A-Za-z_]\w{0,39})\s*\})";

Error type_error(std::string_view what) { return Error{"internal", std::format("TypeError: {}", what), 500}; }

bool re_search(std::string_view pattern, std::string_view text, unsigned flags = 0, bool lookaround = false) {
    auto m = py::rx(pattern, flags, lookaround).search(text);
    return m && m->has_value();
}

// str(v or "")
std::string str_or_empty(const Json& v) { return v.truthy() ? py::str(v) : std::string(); }
// _s(v, n): str(v if v is not None else "")[:n]
std::string s_(const Json& v, std::size_t n) { return std::string(py::head(v.is_null() ? std::string() : py::str(v), n)); }
std::string nid(const Json& v) {
    std::string s = str_or_empty(v);
    return re_search(kIdRe, s) ? s : std::string();
}
std::string var_(const Json& v) {
    const std::string s(py::strip(str_or_empty(v)));
    if (re_search(kVarRe, s)) return s;
    auto r = py::rx(R"([^\w.])").sub("_", s);
    return std::string(py::head(r ? *r : s, 47));
}
double num_(const Json& v, double def, double lo, double hi) {
    auto x = py::to_float(v);
    if (!x || std::isnan(*x)) return def;
    return std::min(hi, std::max(lo, *x));
}
Json round_int(double x) { return Json(static_cast<std::int64_t>(py::round_half_even(x))); }
bool one_of(const Json& v, const std::vector<std::string>& set) {
    return v.is_string() && std::ranges::find(set, v.str()) != set.end();
}

// Python's `(x or [])[:n]` over a JSON value: the items to iterate, or a TypeError.
Result<std::vector<Json>> sliced(const Json& x, std::size_t n, std::string_view what) {
    std::vector<Json> out;
    if (!x.truthy()) return out;
    if (x.is_array()) {
        for (std::size_t i = 0; i < x.size() && i < n; ++i) out.push_back(x[i]);
        return out;
    }
    if (x.is_string()) {   // a string slices into characters (never a dict)
        const std::string_view s = py::head(x.str(), n);
        for (std::size_t i = 0; i < s.size();) {
            const std::string_view one = py::head(s.substr(i), 1);
            out.emplace_back(std::string(one));
            i += std::max<std::size_t>(one.size(), 1);
        }
        return out;
    }
    return std::unexpected(type_error(what));
}
// Python's `for b in (x or [])` (no slice): a dict iterates its keys.
Result<std::vector<Json>> iterated(const Json& x, std::string_view what) {
    if (x.is_object()) {
        std::vector<Json> out;
        for (const auto& [k, _] : x.members()) out.emplace_back(k);
        return out;
    }
    return sliced(x, static_cast<std::size_t>(-1), what);
}

std::string new_id(char prefix, std::size_t hex) { return prefix + ids::uuid4_hex().substr(0, hex); }

void strings_of(const Json& v, std::vector<std::string>& out) {
    if (v.is_string()) {
        out.push_back(v.str());
    } else if (v.is_object()) {
        for (const auto& [_, x] : v.members()) strings_of(x, out);
    } else if (v.is_array()) {
        for (const auto& x : v.items()) strings_of(x, out);
    }
}

// ------------------------------------------------------------------------------------------- dates
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) noexcept {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}
Date civil_from_days(std::int64_t z) noexcept {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    return Date{static_cast<int>(y + (m <= 2 ? 1 : 0)), static_cast<int>(m), static_cast<int>(d)};
}
std::string iso(Date d) { return std::format("{:04}-{:02}-{:02}", d.y, d.m, d.d); }
std::optional<std::string> make_date(std::int64_t y, std::int64_t m, std::int64_t d) {
    if (y < 1 || y > 9999 || m < 1 || m > 12 || d < 1) return std::nullopt;
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    const int dim = m == 2 && leap ? 29 : kDays[m - 1];
    if (d > dim) return std::nullopt;
    return iso(Date{static_cast<int>(y), static_cast<int>(m), static_cast<int>(d)});
}
std::int64_t to_int(std::string_view s) {
    std::int64_t v = 0;
    (void)std::from_chars(s.data(), s.data() + s.size(), v);
    return v;
}
int month_number(std::string_view name3) {
    static constexpr std::string_view kM[] = {"jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec"};
    for (int i = 0; i < 12; ++i)
        if (kM[i] == name3) return i + 1;
    return 0;
}
constexpr std::string_view kMon =
    "(jan(?:uary)?|feb(?:ruary)?|mar(?:ch)?|apr(?:il)?|may|june?|july?|aug(?:ust)?|sep(?:tember)?|oct(?:ober)?|nov(?:ember)?|dec(?:ember)?)";

std::optional<textlib::Match> first(std::string_view pattern, std::string_view text, unsigned flags = 0, bool la = false) {
    auto m = py::rx(pattern, flags, la).search(text);
    if (!m || !m->has_value()) return std::nullopt;
    return **m;
}

Json err(const Json& flow, const Json& node, std::string message, std::string_view level = "error") {
    return Json::object({{"flow", flow["id"]}, {"node", node}, {"level", std::string(level)}, {"message", std::move(message)}});
}

}   // namespace

// ============================================================================================ templates

std::set<std::string> template_vars(std::string_view text) {
    std::set<std::string> out;
    (void)py::rx(kTemplateRe).for_each(text, [&](const textlib::Match& m) {
        out.insert(std::string(m.group(1).value_or("")));
        return true;
    });
    return out;
}

std::string render(std::string_view text, const Lookup& lookup) {
    auto r = py::rx(kTemplateRe).sub([&](const textlib::Match& m) { return to_text(lookup(m.group(1).value_or(""))); }, text);
    const std::string out = r ? *r : std::string(text);
    return std::string(py::head(out, kMaxText * 2));
}

Json render_value(const Json& value, const Lookup& lookup) {
    if (value.is_string()) {
        auto m = py::rx(kTemplateRe).fullmatch(py::strip(value.str()));
        if (m && m->has_value()) return lookup((*m)->group(1).value_or(""));
        return Json(render(value.str(), lookup));
    }
    if (value.is_object()) {
        Json out = Json::object();
        for (const auto& [k, v] : value.members()) out.set(k, render_value(v, lookup));
        return out;
    }
    if (value.is_array()) {
        Json out = Json::array();
        for (const auto& v : value.items()) out.push_back(render_value(v, lookup));
        return out;
    }
    return value;
}

// ============================================================================================ entities

Date local_today() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#if ASTRALA_WINDOWS
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return Date{tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday};
}

std::pair<bool, Json> extract(std::string_view entity, std::string_view text, const Json& options, std::string_view pattern,
                              Date today) {
    const std::string raw(py::head(py::strip(text), kMaxText));
    std::string low;
    {
        auto r = py::rx(R"(\s+)").sub(" ", py::lower(raw));
        low = std::string(py::strip_chars(r ? *r : raw, " .!?"));
    }
    const std::pair<bool, Json> no{false, Json()};
    if (entity == "text") return raw.empty() ? no : std::pair<bool, Json>{true, Json(raw)};
    if (entity == "number") {
        if (auto m = first(R"(-?[0-9][0-9,]*(?:\.[0-9]+)?)", raw)) {
            std::string s;
            for (char c : m->group(0).value_or(""))
                if (c != ',') s += c;
            if (s.find('.') != std::string::npos) {
                double d = 0;
                (void)std::from_chars(s.data(), s.data() + s.size(), d);
                return std::fabs(d) <= kMaxNumber ? std::pair<bool, Json>{true, Json(d)} : no;
            }
            std::int64_t i = 0;
            auto r = std::from_chars(s.data(), s.data() + s.size(), i);
            if (r.ec != std::errc() || i > 1'000'000'000'000'000 || i < -1'000'000'000'000'000) return no;
            return {true, Json(i)};
        }
        static const std::vector<std::string> kWords{"zero", "one", "two", "three", "four", "five", "six", "seven", "eight",
                                                     "nine", "ten", "eleven", "twelve", "thirteen", "fourteen", "fifteen",
                                                     "sixteen", "seventeen", "eighteen", "nineteen", "twenty"};
        std::optional<std::pair<bool, Json>> hit;
        (void)py::rx("[a-z]+").for_each(low, [&](const textlib::Match& m) {
            const std::string w(m.group(0).value_or(""));
            if (auto it = std::ranges::find(kWords, w); it != kWords.end()) {
                hit = std::pair<bool, Json>{true, Json(static_cast<std::int64_t>(it - kWords.begin()))};
                return false;
            }
            return true;
        });
        return hit ? *hit : no;
    }
    if (entity == "yesno") {
        static const std::set<std::string, std::less<>> kYes{"yes", "y", "yeah", "yep", "yup", "sure", "ok", "okay", "correct",
                                                             "right", "true", "affirmative", "please do", "of course",
                                                             "absolutely", "definitely"};
        static const std::set<std::string, std::less<>> kNo{"no", "n", "nope", "nah", "false", "not really", "negative",
                                                            "no thanks", "no thank you", "never", "incorrect"};
        auto starts = [&](std::initializer_list<std::string_view> words) {
            return std::ranges::any_of(words, [&](std::string_view w) { return low.starts_with(std::string(w) + " "); });
        };
        if (kYes.contains(low) || starts({"yes", "yeah", "yep", "sure"})) return {true, Json(true)};
        if (kNo.contains(low) || starts({"no", "nope", "nah"})) return {true, Json(false)};
        return no;
    }
    if (entity == "choice") {
        std::vector<std::string> opts;
        for (const auto& o : options.items()) {
            std::string s = py::str(o);
            if (!py::strip(s).empty()) opts.push_back(std::move(s));
        }
        for (const auto& o : opts)
            if (low == py::strip(py::lower(o))) return {true, Json(o)};
        if (py::rx(R"([0-9]{1,2})").fullmatch(low).value_or(std::nullopt)) {
            const std::int64_t k = to_int(low);
            if (k >= 1 && std::cmp_less_equal(k, opts.size())) return {true, Json(opts[static_cast<std::size_t>(k - 1)])};
        }
        std::vector<std::string> hits;
        for (const auto& o : opts) {
            const std::string pat = R"((?<!\w))" + textlib::regex_escape(py::strip(py::lower(o))) + R"((?!\w))";
            if (re_search(pat, low, 0, true)) hits.push_back(o);
        }
        if (hits.size() == 1) return {true, Json(hits[0])};
        return no;
    }
    if (entity == "date") {
        static const std::pair<std::string_view, int> kRel[] = {{"day after tomorrow", 2}, {"yesterday", -1}, {"tomorrow", 1}, {"today", 0}};
        for (const auto& [word, delta] : kRel) {
            if (re_search(std::string(R"((?<!\w))") + std::string(word) + R"((?!\w))", low, 0, true))
                return {true, Json(iso(civil_from_days(days_from_civil(today.y, static_cast<unsigned>(today.m),
                                                                        static_cast<unsigned>(today.d)) + delta)))};
        }
        if (auto m = first(R"(([0-9]{4})-([0-9]{1,2})-([0-9]{1,2}))", low)) {
            if (auto v = make_date(to_int(*m->group(1)), to_int(*m->group(2)), to_int(*m->group(3)))) return {true, Json(*v)};
        }
        if (auto m = first(R"(([0-9]{1,2})[/.]([0-9]{1,2})[/.]([0-9]{4}))", low)) {
            const std::int64_t a = to_int(*m->group(1)), b = to_int(*m->group(2)), y = to_int(*m->group(3));
            auto v = a > 12 ? make_date(y, b, a) : (b > 12 ? make_date(y, a, b) : make_date(y, b, a));
            if (v) return {true, Json(*v)};
        }
        if (auto m = first(std::string(R"(([0-9]{1,2})(?:st|nd|rd|th)?\s+(?:of\s+)?)") + std::string(kMon) + R"(,?\s+([0-9]{4}))", low)) {
            if (auto v = make_date(to_int(*m->group(3)), month_number(m->group(2)->substr(0, 3)), to_int(*m->group(1))))
                return {true, Json(*v)};
        }
        if (auto m = first(std::string(kMon) + R"(\s+([0-9]{1,2})(?:st|nd|rd|th)?,?\s+([0-9]{4}))", low)) {
            if (auto v = make_date(to_int(*m->group(3)), month_number(m->group(1)->substr(0, 3)), to_int(*m->group(2))))
                return {true, Json(*v)};
        }
        return no;
    }
    if (entity == "email") {
        if (auto m = first(R"([A-Za-z0-9._%+-]{1,64}@[A-Za-z0-9-]{1,63}(?:\.[A-Za-z0-9-]{1,63})*\.[A-Za-z]{2,24})", raw))
            return {true, Json(std::string(m->group(0).value_or("")))};
        return no;
    }
    if (entity == "regex") {
        if (pattern.empty() || textlib::regex_problem(pattern)) return no;
        auto re = textlib::Regex::compile(pattern, textlib::RegexOptions{textlib::kIgnoreCase, false});
        if (!re) return no;
        auto m = re->search(py::head(raw, 4000), 0, std::string_view::npos, textlib::MatchLimits{5'000'000});
        if (!m || !m->has_value()) return no;
        return {true, Json(std::string((*m)->group(0).value_or("")))};
    }
    return no;
}

// ============================================================================================ model

Result<Json> clean_node(const Json& n) {
    if (!n.is_object() || !one_of(n["type"], node_types())) return Json();
    const std::string t = n["type"].str();
    Json out = Json::object();
    const std::string id = nid(n["id"]);
    out.set("id", id.empty() ? new_id('n', 8) : id);
    out.set("type", t);
    out.set("x", round_int(num_(n["x"], 40, -20000, 20000)));
    out.set("y", round_int(num_(n["y"], 40, -20000, 20000)));
    if (t == "message") {
        out.set("text", s_(n["text"], kMaxText));
        out.set("next", nid(n["next"]));
    } else if (t == "question") {
        const std::string ent = one_of(n["entity"], entities()) ? n["entity"].str() : std::string("text");
        Json opts = Json::array();
        if (n["options"].is_array()) {
            for (const auto& o : n["options"].items()) {
                const std::string s(py::strip(py::str(o)));
                if (!s.empty() && opts.size() < 20) opts.push_back(std::string(py::head(s, 120)));
            }
        }
        out.set("text", s_(n["text"], kMaxText));
        out.set("var", var_(n["var"]));
        out.set("entity", ent);
        out.set("options", std::move(opts));
        out.set("pattern", s_(n["pattern"], 300));
        out.set("retry_text", s_(n["retry_text"], 2000));
        out.set("max_retries", static_cast<std::int64_t>(num_(n["max_retries"], 2, 0, 5)));
        out.set("skip_if_known", n["skip_if_known"].truthy());
        out.set("next", nid(n["next"]));
        out.set("fail_next", nid(n["fail_next"]));
    } else if (t == "condition") {
        auto items = iterated(n["branches"], "'branches' is not iterable");
        if (!items) return std::unexpected(items.error());
        Json br = Json::array();
        for (const auto& b : *items) {
            if (!b.is_object() || br.size() >= kMaxBranches) continue;
            br.push_back(Json::object({{"expr", s_(b["expr"], kMaxExprChars)}, {"next", nid(b["next"])}}));
        }
        out.set("branches", std::move(br));
        out.set("else_next", nid(n["else_next"]));
    } else if (t == "set") {
        out.set("var", var_(n["var"]));
        out.set("expr", s_(n["expr"], kMaxExprChars));
        out.set("next", nid(n["next"]));
    } else if (t == "tool") {
        Json args = n["args"];
        if (args.is_string()) {
            auto parsed = Json::parse(args.str().empty() ? std::string_view("{}") : std::string_view(args.str()));
            args = parsed ? *parsed : Json::object();
        }
        Json clean = Json::object();
        if (args.is_object()) {
            std::size_t k = 0;
            for (const auto& [key, v] : args.members()) {
                if (k++ >= 30) break;
                clean.set(std::string(py::head(key, 60)), v);
            }
        }
        if (python_json_dumps(clean).size() > kMaxToolArgsJson) clean = Json::object();
        out.set("tool", s_(n["tool"], 120));
        out.set("args", std::move(clean));
        out.set("var", n["var"].truthy() ? var_(n["var"]) : std::string());
        out.set("next", nid(n["next"]));
        out.set("error_next", nid(n["error_next"]));
    } else if (t == "generate") {
        out.set("instructions", s_(n["instructions"], 20000));
        out.set("knowledge", n["knowledge"].truthy());
        out.set("var", n["var"].truthy() ? var_(n["var"]) : std::string());
        out.set("next", nid(n["next"]));
    } else if (t == "goto_flow") {
        out.set("flow", nid(n["flow"]));
    } else if (t == "goto_agent") {
        out.set("agent", nid(n["agent"]));
        out.set("text", s_(n["text"], 2000));
    } else if (t == "end") {
        out.set("scope", n["scope"] == Json("conversation") ? "conversation" : "flow");
        out.set("text", s_(n["text"], 2000));
    }
    if (n["label"].truthy()) out.set("label", s_(n["label"], 60));
    return out;
}

Result<Json> clean_flow(const Json& f) {
    if (!f.is_object()) return Json();
    auto raw_nodes = sliced(f["nodes"], kMaxNodes, "'nodes' cannot be sliced");
    if (!raw_nodes) return std::unexpected(raw_nodes.error());
    Json nodes = Json::array();
    std::set<std::string> seen;
    for (const auto& raw : *raw_nodes) {
        auto n = clean_node(raw);
        if (!n) return n;
        if (n->is_object() && !seen.contains((*n)["id"].str())) {
            seen.insert((*n)["id"].str());
            nodes.push_back(std::move(*n));
        }
    }
    const Json trig = f["trigger"].is_object() ? f["trigger"] : Json::object();
    const std::string regex = s_(trig["regex"], 300);
    auto raw_vars = sliced(f["variables"], 50, "'variables' cannot be sliced");
    if (!raw_vars) return std::unexpected(raw_vars.error());
    Json variables = Json::array();
    for (const auto& v : *raw_vars) {
        if (!v.is_object()) continue;
        if (!re_search(kVarRe, str_or_empty(v["name"])) || py::str(v["name"]).starts_with("global.")) continue;
        variables.push_back(Json::object({{"name", v["name"]},
                                          {"scope", v["scope"] == Json("global") ? "global" : "flow"},
                                          {"default", s_(v["default"], 2000)},
                                          {"description", s_(v["description"], 200)}}));
    }
    std::string start = nid(f["start"]);
    if (!seen.contains(start)) start = nodes.size() > 0 ? nodes[0]["id"].str() : std::string();
    Json phrases = Json::array();
    if (trig["phrases"].is_array()) {
        for (const auto& p : trig["phrases"].items()) {
            const std::string s(py::strip(py::str(p)));
            if (!s.empty() && phrases.size() < 40) phrases.push_back(std::string(py::head(s, 200)));
        }
    }
    const std::string id = nid(f["id"]);
    std::string name(py::strip(s_(f["name"], 80)));
    Json out = Json::object();
    out.set("id", id.empty() ? new_id('f', 9) : id);
    out.set("name", name.empty() ? std::string("Flow") : name);
    out.set("description", s_(f["description"], 500));
    out.set("enabled", f.contains("enabled") ? f["enabled"].truthy() : true);
    out.set("system", one_of(f["system"], system_kinds()) ? f["system"].str() : std::string());
    out.set("trigger", Json::object({{"phrases", std::move(phrases)},
                                     {"regex", !regex.empty() && textlib::regex_problem(regex) ? std::string() : regex},
                                     {"intent", trig["intent"].truthy()},
                                     {"threshold", py::round_digits(num_(trig["threshold"], 0.6, 0.3, 0.95), 2)}}));
    out.set("start", start);
    out.set("nodes", std::move(nodes));
    out.set("variables", std::move(variables));
    return out;
}

Result<Json> clean_flows(const Json& raw) {
    Json out = Json::array();
    if (!raw.is_array()) return out;
    std::set<std::string> ids;
    for (std::size_t i = 0; i < raw.size() && i < kMaxFlows; ++i) {
        auto c = clean_flow(raw[i]);
        if (!c) return c;
        if (c->is_object() && !ids.contains((*c)["id"].str())) {
            ids.insert((*c)["id"].str());
            out.push_back(std::move(*c));
        }
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> edges(const Json& node) {
    const std::string t = node["type"].str();
    auto g = [&](std::string_view k) { return node[k].is_string() ? node[k].str() : std::string(); };
    if (t == "message" || t == "set" || t == "generate") return {{"next", g("next")}};
    if (t == "question") return {{"next", g("next")}, {"fail", g("fail_next")}};
    if (t == "tool") return {{"next", g("next")}, {"error", g("error_next")}};
    if (t == "condition") {
        std::vector<std::pair<std::string, std::string>> out;
        std::size_t i = 0;
        for (const auto& b : node["branches"].items())
            out.emplace_back(std::format("branch {}", ++i), b["next"].is_string() ? b["next"].str() : std::string());
        out.emplace_back("else", g("else_next"));
        return out;
    }
    return {};
}

// ============================================================================================ validation

Result<Json> validate_flow(const Json& flow, const Json& flows_in) {
    const Json flows = flows_in.is_array() ? flows_in : Json(Json::Array{flow});
    Json errs = Json::array();
    std::map<std::string, const Json*> nodes;
    std::vector<std::string> order;   // dict order of `nodes`
    for (const auto& n : flow["nodes"].items()) {
        const std::string id = n["id"].str();
        if (!nodes.contains(id)) order.push_back(id);
        nodes[id] = &n;
    }
    if (nodes.empty()) {
        errs.push_back(err(flow, Json(), "The flow has no nodes."));
        return errs;
    }
    const std::string start = flow["start"].str();
    if (!nodes.contains(start)) errs.push_back(err(flow, Json(), "The start node does not exist."));
    std::set<std::string> flow_ids;
    for (const auto& f : flows.items()) flow_ids.insert(f["id"].str());

    std::set<std::string> local, glob;
    for (const auto& v : flow["variables"].items())
        if (v["scope"] == Json("flow")) local.insert(py::str(v["name"]));
    for (const auto& f : flows.items()) {
        for (const auto& v : f["variables"].items()) {
            if (v["scope"] != Json("global")) continue;
            if (!v["name"].is_string()) return std::unexpected(type_error("can only concatenate str to str"));
            glob.insert("global." + v["name"].str());
        }
        for (const auto& n : f["nodes"].items())
            if (n["var"].is_string() && n["var"].str().starts_with("global.")) glob.insert(n["var"].str());
    }
    for (const auto& n : flow["nodes"].items())
        if (n["var"].truthy() && !n["var"].str().starts_with("global.")) local.insert(n["var"].str());
    std::set<std::string> known = local;
    known.insert(glob.begin(), glob.end());
    for (const auto& s : system_vars()) known.insert("sys." + s);

    auto uses = [&](const Json& node_id, const std::set<std::string>& names, std::string_view where) {
        for (const auto& name : names) {   // std::set: sorted as Python's sorted() (code point order)
            if (known.contains(name)) continue;
            const std::string hint = glob.contains("global." + name) ? " (globals are written global.name)" : "";
            errs.push_back(err(flow, node_id, std::format("{} uses the variable '{}', which nothing sets{}.", where, name, hint)));
        }
    };
    auto var_ok = [](const Json& v) { return v.is_string() && re_search(kVarRe, v.str()); };

    for (const auto& n : flow["nodes"].items()) {
        const Json nid_j = n["id"];
        const std::string t = n["type"].str();
        for (const auto& [label, target] : edges(n)) {
            if (!target.empty() && !nodes.contains(target))
                errs.push_back(err(flow, nid_j, std::format("The '{}' connection points to a node that does not exist ({}).", label, target)));
        }
        if ((t == "message" || t == "question") && py::strip(n["text"].string_or("")).empty())
            errs.push_back(err(flow, nid_j, "The text is empty."));
        if (t == "message" || t == "question" || t == "goto_agent" || t == "end") {
            std::set<std::string> names = template_vars(n["text"].string_or(""));
            for (const auto& x : template_vars(n["retry_text"].string_or(""))) names.insert(x);
            uses(nid_j, names, "The text");
        }
        if ((t == "question" || t == "set") && !var_ok(n.contains("var") ? n["var"] : Json("")))
            errs.push_back(err(flow, nid_j, "Name the variable to store into (letters, digits, _; global.name for a conversation variable)."));
        if ((t == "tool" || t == "generate") && n["var"].truthy() && !var_ok(n["var"]))
            errs.push_back(err(flow, nid_j, "The result variable name is not valid."));
        if (t == "question") {
            if (n["entity"] == Json("choice") && n["options"].size() < 2)
                errs.push_back(err(flow, nid_j, "A choice question needs at least two options."));
            if (n["entity"] == Json("regex")) {
                const std::string pat(n["pattern"].string_or(""));
                std::optional<std::string> why = pat.empty() ? std::optional<std::string>("The pattern is empty.") : textlib::regex_problem(pat);
                if (why) errs.push_back(err(flow, nid_j, *why));
            }
            if (!n["next"].truthy()) errs.push_back(err(flow, nid_j, "Connect the question to what happens after the answer.", "warning"));
        } else if (t == "condition") {
            if (n["branches"].size() == 0) errs.push_back(err(flow, nid_j, "A condition needs at least one branch."));
            std::size_t i = 0;
            for (const auto& b : n["branches"].items()) {
                ++i;
                auto tree = parse_expr(b["expr"].string_or(""));
                if (tree) {
                    uses(nid_j, expr_vars(*tree), std::format("Branch {}", i));
                } else {
                    errs.push_back(err(flow, nid_j, std::format("Branch {}: {}", i, tree.error().message)));
                }
                if (!b["next"].truthy()) errs.push_back(err(flow, nid_j, std::format("Branch {} is not connected.", i)));
            }
        } else if (t == "set") {
            if (n["var"].string_or("").starts_with("sys.")) errs.push_back(err(flow, nid_j, "System variables are read-only."));
            auto tree = parse_expr(n["expr"].string_or(""));
            if (tree) {
                uses(nid_j, expr_vars(*tree), "The expression");
            } else {
                errs.push_back(err(flow, nid_j, std::format("Expression: {}", tree.error().message)));
            }
        } else if (t == "tool") {
            if (!n["tool"].truthy()) errs.push_back(err(flow, nid_j, "Choose a tool."));
            std::vector<std::string> strs;
            strings_of(n["args"], strs);
            std::set<std::string> names;
            for (const auto& s : strs)
                for (const auto& x : template_vars(s)) names.insert(x);
            uses(nid_j, names, "The arguments");
        } else if (t == "generate") {
            uses(nid_j, template_vars(n["instructions"].string_or("")), "The instructions");
        } else if (t == "goto_flow") {
            if (!n["flow"].truthy() || !flow_ids.contains(n["flow"].str()))
                errs.push_back(err(flow, nid_j, "Choose the flow to hand off to."));
        } else if (t == "goto_agent") {
            if (!n["agent"].truthy()) errs.push_back(err(flow, nid_j, "Choose the agent to hand off to."));
        }
    }

    // reachability
    std::set<std::string> seen;
    std::vector<std::string> todo;
    if (nodes.contains(start)) todo.push_back(start);
    while (!todo.empty()) {
        const std::string cur = todo.back();
        todo.pop_back();
        if (seen.contains(cur) || !nodes.contains(cur)) continue;
        seen.insert(cur);
        for (const auto& [_, tgt] : edges(*nodes[cur]))
            if (!tgt.empty()) todo.push_back(tgt);
    }
    for (const auto& id : order)
        if (!seen.contains(id) && nodes.contains(start)) errs.push_back(err(flow, Json(id), "Nothing leads to this node (unreachable)."));

    // cycles that never wait for the user
    std::vector<std::string> gorder;
    std::map<std::string, std::vector<std::string>> graph;
    for (const auto& id : order) {
        const Json& n = *nodes[id];
        if (n["type"] == Json("question") && !n["skip_if_known"].truthy()) continue;
        std::vector<std::string> outs;
        for (const auto& [_, tgt] : edges(n))
            if (nodes.contains(tgt)) outs.push_back(tgt);
        graph[id] = std::move(outs);
        gorder.push_back(id);
    }
    std::map<std::string, int> color;
    for (const auto& root : gorder) {
        if (color[root] != 0) continue;
        std::vector<std::pair<std::string, std::size_t>> stack{{root, 0}};
        color[root] = 1;
        std::vector<std::string> path{root};
        while (!stack.empty()) {
            auto& [node, idx] = stack.back();
            const auto& outs = graph[node];
            if (idx >= outs.size()) {
                color[node] = 2;
                stack.pop_back();
                path.pop_back();
                continue;
            }
            const std::string nxt = outs[idx++];
            if (!graph.contains(nxt)) continue;
            if (color[nxt] == 1) {
                auto it = std::ranges::find(path, nxt);
                std::string loop;
                for (auto p = it; p != path.end(); ++p) loop += *p + " \xE2\x86\x92 ";
                loop += nxt;
                errs.push_back(err(flow, Json(nxt), "These nodes loop without waiting for the user: " + loop + ". Put a question in the loop."));
                continue;
            }
            if (color[nxt] == 0) {
                color[nxt] = 1;
                path.push_back(nxt);
                stack.emplace_back(nxt, 0);
            }
        }
    }

    const Json& trig = flow["trigger"];
    if (!flow["system"].truthy() && !(trig["phrases"].truthy() || trig["regex"].truthy() || trig["intent"].truthy())) {
        bool handed = false;
        for (const auto& f : flows.items())
            for (const auto& n : f["nodes"].items())
                if (n["type"] == Json("goto_flow") && n["flow"] == flow["id"]) handed = true;
        if (!handed)
            errs.push_back(err(flow, Json(), "No trigger: add phrases, a pattern or intent recognition, or hand off to this flow from another one.", "warning"));
    }
    if (trig["intent"].truthy() && py::strip(flow["description"].string_or("")).empty())
        errs.push_back(err(flow, Json(), "Intent recognition needs a description of what this flow is for."));
    return errs;
}

Result<Json> validate_flows(const Json& flows) {
    Json errs = Json::array();
    std::vector<std::pair<std::string, int>> kinds;
    for (const auto& f : flows.items()) {
        auto e = validate_flow(f, flows);
        if (!e) return e;
        for (const auto& x : e->items()) errs.push_back(x);
        if (f["system"].truthy() && f["enabled"].truthy()) {
            const std::string k = f["system"].str();
            auto it = std::ranges::find_if(kinds, [&](const auto& p) { return p.first == k; });
            if (it == kinds.end()) {
                kinds.emplace_back(k, 1);
            } else {
                ++it->second;
            }
        }
    }
    for (const auto& [k, c] : kinds) {
        if (c > 1)
            errs.push_back(Json::object({{"flow", Json()}, {"node", Json()}, {"level", "error"},
                                         {"message", std::format("{} enabled flows are the {} flow; keep one.", c, k)}}));
    }
    return errs;
}

Json runnable(const Json& flows) {
    std::set<std::string> bad;
    if (auto errs = validate_flows(flows)) {
        for (const auto& e : errs->items())
            if (e["level"] == Json("error") && e["flow"].truthy()) bad.insert(e["flow"].str());
    } else {
        return Json::object();
    }
    Json out = Json::object();
    for (const auto& f : flows.items())
        if (f["enabled"].truthy() && !bad.contains(f["id"].str())) out.set(f["id"].str(), f);
    return out;
}

const Json& default_system_flows() {
    static const Json v = [] {
        Json phrases = Json::array();
        for (const char* p : {"talk to a human", "speak to a person", "human agent", "real person", "speak to someone",
                              "talk to someone", "customer service"})
            phrases.push_back(p);
        auto esc = clean_flow(Json::object(
            {{"id", "sys_escalate"}, {"name", "Escalate"}, {"system", "escalate"}, {"description", "The user asks for a person."},
             {"trigger", Json::object({{"phrases", phrases}})}, {"start", "m"},
             {"nodes", Json(Json::Array{Json::object({{"id", "m"}, {"type", "message"}, {"next", "e"},
                                                      {"text", "I'm passing this conversation to a person. Someone will follow up with you here."}}),
                                        Json::object({{"id", "e"}, {"type", "end"}, {"scope", "flow"}})})}}));
        auto error = clean_flow(Json::object(
            {{"id", "sys_error"}, {"name", "On error"}, {"system", "error"}, {"start", "m"},
             {"nodes", Json(Json::Array{Json::object({{"id", "m"}, {"type", "message"}, {"next", "e"},
                                                      {"text", "Sorry, something went wrong on my side. Could you say that again?"}}),
                                        Json::object({{"id", "e"}, {"type", "end"}, {"scope", "flow"}})})}}));
        return Json::object({{"escalate", esc ? *esc : Json()}, {"error", error ? *error : Json()}});
    }();
    return v;
}

Result<Json> payload(const Json& flows) {
    auto errs = validate_flows(flows);
    if (!errs) return errs;
    auto list = [](const std::vector<std::string>& v, std::string_view prefix = {}) {
        Json a = Json::array();
        for (const auto& s : v) a.push_back(std::string(prefix) + s);
        return a;
    };
    return Json::object({{"flows", flows}, {"errors", std::move(*errs)}, {"defaults", default_system_flows()},
                         {"meta", Json::object({{"node_types", list(node_types())}, {"entities", list(entities())},
                                                {"system_kinds", list(system_kinds())}, {"system_vars", list(system_vars(), "sys.")},
                                                {"functions", list(functions())}, {"max_nodes", static_cast<std::int64_t>(kMaxNodes)},
                                                {"max_steps", kMaxStepsPerTurn}})}});
}

// ============================================================================================ intent

Json intent_prompt(const Json& cands, std::string_view text) {
    std::string lines;
    std::size_t i = 0;
    for (const auto& f : cands.items()) {
        if (i > 0) lines += "\n";
        lines += std::format("{}. {}: {}", ++i, py::str(f["name"]), py::head(py::strip(f["description"].string_or("")), 300));
    }
    return Json(Json::Array{
        Json::object({{"role", "system"},
                      {"content", "You route a user's message to one of the conversation flows listed, or to none of them. "
                                  "Reply with JSON only, no other text: {\"flow\": <the flow's number, or 0 for none>, \"confidence\": <0.0 to 1.0>}."}}),
        Json::object({{"role", "user"}, {"content", std::format("Flows:\n{}\n\nMessage: {}", lines, py::head(py::strip(text), 1500))}})});
}

std::pair<std::int64_t, double> parse_intent(std::string_view reply_in, std::int64_t count) {
    const std::pair<std::int64_t, double> none{0, 0.0};
    auto stripped = py::rx(R"(<think>.*?</think>)", textlib::kDotAll).sub("", reply_in);
    const std::string reply = stripped ? *stripped : std::string(reply_in);
    auto m = first(R"(\{[^{}]{0,300}\})", reply);
    if (!m) return none;
    auto data = Json::parse(m->group(0).value_or(""));
    if (!data || !data->is_object()) return none;
    const Json fv = (*data)["flow"].truthy() ? (*data)["flow"] : Json(0);
    std::int64_t n = 0;
    if (fv.is_bool() || fv.is_int()) {
        n = fv.is_bool() ? (fv.bool_or(false) ? 1 : 0) : fv.int_or(0);
    } else if (fv.is_number()) {
        const double d = fv.double_or(0);
        if (!std::isfinite(d) || std::fabs(d) > 9e18) return none;
        n = static_cast<std::int64_t>(std::trunc(d));
    } else if (fv.is_string()) {
        std::string s;
        for (char c : py::strip(fv.str()))
            if (c != '_') s += c;
        std::string_view sv = s;
        if (!sv.empty() && sv[0] == '+') sv.remove_prefix(1);
        auto r = std::from_chars(sv.data(), sv.data() + sv.size(), n);
        if (sv.empty() || r.ec != std::errc() || r.ptr != sv.data() + sv.size()) return none;
    } else {
        return none;
    }
    const Json cv = data->contains("confidence") ? (*data)["confidence"] : Json(0.5);
    auto c = py::to_float(cv);
    if (!c) return none;
    if (0 <= n && n <= count) {
        const double mn = *c < 1.0 ? *c : 1.0;
        return {n, mn > 0.0 ? mn : 0.0};
    }
    return none;
}

// ============================================================================================ state

Json new_state() {
    return Json::object({{"v", 1}, {"flow", Json()}, {"node", Json()}, {"awaiting", Json()}, {"retries", 0},
                         {"vars", Json::object()}, {"globals", Json::object()}, {"agent", Json()}});
}

namespace {
Json clean_vars(const Json& raw) {
    Json out = Json::object();
    if (!raw.is_object()) return out;
    std::size_t i = 0;
    for (const auto& [k, v0] : raw.members()) {
        if (i++ >= kMaxVars) break;
        if (!py::rx(R"([A-Za-z_]\w{0,39})").fullmatch(k).value_or(std::nullopt)) continue;
        Json v = v0;
        if (v.is_string()) {
            v = Json(std::string(py::head(v.str(), kMaxText)));
        } else if (v.is_array()) {
            Json a = Json::array();
            for (std::size_t j = 0; j < v.size() && j < kMaxListItems; ++j) {
                const Json& x = v[j];
                a.push_back(x.is_number() || x.is_bool() ? x : Json(std::string(py::head(to_text(x), 500))));
            }
            v = std::move(a);
        } else if (!v.is_number() && !v.is_bool() && !v.is_null()) {
            v = Json(std::string(py::head(to_text(v), kMaxText)));
        }
        out.set(k, std::move(v));
    }
    return out;
}
}   // namespace

Json clean_state(const Json& raw, const Json& flows) {
    Json st = new_state();
    if (!raw.is_object()) return st;
    st.set("globals", clean_vars(raw["globals"]));
    const std::string agent = nid(raw["agent"]);
    st.set("agent", agent.empty() ? Json() : Json(agent));
    const Json& fid = raw["flow"];
    if (fid.is_string() && flows.contains(fid.str())) {
        const Json& aw = raw["awaiting"];
        if (aw.is_string()) {
            for (const auto& n : flows[fid.str()]["nodes"].items()) {
                if (n["id"] == aw) {
                    if (n["type"] == Json("question")) {
                        st.set("flow", fid);
                        st.set("node", aw);
                        st.set("awaiting", aw);
                        st.set("vars", clean_vars(raw["vars"]));
                        st.set("retries", static_cast<std::int64_t>(num_(raw["retries"], 0, 0, 5)));
                    }
                    break;
                }
            }
        }
    }
    return st;
}

std::string stricter_mode(std::string_view a, std::string_view b) {
    auto rank = [](std::string_view m) { return m == "plan" ? 0 : (m == "auto" ? 2 : 1); };
    auto norm = [](std::string_view m) { return m == "plan" || m == "ask" || m == "auto" ? std::string(m) : std::string("ask"); };
    const std::string x = norm(a), y = norm(b);
    return rank(x) <= rank(y) ? x : y;
}

std::optional<StateKey> state_key(std::string_view user, std::string_view session_id, bool temporary, std::string_view agent_id) {
    if (temporary || !re_search(R"(^[A-Za-z0-9_-]{1,64}$)", session_id)) return std::nullopt;
    return StateKey{user.empty() ? std::string("owner") : std::string(user), std::string(session_id), std::string(agent_id)};
}

std::string_view state_schema() noexcept {
    return "CREATE TABLE IF NOT EXISTS flow_state (user_id TEXT NOT NULL, session_id TEXT NOT NULL, agent_id TEXT NOT NULL, "
           "data TEXT NOT NULL, updated REAL NOT NULL, PRIMARY KEY (user_id, session_id, agent_id));"
           "CREATE INDEX IF NOT EXISTS flow_state_updated ON flow_state(updated);";
}

bool state_empty(const Json& state) {
    return !state.truthy() || (!state["flow"].truthy() && !state["globals"].truthy() && !state["agent"].truthy());
}

Json StateStore::load(const StateKey& key) const {
    if (db_ == nullptr) return Json();
    auto row = db_->one("SELECT data FROM flow_state WHERE user_id=? AND session_id=? AND agent_id=?",
                        {db::Value(key.user), db::Value(key.session), db::Value(key.agent)});
    if (!row || !*row) return Json();
    auto parsed = Json::parse((*row)->text_or("data", ""));
    return parsed ? *parsed : Json();
}

Status StateStore::save(const StateKey& key, const Json& state, double now) {
    if (db_ == nullptr) return {};
    if (state_empty(state)) {
        auto r = db_->execute("DELETE FROM flow_state WHERE user_id=? AND session_id=? AND agent_id=?",
                              {db::Value(key.user), db::Value(key.session), db::Value(key.agent)});
        if (!r) return std::unexpected(r.error());
        return {};
    }
    auto r = db_->execute(
        "INSERT INTO flow_state (user_id, session_id, agent_id, data, updated) VALUES (?,?,?,?,?) "
        "ON CONFLICT(user_id, session_id, agent_id) DO UPDATE SET data=excluded.data, updated=excluded.updated",
        {db::Value(key.user), db::Value(key.session), db::Value(key.agent),
         db::Value(python_json_dumps(state, PythonDumpOptions{.ensure_ascii = false})), db::Value(now)});
    if (!r) return std::unexpected(r.error());
    return {};
}

std::int64_t StateStore::purge(double cutoff) {
    if (db_ == nullptr) return 0;
    std::int64_t n = 0;
    if (auto row = db_->one("SELECT COUNT(*) AS n FROM flow_state WHERE updated<?", {db::Value(cutoff)}); row && *row)
        n = (*row)->int_or("n", 0);
    (void)db_->execute("DELETE FROM flow_state WHERE updated<?", {db::Value(cutoff)});
    return n;
}

}   // namespace astrala::feat_flows
