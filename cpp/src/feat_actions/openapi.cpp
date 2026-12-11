// OpenAPI import. Python reference: astrala/actions.py (load_spec, _depth_ok, _Refs, _snake, _simple, operations).
#include <algorithm>
#include <format>
#include <set>

#include "astrala/feat_actions/yaml.hpp"
#include "common.hpp"
#include "engine.hpp"

namespace astrala::feat_actions {

namespace {

constexpr std::string_view kTypes[] = {"string", "integer", "number", "boolean", "array", "object"};

bool depth_ok(const Json& doc) {
    std::vector<std::pair<const Json*, std::size_t>> stack{{&doc, 0}};
    std::size_t count = 0;
    while (!stack.empty()) {
        auto [o, d] = stack.back();
        stack.pop_back();
        if (++count > kMaxDocNodes || d > kMaxDocDepth) return false;
        if (o->is_object())
            for (const auto& [k, v] : o->members()) stack.emplace_back(&v, d + 1);
        else if (o->is_array())
            for (const auto& v : o->items()) stack.emplace_back(&v, d + 1);
    }
    return true;
}

// Nesting depth of a JSON text (brackets outside strings), to refuse what json.loads would hit RecursionError on.
std::size_t json_nesting(std::string_view s) {
    std::size_t depth = 0, max_depth = 0;
    bool in_str = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (in_str) {
            if (c == '\\') ++i;
            else if (c == '"') in_str = false;
        } else if (c == '"') {
            in_str = true;
        } else if (c == '[' || c == '{') {
            max_depth = std::max(max_depth, ++depth);
        } else if ((c == ']' || c == '}') && depth > 0) {
            --depth;
        }
    }
    return max_depth;
}

class Refs {
public:
    explicit Refs(const Json& doc) : doc_(doc) {}

    Result<Json> resolve(const Json& node, std::size_t depth, std::vector<std::string>& seen) {
        if (depth > 20) return Json::object();
        if (++nodes_ > kMaxRefNodes) return std::unexpected(action_error("The document expands too many references."));
        if (node.is_object()) {
            if (const Json* ref = node.find("$ref")) {
                if (!ref->is_string() || !ref->str().starts_with("#/"))
                    return std::unexpected(action_error("Only local references (#/...) are supported."));
                const std::string& r = ref->str();
                if (std::ranges::find(seen, r) != seen.end()) return Json::object();
                if (++used_ > kMaxRefExpansions) return std::unexpected(action_error("The document expands too many references."));
                const Json* target = &doc_;
                std::size_t i = 2;
                while (true) {
                    const std::size_t j = r.find('/', i);
                    std::string part = r.substr(i, j == std::string::npos ? std::string::npos : j - i);
                    part = replace_all(replace_all(part, "~1", "/"), "~0", "~");
                    const Json* next = target->is_object() ? target->find(part) : nullptr;
                    if (next == nullptr) return std::unexpected(action_error(std::format("Unresolvable reference {}.", cp_head(r, 80))));
                    target = next;
                    if (j == std::string::npos) break;
                    i = j + 1;
                }
                seen.push_back(r);
                auto out = resolve(*target, depth + 1, seen);
                seen.pop_back();
                return out;
            }
            Json out = Json::object();
            std::size_t n = 0;
            for (const auto& [k, v] : node.members()) {
                if (n++ >= 200) break;
                auto x = resolve(v, depth + 1, seen);
                if (!x) return x;
                out.set(k, std::move(*x));
            }
            return out;
        }
        if (node.is_array()) {
            Json out = Json::array();
            std::size_t n = 0;
            for (const auto& v : node.items()) {
                if (n++ >= 200) break;
                auto x = resolve(v, depth + 1, seen);
                if (!x) return x;
                out.push_back(std::move(*x));
            }
            return out;
        }
        return node;
    }

private:
    const Json& doc_;
    std::size_t used_ = 0;
    std::size_t nodes_ = 0;
};

Json simple(const Json& schema) {
    Json t = schema.is_object() ? schema["type"] : Json();
    if (t.is_array()) {
        Json pick("string");
        for (const auto& x : t.items()) {
            if (!(x == Json("null"))) {
                pick = x;
                break;
            }
        }
        t = pick;
    }
    const bool known = t.is_string() && std::ranges::find(kTypes, t.str()) != std::end(kTypes);
    Json out = Json::object({{"type", known ? t : Json("string")}});
    if (schema.is_object()) {
        if (schema["description"].truthy()) out.set("description", cp_head(py_str(schema["description"]), 300));
        if (schema["enum"].is_array()) {
            Json e = Json::array();
            std::size_t n = 0;
            for (const auto& x : schema["enum"].items()) {
                if (n++ >= 50) break;
                if (x.is_string() || x.is_number() || x.is_bool()) e.push_back(x);
            }
            out.set("enum", std::move(e));
        }
        if (out["type"] == Json("array")) {
            const Json& items = schema["items"];
            out.set("items", items.is_object() ? Json::object({{"type", items.contains("type") ? items["type"] : Json("string")}})
                                               : Json::object({{"type", "string"}}));
        }
    }
    return out;
}

Json merged(Json base, std::string_view key, Json value) {
    base.set(key, std::move(value));
    return base;
}

}   // namespace

std::string snake(std::string_view text) {
    std::string s;
    for (std::size_t i = 0; i < text.size();) {
        const char c = text[i];
        if (i + 1 < text.size() && ((c >= 'a' && c <= 'z') || ascii_digit(c)) && text[i + 1] >= 'A' && text[i + 1] <= 'Z') {
            s += c;
            s += '_';
            s += text[i + 1];
            i += 2;
        } else {
            s += c;
            ++i;
        }
    }
    std::string r;
    bool in_run = false;
    for (char c : s) {
        if (ascii_alnum(c)) {
            r += c;
            in_run = false;
        } else if (!in_run) {
            r += '_';
            in_run = true;
        }
    }
    std::size_t a = 0, b = r.size();
    while (a < b && r[a] == '_') ++a;
    while (b > a && r[b - 1] == '_') --b;
    std::string out = to_lower_ascii(r.substr(a, b - a));
    if (out.empty() || !ascii_alpha(out[0])) out = "op_" + out;
    out = out.substr(0, 48);
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}

Result<Json> load_spec(const Json& text_json) {
    if (!text_json.is_string() || py_strip(text_json.str()).empty()) return std::unexpected(action_error("The document is empty."));
    const std::string& text = text_json.str();
    if (text.size() > kMaxSpecBytes) return std::unexpected(action_error("The document is larger than 1 MB."));
    std::string_view s = text;
    while (!s.empty() && py_space(s.front())) s.remove_prefix(1);
    Json doc;
    if (s.starts_with('{')) {
        if (json_nesting(s) > kMaxJsonSpecDepth) return std::unexpected(action_error("The document is nested too deeply."));
        auto p = Json::parse(s, Json::ParseOptions{.max_depth = Json::kMaxDepthCeiling, .max_bytes = kMaxSpecBytes + 1});
        if (!p) return std::unexpected(action_error("The document could not be read (JSONDecodeError)."));
        doc = std::move(*p);
    } else {
        auto p = parse_yaml(s);
        if (!p) {
            if (p.error().code == "RecursionError") return std::unexpected(action_error("The document is nested too deeply."));
            return std::unexpected(action_error(std::format("The document could not be read ({}).", p.error().code)));
        }
        doc = std::move(*p);
    }
    if (!doc.is_object() || !depth_ok(doc)) return std::unexpected(action_error("The document is not an OpenAPI object (or is nested too deeply)."));
    const Json& v = doc["openapi"];
    if (!(v.truthy() ? py_str(v) : std::string()).starts_with("3."))
        return std::unexpected(action_error("Only OpenAPI 3 documents are supported (the 'openapi: 3.x' field is missing)."));
    if (!doc["paths"].is_object()) return std::unexpected(action_error("The document has no paths."));
    return doc;
}

Result<Json> operations(const Json& doc) {
    Refs refs(doc);
    Json ops = Json::array();
    std::size_t n_paths = 0;
    static constexpr std::string_view kMethods[] = {"get", "post", "put", "patch", "delete"};
    for (const auto& [path, item0] : doc["paths"].members()) {
        if (n_paths++ >= 1000) break;
        if (!item0.is_object() || !path.starts_with('/')) continue;
        std::vector<std::string> seen;
        auto item = refs.resolve(item0, 0, seen);
        if (!item) return std::unexpected(item.error());
        const Json common = (*item)["parameters"].is_array() ? (*item)["parameters"] : Json::array();
        for (auto method : kMethods) {
            const Json& op = (*item)[method];
            if (!op.is_object()) continue;
            Json props = Json::object();
            std::vector<std::string> required;
            Json params = common;
            if (op["parameters"].is_array())
                for (const auto& p : op["parameters"].items()) params.push_back(p);
            for (const auto& p : params.items()) {
                if (!p.is_object()) continue;
                const Json& in = p["in"];
                if (!(in == Json("path") || in == Json("query") || in == Json("header"))) continue;
                const Json name_v = p.contains("name") ? p["name"] : Json("");
                if (!valid_param_name(py_str(name_v))) continue;
                const std::string key = json_key(name_v);
                if (in == Json("header")) {
                    const std::string l = to_lower_ascii(py_str(name_v));
                    if (forbidden_header(l) || l == "authorization" || l == "cookie") continue;
                }
                const Json& sch = p["schema"];
                Json prop = merged(simple(sch.truthy() ? sch : Json::object()), "x-in", in);
                if (p["description"].truthy()) prop.set("description", cp_head(py_str(p["description"]), 300));
                props.set(key, std::move(prop));
                if (p["required"].truthy() || in == Json("path")) required.push_back(key);
            }
            const Json& rb = op["requestBody"];
            if (rb.is_object() && (rb["content"].is_object() || !rb["content"].truthy())) {
                const Json& body = rb["content"]["application/json"];
                if (body.is_object() && body["schema"].is_object()) {
                    const Json& bs = body["schema"];
                    const Json& bprops = bs["properties"];
                    std::size_t k = 0;
                    if (bprops.is_object()) {
                        for (const auto& [name, v] : bprops.members()) {
                            if (k++ >= kMaxParams) break;
                            if (!valid_param_name(name) || props.contains(name)) continue;
                            props.set(name, merged(simple(v.is_object() ? v : Json::object()), "x-in", Json("body")));
                            if (bs["required"].is_array()) {
                                for (const auto& r : bs["required"].items())
                                    if (r == Json(name)) {
                                        required.push_back(name);
                                        break;
                                    }
                            }
                        }
                    }
                }
            }
            const Json& opid = op["operationId"];
            const std::string name = snake(opid.truthy() ? py_str(opid) : std::format("{}_{}", method, path));
            const Json& sm = op["summary"].truthy() ? op["summary"] : op["description"];
            const std::string summary = cp_head(py_strip(sm.truthy() ? py_str(sm) : std::string()), 500);
            Json kept = Json::object();
            std::size_t c = 0;
            for (const auto& [k2, v2] : props.members()) {
                if (c++ >= kMaxParams) break;
                kept.set(k2, v2);
            }
            std::set<std::string> req;
            for (const auto& r : required)
                if (props.contains(r)) req.insert(r);
            Json req_json = Json::array();
            for (const auto& r : req) req_json.push_back(r);
            const std::string up = text::to_upper_ascii(method);
            ops.push_back(Json::object({{"key", std::format("{} {}", up, path)}, {"name", name}, {"method", up}, {"path", cp_head(path, 1000)},
                                        {"summary", summary},
                                        {"params", Json::object({{"type", "object"}, {"properties", kept}, {"required", req_json}})},
                                        {"needs_approval", method != "get"}}));
            if (ops.size() >= kMaxOps) break;
        }
        if (ops.size() >= kMaxOps) break;
    }
    std::vector<std::pair<std::string, int>> counts;
    for (auto& o : *ops.mutable_items()) {
        const std::string nm = o["name"].str();
        int n = 0;
        auto it = std::ranges::find_if(counts, [&](const auto& p) { return p.first == nm; });
        if (it == counts.end()) counts.emplace_back(nm, 1);
        else n = it->second++;
        if (n) o.set("name", std::format("{}_{}", nm.substr(0, 44), n + 1));
    }
    Json servers = Json::array();
    if (doc["servers"].is_array()) {
        for (const auto& s : doc["servers"].items()) {
            if (s.is_object() && s["url"].is_string()) {
                servers.push_back(cp_head(s["url"].str(), 300));
                if (servers.size() >= 5) break;
            }
        }
    }
    const Json info = doc["info"].is_object() ? doc["info"] : Json::object();
    const std::string title = cp_head(info["title"].truthy() ? py_str(info["title"]) : std::string("API"), 120);
    return Json::object({{"title", title}, {"servers", servers}, {"operations", ops}});
}

}   // namespace astrala::feat_actions
