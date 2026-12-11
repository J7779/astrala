// astrala_jinja interpreter: values, operators, attribute/item access, calls, macros, statements.
// Python reference: jinja2 3.1.6 runtime.py (Undefined, Macro, LoopContext, Namespace), sandbox.py
// (ImmutableSandboxedEnvironment getattr/getitem/call, modifies_known_mutable), compiler.py (scoping as observed),
// and cpp/helpers/template.py (Bounded: call_binop, call, guarded filters, bounded range, tojson).
#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

#include "runtime.hpp"

namespace astrala::jinja::detail {

// ================================================================================================== values

Value Value::str(std::string x) {
    Value v;
    v.kind = VK::string;
    v.p = std::make_shared<const std::string>(std::move(x));
    return v;
}
Value Value::markup(std::string x) {
    Value v = str(std::move(x));
    v.kind = VK::markup;
    return v;
}
namespace {
std::uint32_t nest_of(const List& items) noexcept {
    std::uint32_t n = 0;
    for (const Value& x : items) n = std::max(n, x.nest);
    return n + 1;
}
}   // namespace

Value Value::list(List items) {
    Value v;
    v.kind = VK::list;
    v.nest = nest_of(items);
    v.p = std::make_shared<const ListData>(ListData{std::move(items), "list"});
    return v;
}
Value Value::tuple(List items) {
    Value v;
    v.kind = VK::tuple;
    v.nest = nest_of(items);
    v.p = std::make_shared<const ListData>(ListData{std::move(items), "tuple"});
    return v;
}
Value Value::view(List items, std::string type_name) {
    Value v;
    v.kind = VK::view;
    v.nest = nest_of(items);
    v.p = std::make_shared<const ListData>(ListData{std::move(items), std::move(type_name)});
    return v;
}
Value Value::dict_of(std::shared_ptr<const DictData> d) {
    Value v;
    v.kind = VK::dict;
    std::uint32_t n = 0;
    for (const auto& [k, x] : d->entries) n = std::max({n, k.nest, x.nest});
    v.nest = n + 1;
    v.p = std::move(d);
    return v;
}
Value Value::undefined(std::string name, std::string hint, std::string obj_desc, bool has_obj, bool security,
                       bool name_is_str) {
    Value v;
    v.kind = VK::undefined;
    v.p = std::make_shared<const UndefData>(
        UndefData{std::move(name), std::move(hint), std::move(obj_desc), has_obj, name_is_str, security});
    return v;
}

const std::string& Value::sv() const noexcept {
    static const std::string empty;
    auto* x = get<const std::string>();
    return x && *x ? **x : empty;
}
const List& Value::items() const noexcept {
    static const List empty;
    const ListData* l = listdata();
    return l ? l->items : empty;
}
double Value::as_double() const noexcept {
    if (kind == VK::real) return d;
    return static_cast<double>(as_int());
}

const Value* DictData::find_str(std::string_view k) const noexcept {
    auto it = str_index.find(k);
    return it == str_index.end() ? nullptr : &entries[it->second].second;
}

Value* NamespaceData::find(std::string_view k) noexcept {
    for (auto& [n, v] : attrs) {
        if (n == k) return &v;
    }
    return nullptr;
}

Value* Frame::find_local(std::string_view name) noexcept {
    for (auto& [n, v] : vars) {
        if (n == name) return &v;
    }
    return nullptr;
}
void Frame::set(std::string_view name, Value v) {
    if (Value* x = find_local(name)) {
        *x = std::move(v);
        return;
    }
    vars.emplace_back(std::string(name), std::move(v));
}

const Value* Args::kwarg(std::string_view name) const noexcept {
    for (auto& [n, v] : kw) {
        if (n == name) return &v;
    }
    return nullptr;
}

std::string undefined_message(const UndefData& u) {
    if (!u.hint.empty()) return u.hint;
    if (!u.has_obj) return std::format("'{}' is undefined", u.name);
    if (!u.name_is_str) return std::format("{} has no element {}", u.obj_desc, u.name);
    return std::format("'{}' has no attribute '{}'", u.obj_desc, u.name);
}

std::unexpected<Error> undefined_error(const Value& v) {
    const UndefData* u = v.undef();
    if (!u) return err("undefined", "undefined value");
    return err(u->security ? "security" : "undefined", undefined_message(*u));
}

namespace {

std::shared_ptr<DictData> make_dict_data() { return std::make_shared<DictData>(); }

void dict_put(DictData& d, Value k, Value v) {
    if (k.kind == VK::string) {
        auto it = d.str_index.find(k.sv());
        if (it != d.str_index.end()) {
            d.entries[it->second].second = std::move(v);
            return;
        }
        d.str_index.emplace(k.sv(), d.entries.size());
    }
    d.entries.emplace_back(std::move(k), std::move(v));
}

}   // namespace

Value from_json(const Json& j) {
    switch (j.kind()) {
        case Json::Kind::null: return Value::none();
        case Json::Kind::boolean: return Value::boolean(j.bool_or(false));
        case Json::Kind::integer: return Value::integer(j.int_or(0));
        case Json::Kind::real: return Value::real(j.double_or(0.0));
        case Json::Kind::string: return Value::str(j.str());
        case Json::Kind::array: {
            List items;
            items.reserve(j.items().size());
            for (const Json& x : j.items()) items.push_back(from_json(x));
            return Value::list(std::move(items));
        }
        case Json::Kind::object: {
            auto d = make_dict_data();
            for (const auto& [k, v] : j.members()) dict_put(*d, Value::str(k), from_json(v));
            return Value::dict_of(std::move(d));
        }
    }
    return Value::none();
}

std::string type_name(const Value& v) {
    switch (v.kind) {
        case VK::undefined: return "Undefined";
        case VK::none: return "NoneType";
        case VK::boolean: return "bool";
        case VK::integer: return "int";
        case VK::real: return "float";
        case VK::string: return "str";
        case VK::markup: return "Markup";
        case VK::list: return "list";
        case VK::tuple: return "tuple";
        case VK::dict: return "dict";
        case VK::range: return "range";
        case VK::view: return v.listdata() ? v.listdata()->type_name : "dict_items";
        case VK::iter: return v.iter() ? v.iter()->type_name : "generator";
        case VK::ns: return "Namespace";
        case VK::macro: return "Macro";
        case VK::callable: {
            // the classes and functions jinja2 / template.py put in the globals, and bound methods
            const CallableData* c = v.fn();
            if (!c) return "builtin_function_or_method";
            if (c->name == "self") return "TemplateReference";
            if (c->name == "cycler" || c->name == "joiner" || c->name == "dict" || c->name == "namespace") return "type";
            if (c->name == "range" || c->name == "lipsum" || c->name == "raise_exception" || c->name == "strftime_now") return "function";
            if (c->name.starts_with("loop.") || c->name.starts_with("cycler.")) return "method";
            return "builtin_function_or_method";
        }
        case VK::loop: return "LoopContext";
        case VK::cycler: return "Cycler";
        case VK::joiner: return "Joiner";
    }
    return "object";
}

std::string object_type_repr(const Value& v) {
    switch (v.kind) {
        case VK::none: return "None";
        case VK::ns: return "jinja2.utils.Namespace object";
        case VK::loop: return "jinja2.runtime.LoopContext object";
        case VK::macro: return "jinja2.runtime.Macro object";
        case VK::cycler: return "jinja2.utils.Cycler object";
        case VK::joiner: return "jinja2.utils.Joiner object";
        case VK::markup: return "markupsafe.Markup object";
        case VK::undefined: return "jinja2.runtime.Undefined object";
        case VK::callable:
            if (v.fn() && v.fn()->name == "self") return "jinja2.runtime.TemplateReference object";
            return type_name(v) + " object";
        default: return type_name(v) + " object";
    }
}

bool truthy(const Value& v) noexcept {
    switch (v.kind) {
        case VK::undefined: return false;
        case VK::none: return false;
        case VK::boolean: return v.b;
        case VK::integer: return v.i != 0;
        case VK::real: return v.d != 0.0;
        case VK::string: case VK::markup: return !v.sv().empty();
        case VK::list: case VK::tuple: case VK::view: return !v.items().empty();
        case VK::dict: return v.dict() && !v.dict()->entries.empty();
        case VK::range: {
            const RangeData* r = v.range();
            return r && ((r->step > 0 && r->start < r->stop) || (r->step < 0 && r->start > r->stop));
        }
        default: return true;   // generators, namespaces, macros, callables, loop objects
    }
}

// ================================================================================================== AST scans

namespace {

bool expr_uses(const Expr* e, std::string_view name);

bool body_uses(const Body& body, std::string_view name) {
    for (const auto& s : body) {
        if (s->kind == SK::block) continue;
        for (const auto& e : s->exprs) {
            if (expr_uses(e.get(), name)) return true;
        }
        for (const auto& e : s->targets) {
            if (expr_uses(e.get(), name)) return true;
        }
        if (expr_uses(s->expr.get(), name) || expr_uses(s->test.get(), name) || expr_uses(s->filter.get(), name)) return true;
        if (s->kind != SK::set && s->kind != SK::for_ && expr_uses(s->target.get(), name)) return true;
        if (body_uses(s->body, name) || body_uses(s->else_body, name)) return true;
        for (const auto& [t, b] : s->elifs) {
            if (expr_uses(t.get(), name) || body_uses(b, name)) return true;
        }
        if (s->shared_body && body_uses(*s->shared_body, name)) return true;
        if (s->sig) {
            for (const auto& d : s->sig->defaults) {
                if (expr_uses(d.get(), name)) return true;
            }
        }
    }
    return false;
}

bool expr_uses(const Expr* e, std::string_view name) {
    if (!e) return false;
    if (e->kind == EK::name && e->name == name) return true;
    for (const auto& x : e->items) {
        if (expr_uses(x.get(), name)) return true;
    }
    for (const auto& k : e->kwargs) {
        if (expr_uses(k.value.get(), name)) return true;
    }
    return expr_uses(e->a.get(), name) || expr_uses(e->b.get(), name) || expr_uses(e->c.get(), name) ||
           expr_uses(e->dyn_args.get(), name) || expr_uses(e->dyn_kwargs.get(), name) ||
           expr_uses(e->slice_start.get(), name) || expr_uses(e->slice_stop.get(), name) ||
           expr_uses(e->slice_step.get(), name);
}

St check_expr_names(const Expr* e) {
    if (!e) return {};
    if (e->kind == EK::filter && !filter_exists(e->name)) return err("assertion", std::format("No filter named '{}'.", e->name));
    if (e->kind == EK::test && !test_exists(e->name)) return err("assertion", std::format("No test named '{}'.", e->name));
    for (const auto& x : e->items) {
        if (auto st = check_expr_names(x.get()); !st) return st;
    }
    for (const auto& k : e->kwargs) {
        if (auto st = check_expr_names(k.value.get()); !st) return st;
    }
    for (const Expr* x : {e->a.get(), e->b.get(), e->c.get(), e->dyn_args.get(), e->dyn_kwargs.get(), e->slice_start.get(),
                          e->slice_stop.get(), e->slice_step.get()}) {
        if (auto st = check_expr_names(x); !st) return st;
    }
    return {};
}

}   // namespace

bool body_uses_name(const Body& body, std::string_view name) { return body_uses(body, name); }

St check_names(const Body& body) {
    for (const auto& s : body) {
        for (const auto& e : s->exprs) {
            if (auto st = check_expr_names(e.get()); !st) return st;
        }
        for (const Expr* x : {s->expr.get(), s->test.get(), s->filter.get(), s->target.get()}) {
            if (auto st = check_expr_names(x); !st) return st;
        }
        if (auto st = check_names(s->body); !st) return st;
        if (auto st = check_names(s->else_body); !st) return st;
        for (const auto& [t, b] : s->elifs) {
            if (auto st = check_expr_names(t.get()); !st) return st;
            if (auto st = check_names(b); !st) return st;
        }
        if (s->shared_body) {
            if (auto st = check_names(*s->shared_body); !st) return st;
        }
        if (s->sig) {
            for (const auto& d : s->sig->defaults) {
                if (auto st = check_expr_names(d.get()); !st) return st;
            }
        }
    }
    return {};
}

// ================================================================================================== interpreter

namespace {

constexpr std::size_t kMaxEvalDepth = 3000;      // C++ recursion through eval/exec (render runs on a 64 MiB stack)
constexpr std::size_t kMaxStringBytes = 64 * 1024 * 1024;
constexpr int kMaxReprDepth = 200;
constexpr std::uint64_t kTimeCheckEvery = 1024;

struct DepthGuard {
    std::size_t& d;
    explicit DepthGuard(std::size_t& x) : d(x) { ++d; }
    ~DepthGuard() { --d; }
    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;
};

std::unexpected<Error> overflow() { return err("unsupported", "integers beyond 64 bits are not supported"); }

std::string float_str(double d) { return python_float_repr(d, false); }

std::string int_str(std::int64_t i) { return std::format("{}", i); }

std::size_t bit_length(std::int64_t v) {
    std::uint64_t u = v < 0 ? (v == INT64_MIN ? (std::uint64_t{1} << 63) : static_cast<std::uint64_t>(-v)) : static_cast<std::uint64_t>(v);
    std::size_t n = 0;
    while (u) {
        ++n;
        u >>= 1;
    }
    return n;
}

// len() for the Bounded size() helper: str/list/tuple/dict, else 0.
std::size_t bounded_size(const Value& v) {
    switch (v.kind) {
        case VK::string: case VK::markup: return cp_count(v.sv());
        case VK::list: case VK::tuple: return v.items().size();
        case VK::dict: return v.dict() ? v.dict()->entries.size() : 0;
        default: return 0;
    }
}

// Python float floor division / modulo (CPython float_divmod).
std::pair<double, double> float_divmod(double vx, double wx) {
    double mod = std::fmod(vx, wx);
    double div = (vx - mod) / wx;
    if (mod != 0.0) {
        if ((wx < 0) != (mod < 0)) {
            mod += wx;
            div -= 1.0;
        }
    } else {
        mod = std::copysign(0.0, wx);
    }
    double floordiv = 0.0;
    if (div != 0.0) {
        floordiv = std::floor(div);
        if (div - floordiv > 0.5) floordiv += 1.0;
    } else {
        floordiv = std::copysign(0.0, vx / wx);
    }
    return {floordiv, mod};
}

}   // namespace

Interp::Interp(const Options& o, const Json& context) : opt(o) {
    auto d = make_dict_data();
    if (context.is_object()) {
        for (const auto& [k, v] : context.members()) dict_put(*d, Value::str(k), from_json(v));
    }
    context_ = std::move(d);
    root_ = std::make_shared<Frame>();
    deadline_ = std::chrono::steady_clock::now() + opt.limits.max_time;
}

St Interp::charge(std::size_t bytes) {
    charged_ += bytes;
    if (charged_ > opt.limits.max_value_bytes) return err("limit", "Template error: it needs too much memory.");
    return {};
}

St Interp::check_string(std::size_t bytes) {
    if (bytes > kMaxStringBytes) return err("limit", "Template error: it needs too much memory.");
    return charge(bytes);
}

St Interp::tick() {
    ++steps_;
    if (steps_ > opt.limits.max_steps) return err("limit", "Template error: the template runs too long.");
    if (steps_ % kTimeCheckEvery == 0 && std::chrono::steady_clock::now() > deadline_)
        return err("limit", "Template error: the template runs too long.");
    return {};
}

St Interp::emit(std::string& out, std::string_view text, bool top) {
    if (top) {
        output_chars_ += cp_count(text);
        if (output_chars_ > opt.limits.max_output_chars) return err("too_long", "The rendered prompt is too long.");
    } else if (out.size() + text.size() > kMaxStringBytes) {
        return err("limit", "Template error: it needs too much memory.");
    }
    if (auto st = charge(text.size()); !st) return st;
    out.append(text);
    return {};
}

// ------------------------------------------------------------------------------------------------ conversions

R<std::string> Interp::to_str(const Value& v, int depth_now) {
    switch (v.kind) {
        case VK::undefined: return std::string();
        case VK::string: case VK::markup: return v.sv();
        case VK::none: return std::string("None");
        case VK::boolean: return std::string(v.b ? "True" : "False");
        case VK::integer: return int_str(v.i);
        case VK::real: return float_str(v.d);
        default: return repr(v, depth_now);
    }
}

R<std::string> Interp::repr(const Value& v, int depth_now) {
    if (depth_now > kMaxReprDepth) return err("unsupported", "printing a value nested this deeply is not supported");
    switch (v.kind) {
        case VK::undefined: return std::string("Undefined");
        case VK::none: return std::string("None");
        case VK::boolean: return std::string(v.b ? "True" : "False");
        case VK::integer: return int_str(v.i);
        case VK::real: return float_str(v.d);
        case VK::string: return py_str_repr(v.sv());
        case VK::markup: return "Markup(" + py_str_repr(v.sv()) + ")";
        case VK::list: case VK::tuple: case VK::view: {
            std::string out;
            bool tup = v.kind == VK::tuple;
            if (v.kind == VK::view) out = type_name(v) + "([";
            else out = tup ? "(" : "[";
            bool first = true;
            for (const Value& x : v.items()) {
                if (!first) out += ", ";
                first = false;
                auto r = repr(x, depth_now + 1);
                if (!r) return r;
                out += *r;
                if (out.size() > kMaxStringBytes) return err("limit", "Template error: it needs too much memory.");
            }
            if (tup && v.items().size() == 1) out += ",";
            out += v.kind == VK::view ? "])" : tup ? ")" : "]";
            return out;
        }
        case VK::dict: {
            std::string out = "{";
            bool first = true;
            for (const auto& [k, x] : v.dict()->entries) {
                if (!first) out += ", ";
                first = false;
                auto rk = repr(k, depth_now + 1);
                if (!rk) return rk;
                auto rv = repr(x, depth_now + 1);
                if (!rv) return rv;
                out += *rk + ": " + *rv;
                if (out.size() > kMaxStringBytes) return err("limit", "Template error: it needs too much memory.");
            }
            return out + "}";
        }
        case VK::range: {
            const RangeData* r = v.range();
            if (r->step == 1) return std::format("range({}, {})", r->start, r->stop);
            return std::format("range({}, {}, {})", r->start, r->stop, r->step);
        }
        case VK::ns: {
            std::string out = "<Namespace {";
            bool first = true;
            for (const auto& [k, x] : v.ns()->attrs) {
                if (!first) out += ", ";
                first = false;
                auto rv = repr(x, depth_now + 1);
                if (!rv) return rv;
                out += py_str_repr(k) + ": " + *rv;
            }
            return out + "}>";
        }
        case VK::callable:
            if (v.fn() && v.fn()->name == "self") return std::string("<TemplateReference None>");
            return err("unsupported", std::format("printing a {} object is not supported (Python prints its memory address)", type_name(v)));
        default:
            return err("unsupported", std::format("printing a {} object is not supported (Python prints its memory address)", type_name(v)));
    }
}

R<Json> Interp::to_json(const Value& v, int depth_now) {
    if (depth_now > kMaxReprDepth) return err("unsupported", "a value nested this deeply cannot be converted to JSON");
    switch (v.kind) {
        case VK::none: return Json();
        case VK::boolean: return Json(v.b);
        case VK::integer: return Json(static_cast<long long>(v.i));
        case VK::real:
            if (!std::isfinite(v.d)) return err("unsupported", "NaN and infinity in tojson are not supported");
            return Json(v.d);
        case VK::string: case VK::markup: return Json(v.sv());
        case VK::list: case VK::tuple: {
            Json::Array a;
            for (const Value& x : v.items()) {
                auto j = to_json(x, depth_now + 1);
                if (!j) return j;
                a.push_back(std::move(*j));
            }
            return Json(std::move(a));
        }
        case VK::dict: {
            Json::Object o;
            for (const auto& [k, x] : v.dict()->entries) {
                std::string key;
                switch (k.kind) {
                    case VK::string: case VK::markup: key = k.sv(); break;
                    case VK::integer: key = int_str(k.i); break;
                    case VK::boolean: key = k.b ? "true" : "false"; break;
                    case VK::none: key = "null"; break;
                    case VK::real:
                        if (!std::isfinite(k.d)) return err("unsupported", "NaN and infinity in tojson are not supported");
                        key = float_str(k.d);
                        break;
                    default:
                        return err("type", std::format("keys must be str, int, float, bool or None, not {}", type_name(k)));
                }
                auto j = to_json(x, depth_now + 1);
                if (!j) return j;
                o.emplace_back(std::move(key), std::move(*j));
            }
            return Json(std::move(o));
        }
        default:
            return err("type", std::format("Object of type {} is not JSON serializable", type_name(v)));
    }
}

R<bool> Interp::eq(const Value& a, const Value& b, int depth_now) {
    if (depth_now > kMaxReprDepth) return err("recursion", "Template error: nested too deeply.");
    if (a.is_num() && b.is_num()) {
        if (a.kind == VK::real || b.kind == VK::real) {
            if (a.kind == VK::real && b.kind == VK::real) return a.d == b.d;
            double d = a.kind == VK::real ? a.d : b.d;
            std::int64_t i = a.kind == VK::real ? b.as_int() : a.as_int();
            if (!std::isfinite(d) || d != std::trunc(d)) return false;
            if (d < -9.2233720368547758e18 || d >= 9.2233720368547758e18) return false;
            return static_cast<std::int64_t>(d) == i;
        }
        return a.as_int() == b.as_int();
    }
    bool as = a.kind == VK::string || a.kind == VK::markup;
    bool bs = b.kind == VK::string || b.kind == VK::markup;
    if (as || bs) return as && bs && a.sv() == b.sv();
    if (a.kind == VK::undefined || b.kind == VK::undefined) return a.kind == b.kind;
    if (a.kind == VK::none || b.kind == VK::none) return a.kind == b.kind;
    if ((a.kind == VK::list && b.kind == VK::list) || (a.kind == VK::tuple && b.kind == VK::tuple)) {
        const List& x = a.items();
        const List& y = b.items();
        if (x.size() != y.size()) return false;
        for (std::size_t k = 0; k < x.size(); ++k) {
            auto r = eq(x[k], y[k], depth_now + 1);
            if (!r || !*r) return r;
        }
        return true;
    }
    if (a.kind == VK::dict && b.kind == VK::dict) {
        const DictData* x = a.dict();
        const DictData* y = b.dict();
        if (x->entries.size() != y->entries.size()) return false;
        for (const auto& [k, v] : x->entries) {
            bool found = false;
            for (const auto& [k2, v2] : y->entries) {
                auto ke = eq(k, k2, depth_now + 1);
                if (!ke) return ke;
                if (*ke) {
                    auto ve = eq(v, v2, depth_now + 1);
                    if (!ve) return ve;
                    if (!*ve) return false;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }
        return true;
    }
    if (a.kind == VK::range && b.kind == VK::range) {
        auto la = iterate(a);
        auto lb = iterate(b);
        if (!la || !lb) return false;
        if (la->size() != lb->size()) return false;
        if (la->empty()) return true;
        return la->front().i == lb->front().i && (la->size() == 1 || (*la)[1].i == (*lb)[1].i);
    }
    if (a.kind != b.kind) return false;
    if (a.kind == VK::view) return err("unsupported", "comparing dict views is not supported");
    // identity for the reference kinds
    return a.p == b.p;
}

R<std::size_t> Interp::length(const Value& v) {
    switch (v.kind) {
        case VK::string: case VK::markup: return cp_count(v.sv());
        case VK::list: case VK::tuple: case VK::view: return v.items().size();
        case VK::dict: return v.dict()->entries.size();
        case VK::undefined: return std::size_t{0};
        case VK::range: {
            auto l = iterate(v);
            if (!l) return std::unexpected(l.error());
            return l->size();
        }
        case VK::ns: return v.ns()->attrs.size();
        default: return err("type", std::format("object of type '{}' has no len()", type_name(v)));
    }
}

R<List> Interp::iterate(const Value& v) {
    switch (v.kind) {
        case VK::list: case VK::tuple: case VK::view: return v.items();
        case VK::dict: {
            List keys;
            for (const auto& [k, x] : v.dict()->entries) keys.push_back(k);
            return keys;
        }
        case VK::string: {
            List chars;
            std::u32string cps = decode(v.sv());
            if (auto st = charge(cps.size() * sizeof(Value)); !st) return std::unexpected(st.error());
            chars.reserve(cps.size());
            for (char32_t c : cps) {
                std::string one;
                append_cp(one, c);
                chars.push_back(Value::str(std::move(one)));
            }
            return chars;
        }
        case VK::undefined: return List{};
        case VK::range: {
            const RangeData* r = v.range();
            List out;
            if (r->step > 0) {
                for (std::int64_t x = r->start; x < r->stop; x += r->step) {
                    out.push_back(Value::integer(x));
                    if (r->stop - x <= r->step) break;
                }
            } else {
                for (std::int64_t x = r->start; x > r->stop; x += r->step) {
                    out.push_back(Value::integer(x));
                    if (x - r->stop <= -r->step) break;
                }
            }
            return out;
        }
        case VK::iter: {
            IterData* it = v.iter();
            List out(it->items.begin() + static_cast<std::ptrdiff_t>(std::min(it->pos, it->items.size())), it->items.end());
            it->pos = it->items.size();
            if (it->error) {
                Error e = *it->error;
                it->error.reset();
                return std::unexpected(std::move(e));
            }
            return out;
        }
        case VK::markup: return err("unsupported", "iterating over a Markup string is not supported");
        case VK::ns: return err("type", "'Namespace' object is not iterable");
        default: return err("type", std::format("'{}' object is not iterable", type_name(v)));
    }
}

R<bool> Interp::contains(const Value& c, const Value& item) {
    if (c.kind == VK::string || c.kind == VK::markup) {
        if (item.kind == VK::undefined) return undefined_error(item);
        if (item.kind != VK::string && item.kind != VK::markup)
            return err("type", std::format("'in <string>' requires string as left operand, not {}", type_name(item)));
        return c.sv().find(item.sv()) != std::string::npos;
    }
    if (c.kind == VK::dict) {
        if (item.kind == VK::list || item.kind == VK::dict || item.kind == VK::ns)
            return err("type", std::format("unhashable type: '{}'", type_name(item)));
        if (item.kind == VK::string) return c.dict()->find_str(item.sv()) != nullptr;
        for (const auto& [k, x] : c.dict()->entries) {
            auto r = eq(k, item);
            if (!r) return r;
            if (*r) return true;
        }
        return false;
    }
    if (c.kind == VK::none || c.kind == VK::boolean || c.kind == VK::integer || c.kind == VK::real || c.kind == VK::ns ||
        c.kind == VK::macro || c.kind == VK::callable)
        return err("type", std::format("argument of type '{}' is not a container or iterable", type_name(c)));
    if (c.kind == VK::iter) {
        IterData* it = c.iter();
        while (it->pos < it->items.size()) {
            auto r = eq(it->items[it->pos++], item);
            if (!r) return r;
            if (*r) return true;
        }
        if (it->error) {
            Error e = *it->error;
            it->error.reset();
            return std::unexpected(std::move(e));
        }
        return false;
    }
    auto items = iterate(c);
    if (!items) return std::unexpected(items.error());
    for (const Value& x : *items) {
        auto r = eq(x, item);
        if (!r) return r;
        if (*r) return true;
    }
    return false;
}

// ------------------------------------------------------------------------------------------------ operators

R<int> Interp::compare(const Value& a, const Value& b, std::string_view op) {
    if (a.kind == VK::undefined) return undefined_error(a);
    if (b.kind == VK::undefined) return undefined_error(b);
    if (a.is_num() && b.is_num()) {
        if (a.kind != VK::real && b.kind != VK::real) {
            std::int64_t x = a.as_int(), y = b.as_int();
            return x < y ? -1 : x > y ? 1 : 0;
        }
        double x = a.as_double(), y = b.as_double();
        if (std::isnan(x) || std::isnan(y)) return 2;   // unordered: every ordering comparison is false
        return x < y ? -1 : x > y ? 1 : 0;
    }
    bool as = a.kind == VK::string || a.kind == VK::markup;
    bool bs = b.kind == VK::string || b.kind == VK::markup;
    if (as && bs) {
        int c = a.sv().compare(b.sv());
        return c < 0 ? -1 : c > 0 ? 1 : 0;
    }
    if ((a.kind == VK::list && b.kind == VK::list) || (a.kind == VK::tuple && b.kind == VK::tuple)) {
        const List& x = a.items();
        const List& y = b.items();
        for (std::size_t k = 0; k < x.size() && k < y.size(); ++k) {
            auto e = eq(x[k], y[k]);
            if (!e) return std::unexpected(e.error());
            if (!*e) return compare(x[k], y[k], op);
        }
        return x.size() < y.size() ? -1 : x.size() > y.size() ? 1 : 0;
    }
    return err("type", std::format("'{}' not supported between instances of '{}' and '{}'", op, type_name(a), type_name(b)));
}

R<Value> Interp::binop(std::string_view op, const Value& a, const Value& b, bool bounded_check) {
    // template.py Bounded.call_binop checks first (they see Undefined as an ordinary object)
    if (opt.bounded && bounded_check) {
        if (op == "*") {
            for (auto [seq, n] : {std::pair<const Value*, const Value*>{&a, &b}, {&b, &a}}) {
                std::size_t sz = bounded_size(*seq);
                if (sz && n->is_int()) {
                    std::int64_t times = std::max<std::int64_t>(n->as_int(), 0);
                    if (static_cast<double>(sz) * static_cast<double>(times) > static_cast<double>(opt.limits.big_number))
                        return err("security", "the template repeats a value too many times");
                }
            }
            if (a.is_int() && b.is_int() && bit_length(a.as_int()) + bit_length(b.as_int()) > 512)
                return err("security", "a number in the template is too large");
        } else if (op == "**") {
            if (a.is_num() && b.is_num()) {
                double r = std::fabs(b.as_double());
                bool big = r > 64;
                if (!big && a.is_int()) big = static_cast<double>(bit_length(a.as_int())) * std::max(r, 1.0) > 512;
                if (big) return err("security", "a number in the template is too large");
            }
        } else if (op == "%") {
            if (a.kind == VK::string) {
                const std::string& s = a.sv();
                int run = 0;
                bool bad = s.find('*') != std::string::npos;
                for (char c : s) {
                    run = (c >= '0' && c <= '9') ? run + 1 : 0;
                    bad = bad || run >= 6;
                }
                if (bad) return err("security", "a format width in the template is too large");
            }
        } else if (op == "+") {
            if (bounded_size(a) + bounded_size(b) > opt.limits.max_output_chars)
                return err("security", "the template builds a value that is too long");
        }
    }
    if (a.kind == VK::undefined) return undefined_error(a);
    if (b.kind == VK::undefined) return undefined_error(b);
    if (a.kind == VK::markup || b.kind == VK::markup)
        return err("unsupported", "arithmetic on Markup strings (escape/safe filters) is not supported");
    auto unsupported_operands = [&]() {
        return err("type", std::format("unsupported operand type(s) for {}: '{}' and '{}'", op, type_name(a), type_name(b)));
    };
    bool fl = a.kind == VK::real || b.kind == VK::real;
    if (op == "+") {
        if (a.is_num() && b.is_num()) {
            if (fl) return Value::real(a.as_double() + b.as_double());
            std::int64_t r = 0;
            if (__builtin_add_overflow(a.as_int(), b.as_int(), &r)) return overflow();
            return Value::integer(r);
        }
        if (a.kind == VK::string && b.kind == VK::string) {
            if (auto st = check_string(a.sv().size() + b.sv().size()); !st) return std::unexpected(st.error());
            return Value::str(a.sv() + b.sv());
        }
        if ((a.kind == VK::list && b.kind == VK::list) || (a.kind == VK::tuple && b.kind == VK::tuple)) {
            List out = a.items();
            out.insert(out.end(), b.items().begin(), b.items().end());
            if (auto st = charge(out.size() * sizeof(Value)); !st) return std::unexpected(st.error());
            return a.kind == VK::list ? Value::list(std::move(out)) : Value::tuple(std::move(out));
        }
        if (a.kind == VK::string || a.kind == VK::list || a.kind == VK::tuple)
            return err("type", std::format("can only concatenate {} (not \"{}\") to {}", type_name(a), type_name(b), type_name(a)));
        return unsupported_operands();
    }
    if (op == "-") {
        if (!(a.is_num() && b.is_num())) return unsupported_operands();
        if (fl) return Value::real(a.as_double() - b.as_double());
        std::int64_t r = 0;
        if (__builtin_sub_overflow(a.as_int(), b.as_int(), &r)) return overflow();
        return Value::integer(r);
    }
    if (op == "*") {
        if (a.is_num() && b.is_num()) {
            if (fl) return Value::real(a.as_double() * b.as_double());
            std::int64_t r = 0;
            if (__builtin_mul_overflow(a.as_int(), b.as_int(), &r)) return overflow();
            return Value::integer(r);
        }
        const Value* seq = nullptr;
        const Value* n = nullptr;
        if ((a.kind == VK::string || a.is_seq()) && b.is_num()) {
            seq = &a;
            n = &b;
        } else if ((b.kind == VK::string || b.is_seq()) && a.is_num()) {
            seq = &b;
            n = &a;
        }
        if (!seq) return unsupported_operands();
        if (n->kind == VK::real) return err("type", std::format("can't multiply sequence by non-int of type 'float'"));
        std::int64_t times = std::max<std::int64_t>(n->as_int(), 0);
        if (seq->kind == VK::string) {
            std::size_t total = seq->sv().size() * static_cast<std::size_t>(times);
            if (times > 0 && total / static_cast<std::size_t>(times) != seq->sv().size()) return err("limit", "Template error: it needs too much memory.");
            if (auto st = check_string(total); !st) return std::unexpected(st.error());
            std::string out;
            out.reserve(total);
            for (std::int64_t k = 0; k < times; ++k) out += seq->sv();
            return Value::str(std::move(out));
        }
        std::size_t total = seq->items().size() * static_cast<std::size_t>(times);
        if (total > kMaxStringBytes) return err("limit", "Template error: it needs too much memory.");
        if (auto st = charge(total * sizeof(Value)); !st) return std::unexpected(st.error());
        List out;
        out.reserve(total);
        for (std::int64_t k = 0; k < times; ++k) out.insert(out.end(), seq->items().begin(), seq->items().end());
        return seq->kind == VK::list ? Value::list(std::move(out)) : Value::tuple(std::move(out));
    }
    if (op == "/") {
        if (!(a.is_num() && b.is_num())) return unsupported_operands();
        if (b.as_double() == 0.0) return err("zero_division", "division by zero");
        if (!fl) {
            // true division of two ints: exact when both fit in a double's mantissa
            return Value::real(static_cast<double>(a.as_int()) / static_cast<double>(b.as_int()));
        }
        return Value::real(a.as_double() / b.as_double());
    }
    if (op == "//" || op == "%") {
        if (op == "%" && a.kind == VK::string) {
            auto s = percent_format(a.sv(), b);
            if (!s) return std::unexpected(s.error());
            if (auto st = check_string(s->size()); !st) return std::unexpected(st.error());
            return Value::str(std::move(*s));
        }
        if (!(a.is_num() && b.is_num())) return unsupported_operands();
        if (fl) {
            if (b.as_double() == 0.0)
                return err("zero_division", op == "//" ? "float floor division by zero" : "float modulo by zero");
            auto [q, m] = float_divmod(a.as_double(), b.as_double());
            return Value::real(op == "//" ? q : m);
        }
        std::int64_t x = a.as_int(), y = b.as_int();
        if (y == 0) return err("zero_division", op == "//" ? "integer division or modulo by zero" : "integer modulo by zero");
        if (x == INT64_MIN && y == -1) {
            if (op == "%") return Value::integer(0);
            return overflow();
        }
        std::int64_t q = x / y, m = x % y;
        if (m != 0 && ((m < 0) != (y < 0))) {
            m += y;
            q -= 1;
        }
        return Value::integer(op == "//" ? q : m);
    }
    if (op == "**") {
        if (!(a.is_num() && b.is_num())) return unsupported_operands();
        if (!fl && b.as_int() >= 0) {
            std::int64_t base = a.as_int(), e = b.as_int(), r = 1;
            for (std::int64_t k = 0; k < e; ++k) {
                if (__builtin_mul_overflow(r, base, &r)) return overflow();
            }
            return Value::integer(r);
        }
        double x = a.as_double(), y = b.as_double();
        if (x == 0.0 && y < 0) return err("zero_division", "zero to a negative power");
        if (x < 0 && y != std::trunc(y)) return err("unsupported", "complex numbers are not supported");
        return Value::real(std::pow(x, y));
    }
    return err("unsupported", std::format("operator {} is not supported", op));
}

// ------------------------------------------------------------------------------------------------ access

R<Value> Interp::getattr(const Value& obj, std::string_view attr) {
    if (obj.kind == VK::undefined) return undefined_error(obj);
    bool dunder = attr.size() > 4 && attr.starts_with("__") && attr.ends_with("__");
    if (dunder) {
        // every Python object has dunder attributes; the sandbox refuses all of them
        return Value::undefined(std::string(attr), std::format("access to attribute '{}' of '{}' object is unsafe.", attr, type_name(obj)),
                                object_type_repr(obj), true, true);
    }
    auto m = method_of(obj, attr);
    if (!m) return std::unexpected(m.error());
    if (*m) return std::move(**m);
    switch (obj.kind) {
        case VK::dict:
            if (const Value* v = obj.dict()->find_str(attr)) return *v;
            break;
        case VK::ns:
            if (Value* v = obj.ns()->find(attr)) {
                if (attr.starts_with("_"))   // sandbox is_safe_attribute: private attributes are unsafe
                    return Value::undefined(std::string(attr), std::format("access to attribute '{}' of '{}' object is unsafe.", attr, type_name(obj)),
                                            object_type_repr(obj), true, true);
                return *v;
            }
            break;
        case VK::loop: return loop_attr(*obj.loop(), attr, obj);
        default: break;
    }
    return Value::undefined(std::string(attr), {}, object_type_repr(obj), true);
}

R<Value> Interp::getitem(const Value& obj, const Value& key) {
    if (obj.kind == VK::undefined) return undefined_error(obj);
    auto by_attr = [&]() -> R<Value> {
        if (key.kind == VK::string) {
            std::string_view attr = key.sv();
            bool dunder = attr.size() > 4 && attr.starts_with("__") && attr.ends_with("__");
            if (dunder)
                return Value::undefined(std::string(attr), std::format("access to attribute '{}' of '{}' object is unsafe.", attr, type_name(obj)),
                                        object_type_repr(obj), true, true);
            auto m = method_of(obj, attr);
            if (!m) return std::unexpected(m.error());
            if (*m) return std::move(**m);
            if (obj.kind == VK::ns) {
                if (Value* v = obj.ns()->find(attr)) {
                    if (attr.starts_with("_"))
                        return Value::undefined(std::string(attr), std::format("access to attribute '{}' of '{}' object is unsafe.", attr, type_name(obj)),
                                                object_type_repr(obj), true, true);
                    return *v;
                }
            }
            if (obj.kind == VK::loop) return loop_attr(*obj.loop(), attr, obj);
            return Value::undefined(std::string(attr), {}, object_type_repr(obj), true);
        }
        auto r = repr(key);
        return Value::undefined(r ? *r : std::string("?"), {}, object_type_repr(obj), true, false, false);
    };
    switch (obj.kind) {
        case VK::dict: {
            if (key.kind == VK::list || key.kind == VK::dict || key.kind == VK::ns) return by_attr();
            if (key.kind == VK::string) {
                if (const Value* v = obj.dict()->find_str(key.sv())) return *v;
                return by_attr();
            }
            for (const auto& [k, v] : obj.dict()->entries) {
                auto e = eq(k, key);
                if (!e) return std::unexpected(e.error());
                if (*e) return v;
            }
            return by_attr();
        }
        case VK::list: case VK::tuple: case VK::string: case VK::range: {
            if (!key.is_int()) return by_attr();
            std::int64_t n = 0;
            if (obj.kind == VK::string) {
                std::u32string cps = decode(obj.sv());
                n = static_cast<std::int64_t>(cps.size());
                std::int64_t i = key.as_int();
                if (i < 0) i += n;
                if (i < 0 || i >= n) return by_attr();
                std::string one;
                append_cp(one, cps[static_cast<std::size_t>(i)]);
                return Value::str(std::move(one));
            }
            List tmp;
            const List* items = &obj.items();
            if (obj.kind == VK::range) {
                auto l = iterate(obj);
                if (!l) return std::unexpected(l.error());
                tmp = std::move(*l);
                items = &tmp;
            }
            n = static_cast<std::int64_t>(items->size());
            std::int64_t i = key.as_int();
            if (i < 0) i += n;
            if (i < 0 || i >= n) return by_attr();
            return (*items)[static_cast<std::size_t>(i)];
        }
        default:
            return by_attr();
    }
}

R<Value> Interp::slice(const Value& obj, const Value& start, const Value& stop, const Value& step) {
    if (obj.kind == VK::undefined) return undefined_error(obj);
    auto idx_ok = [](const Value& v) { return v.kind == VK::none || v.is_int(); };
    if (!(obj.kind == VK::string || obj.is_seq() || obj.kind == VK::range) || !idx_ok(start) || !idx_ok(stop) || !idx_ok(step)) {
        if (obj.kind == VK::markup) return err("unsupported", "slicing a Markup string is not supported");
        return Value::undefined("slice", {}, object_type_repr(obj), true, false, false);
    }
    std::int64_t st = step.kind == VK::none ? 1 : step.as_int();
    if (st == 0) return err("value", "slice step cannot be zero");
    std::u32string cps;
    List tmp;
    std::int64_t n = 0;
    if (obj.kind == VK::string) {
        cps = decode(obj.sv());
        n = static_cast<std::int64_t>(cps.size());
    } else if (obj.kind == VK::range) {
        auto l = iterate(obj);
        if (!l) return std::unexpected(l.error());
        tmp = std::move(*l);
        n = static_cast<std::int64_t>(tmp.size());
    } else {
        n = static_cast<std::int64_t>(obj.items().size());
    }
    // PySlice_AdjustIndices
    auto adjust = [&](const Value& v, std::int64_t dflt_pos, std::int64_t dflt_neg) -> std::int64_t {
        if (v.kind == VK::none) return st > 0 ? dflt_pos : dflt_neg;
        std::int64_t x = v.as_int();
        if (x < 0) {
            x += n;
            if (x < 0) x = st < 0 ? -1 : 0;
        } else if (x >= n) {
            x = st < 0 ? n - 1 : n;
        }
        return x;
    };
    std::int64_t lo = adjust(start, 0, n - 1);
    std::int64_t hi = adjust(stop, n, -1);
    std::vector<std::size_t> picks;
    if (st > 0) {
        for (std::int64_t k = lo; k < hi; k += st) picks.push_back(static_cast<std::size_t>(k));
    } else {
        for (std::int64_t k = lo; k > hi; k += st) picks.push_back(static_cast<std::size_t>(k));
    }
    if (obj.kind == VK::string) {
        std::u32string out;
        for (auto k : picks) out.push_back(cps[k]);
        return Value::str(encode(out));
    }
    const List& src = obj.kind == VK::range ? tmp : obj.items();
    List out;
    for (auto k : picks) out.push_back(src[k]);
    if (obj.kind == VK::range) return Value::list(std::move(out));   // a range slice prints as a list of its items here
    return obj.kind == VK::tuple ? Value::tuple(std::move(out)) : Value::list(std::move(out));
}

R<Value> Interp::loop_attr(const LoopData& l, std::string_view attr, const Value& self) {
    std::int64_t len = static_cast<std::int64_t>(l.items.size());
    std::int64_t i0 = static_cast<std::int64_t>(l.index0);
    if (attr == "index") return Value::integer(i0 + 1);
    if (attr == "index0") return Value::integer(i0);
    if (attr == "revindex") return Value::integer(len - i0);
    if (attr == "revindex0") return Value::integer(len - i0 - 1);
    if (attr == "first") return Value::boolean(i0 == 0);
    if (attr == "last") return Value::boolean(i0 + 1 == len);
    if (attr == "length") return Value::integer(len);
    if (attr == "depth") return Value::integer(static_cast<std::int64_t>(l.depth0) + 1);
    if (attr == "depth0") return Value::integer(static_cast<std::int64_t>(l.depth0));
    if (attr == "previtem") {
        if (i0 == 0) return Value::undefined("previtem", "there is no previous item");
        return l.items[l.index0 - 1];
    }
    if (attr == "nextitem") {
        if (i0 + 1 >= len) return Value::undefined("nextitem", "there is no next item");
        return l.items[l.index0 + 1];
    }
    if (attr == "cycle" || attr == "changed") {
        auto c = std::make_shared<CallableData>();
        c->name = std::string("loop.") + std::string(attr);
        c->self = self;
        Value v;
        v.kind = VK::callable;
        v.p = std::move(c);
        return v;
    }
    return Value::undefined(std::string(attr), {}, "jinja2.runtime.LoopContext object", true);
}

// ------------------------------------------------------------------------------------------------ calls

R<Value> Interp::call(const Value& fn, Args args) {
    if (opt.bounded) {
        if (auto st = too_big_args(args); !st) return std::unexpected(st.error());
    }
    switch (fn.kind) {
        case VK::undefined: return undefined_error(fn);
        case VK::macro: return call_macro(*fn.macro(), std::move(args));
        case VK::callable: return call_builtin(*fn.fn(), std::move(args));
        case VK::joiner: {
            CallableData c;
            c.name = "joiner";
            c.self = fn;
            return call_builtin(c, std::move(args));
        }
        case VK::loop: {
            LoopData* l = fn.loop();
            if (!l->stmt) return err("type", "The loop must have the 'recursive' marker to be called recursively.");
            if (args.pos.size() != 1 || !args.kw.empty()) return err("type", "loop() takes exactly one argument");
            std::string out;
            auto r = exec_for(*l->stmt, l->frame, out, args.pos[0], l->depth0 + 1);
            if (!r) return std::unexpected(r.error());
            return Value::str(std::move(out));
        }
        default: return err("type", std::format("'{}' object is not callable", type_name(fn)));
    }
}

R<Value> Interp::call_macro(const MacroData& m, Args args) {
    if (depth > kMaxEvalDepth / 2) return err("recursion", "Template error: nested too deeply.");
    if (macro_depth_ >= opt.limits.max_call_depth) return err("recursion", "Template error: nested too deeply.");
    struct MacroDepth {
        std::size_t& d;
        explicit MacroDepth(std::size_t& x) : d(x) { ++d; }
        ~MacroDepth() { --d; }
        MacroDepth(const MacroDepth&) = delete;
        MacroDepth& operator=(const MacroDepth&) = delete;
    } guard(macro_depth_);
    const auto& names = m.sig->args;
    std::size_t argc = names.size();
    auto frame = std::make_shared<Frame>();
    frame->parent = m.closure;
    std::vector<std::optional<Value>> bound(argc);
    for (std::size_t k = 0; k < argc && k < args.pos.size(); ++k) bound[k] = args.pos[k];
    bool found_caller = false;
    if (args.pos.size() < argc) {
        for (std::size_t k = args.pos.size(); k < argc; ++k) {
            auto it = std::find_if(args.kw.begin(), args.kw.end(), [&](const auto& kv) { return kv.first == names[k]; });
            if (it != args.kw.end()) {
                bound[k] = std::move(it->second);
                args.kw.erase(it);
            }
            if (names[k] == "caller") found_caller = true;
        }
    } else {
        found_caller = m.explicit_caller;
    }
    std::optional<Value> caller;
    if (m.caller && !found_caller) {
        auto it = std::find_if(args.kw.begin(), args.kw.end(), [](const auto& kv) { return kv.first == "caller"; });
        if (it != args.kw.end()) {
            caller = std::move(it->second);
            args.kw.erase(it);
        } else {
            caller = Value::undefined("caller", "No caller defined");
        }
    }
    Value kwargs_v;
    if (m.catch_kwargs) {
        auto d = make_dict_data();
        for (auto& [k, v] : args.kw) dict_put(*d, Value::str(k), v);
        kwargs_v = Value::dict_of(std::move(d));
    } else if (!args.kw.empty()) {
        for (auto& [k, v] : args.kw) {
            if (k == "caller")
                return err("type", std::format("macro '{}' was invoked with two values for the special caller argument. This is most likely a bug.", m.name));
        }
        return err("type", std::format("macro '{}' takes no keyword argument '{}'", m.name, args.kw.front().first));
    }
    Value varargs_v;
    if (m.catch_varargs) {
        List rest;
        for (std::size_t k = argc; k < args.pos.size(); ++k) rest.push_back(args.pos[k]);
        varargs_v = Value::tuple(std::move(rest));
    } else if (args.pos.size() > argc) {
        return err("type", std::format("macro '{}' takes not more than {} argument(s)", m.name, argc));
    }
    // bind in order; missing arguments take their default (evaluated in the macro frame) or an undefined value
    std::size_t first_default = argc - m.sig->defaults.size();
    for (std::size_t k = 0; k < argc; ++k) {
        if (bound[k]) {
            frame->set(names[k], std::move(*bound[k]));
        } else if (k >= first_default) {
            auto v = eval(*m.sig->defaults[k - first_default], frame);
            if (!v) return v;
            frame->set(names[k], std::move(*v));
        } else {
            frame->set(names[k], Value::undefined(names[k], std::format("parameter '{}' was not provided", names[k])));
        }
    }
    if (caller) frame->set("caller", std::move(*caller));
    if (m.catch_kwargs) frame->set("kwargs", std::move(kwargs_v));
    if (m.catch_varargs) frame->set("varargs", std::move(varargs_v));
    std::string out;
    auto r = exec(*m.body, frame, out);
    if (!r) return std::unexpected(r.error());
    return Value::str(std::move(out));
}

R<Args> Interp::eval_args(const Expr& e, const FrameP& f) {
    Args a;
    for (const auto& x : e.items) {
        auto v = eval(*x, f);
        if (!v) return std::unexpected(v.error());
        a.pos.push_back(std::move(*v));
    }
    for (const auto& k : e.kwargs) {
        auto v = eval(*k.value, f);
        if (!v) return std::unexpected(v.error());
        bool dup = false;
        for (auto& [n, old] : a.kw) {
            if (n == k.name) {
                old = *v;
                dup = true;
            }
        }
        if (!dup) a.kw.emplace_back(k.name, std::move(*v));
    }
    if (e.dyn_args) {
        auto v = eval(*e.dyn_args, f);
        if (!v) return std::unexpected(v.error());
        auto items = iterate(*v);
        if (!items) return std::unexpected(items.error());
        for (auto& x : *items) a.pos.push_back(std::move(x));
    }
    if (e.dyn_kwargs) {
        auto v = eval(*e.dyn_kwargs, f);
        if (!v) return std::unexpected(v.error());
        if (v->kind != VK::dict) return err("type", std::format("argument after ** must be a mapping, not {}", type_name(*v)));
        for (const auto& [k, x] : v->dict()->entries) {
            if (k.kind != VK::string) return err("type", "keywords must be strings");
            for (auto& [n, old] : a.kw) {
                if (n == k.sv()) return err("type", std::format("got multiple values for keyword argument '{}'", n));
            }
            a.kw.emplace_back(k.sv(), x);
        }
    }
    return a;
}

R<Value> Interp::eval_call(const Expr& e, const FrameP& f) {
    auto fn = eval(*e.a, f);
    if (!fn) return fn;
    auto args = eval_args(e, f);
    if (!args) return std::unexpected(args.error());
    return call(*fn, std::move(*args));
}

R<Value> Interp::apply_filter_chain(const Expr& chain, Value input, const FrameP& f) {
    // chain: filter nodes nested through `a`, innermost a == nullptr
    if (chain.kind != EK::filter) return err("syntax", "filter expected");
    Value inner = std::move(input);
    if (chain.a) {
        auto v = apply_filter_chain(*chain.a, std::move(inner), f);
        if (!v) return v;
        inner = std::move(*v);
    }
    auto args = eval_args(chain, f);
    if (!args) return std::unexpected(args.error());
    return call_filter(chain.name, inner, std::move(*args));
}

R<Value> Interp::lookup(std::string_view name, const FrameP& f) {
    for (Frame* fr = f.get(); fr; fr = fr->parent.get()) {
        if (Value* v = fr->find_local(name)) return *v;
    }
    if (const Value* v = context_->find_str(name)) return *v;
    static constexpr std::string_view globals[] = {"range", "dict", "namespace", "cycler", "joiner", "lipsum",
                                                   "raise_exception", "strftime_now", "self"};
    for (auto g : globals) {
        if (g == name) {
            auto c = std::make_shared<CallableData>();
            c->name = std::string(name);
            Value v;
            v.kind = VK::callable;
            v.p = std::move(c);
            return v;
        }
    }
    return Value::undefined(std::string(name));
}

// ------------------------------------------------------------------------------------------------ expressions

R<Value> Interp::eval(const Expr& e, const FrameP& f) {
    DepthGuard g(depth);
    if (depth > kMaxEvalDepth) return err("recursion", "Template error: nested too deeply.");
    if (auto st = tick(); !st) return std::unexpected(st.error());
    switch (e.kind) {
        case EK::constant: return e.constant;
        case EK::name: return lookup(e.name, f);
        case EK::nsref: return err("syntax", "namespace reference outside an assignment");
        case EK::tuple: case EK::list: {
            List items;
            items.reserve(e.items.size());
            for (const auto& x : e.items) {
                auto v = eval(*x, f);
                if (!v) return v;
                items.push_back(std::move(*v));
            }
            return e.kind == EK::tuple ? Value::tuple(std::move(items)) : Value::list(std::move(items));
        }
        case EK::dict: {
            auto d = make_dict_data();
            for (std::size_t k = 0; k + 1 < e.items.size(); k += 2) {
                auto key = eval(*e.items[k], f);
                if (!key) return key;
                auto val = eval(*e.items[k + 1], f);
                if (!val) return val;
                if (key->kind == VK::list || key->kind == VK::dict || key->kind == VK::ns)
                    return err("type", std::format("unhashable type: '{}'", type_name(*key)));
                if (key->kind != VK::string) {
                    bool replaced = false;
                    for (auto& [k2, v2] : d->entries) {
                        auto same = eq(k2, *key);
                        if (!same) return std::unexpected(same.error());
                        if (*same) {
                            v2 = *val;
                            replaced = true;
                            break;
                        }
                    }
                    if (replaced) continue;
                }
                dict_put(*d, std::move(*key), std::move(*val));
            }
            return Value::dict_of(std::move(d));
        }
        case EK::getattr: {
            auto obj = eval(*e.a, f);
            if (!obj) return obj;
            return getattr(*obj, e.name);
        }
        case EK::getitem: {
            auto obj = eval(*e.a, f);
            if (!obj) return obj;
            if (e.b->kind == EK::slice) {
                Value parts[3] = {Value::none(), Value::none(), Value::none()};
                const Expr* exprs[3] = {e.b->slice_start.get(), e.b->slice_stop.get(), e.b->slice_step.get()};
                for (int k = 0; k < 3; ++k) {
                    if (exprs[k]) {
                        auto v = eval(*exprs[k], f);
                        if (!v) return v;
                        parts[k] = std::move(*v);
                    }
                }
                return slice(*obj, parts[0], parts[1], parts[2]);
            }
            auto key = eval(*e.b, f);
            if (!key) return key;
            return getitem(*obj, *key);
        }
        case EK::slice: return err("syntax", "slice outside a subscript");
        case EK::call: return eval_call(e, f);
        case EK::filter: {
            if (!e.a) return err("syntax", "filter without a value");
            auto v = eval(*e.a, f);
            if (!v) return v;
            auto args = eval_args(e, f);
            if (!args) return std::unexpected(args.error());
            return call_filter(e.name, *v, std::move(*args));
        }
        case EK::test: {
            auto v = eval(*e.a, f);
            if (!v) return v;
            auto args = eval_args(e, f);
            if (!args) return std::unexpected(args.error());
            auto r = call_test(e.name, *v, std::move(*args));
            if (!r) return std::unexpected(r.error());
            return Value::boolean(*r);
        }
        case EK::unary_not: {
            auto v = eval(*e.a, f);
            if (!v) return v;
            return Value::boolean(!truthy(*v));
        }
        case EK::neg: case EK::pos: {
            auto v = eval(*e.a, f);
            if (!v) return v;
            if (v->kind == VK::undefined) return undefined_error(*v);
            if (v->kind == VK::real) return Value::real(e.kind == EK::neg ? -v->d : v->d);
            if (v->is_int()) {
                if (e.kind == EK::pos) return Value::integer(v->as_int());
                if (v->as_int() == INT64_MIN) return overflow();
                return Value::integer(-v->as_int());
            }
            return err("type", std::format("bad operand type for unary {}: '{}'", e.kind == EK::neg ? "-" : "+", type_name(*v)));
        }
        case EK::binop: {
            auto a = eval(*e.a, f);
            if (!a) return a;
            auto b = eval(*e.b, f);
            if (!b) return b;
            return binop(e.name, *a, *b);
        }
        case EK::concat: {
            std::string out;
            for (const auto& x : e.items) {
                auto v = eval(*x, f);
                if (!v) return v;
                auto s = to_str(*v);
                if (!s) return std::unexpected(s.error());
                out += *s;
                if (auto st = check_string(out.size()); !st) return std::unexpected(st.error());
            }
            return Value::str(std::move(out));
        }
        case EK::and_: {
            auto a = eval(*e.a, f);
            if (!a) return a;
            if (!truthy(*a)) return a;
            return eval(*e.b, f);
        }
        case EK::or_: {
            auto a = eval(*e.a, f);
            if (!a) return a;
            if (truthy(*a)) return a;
            return eval(*e.b, f);
        }
        case EK::condexpr: {
            auto t = eval(*e.a, f);
            if (!t) return t;
            if (truthy(*t)) return eval(*e.b, f);
            if (e.c) return eval(*e.c, f);
            return Value::undefined("", std::format("the inline if-expression on line {} evaluated to false and no else section was defined.", e.line));
        }
        case EK::compare: {
            auto left = eval(*e.a, f);
            if (!left) return left;
            Value cur = std::move(*left);
            for (std::size_t k = 0; k < e.ops.size(); ++k) {
                auto right = eval(*e.items[k], f);
                if (!right) return right;
                const std::string& op = e.ops[k];
                bool ok = false;
                if (op == "==" || op == "!=") {
                    auto r = eq(cur, *right);
                    if (!r) return std::unexpected(r.error());
                    ok = op == "==" ? *r : !*r;
                } else if (op == "in" || op == "notin") {
                    auto r = contains(*right, cur);
                    if (!r) return std::unexpected(r.error());
                    ok = op == "in" ? *r : !*r;
                } else {
                    auto r = compare(cur, *right, op);
                    if (!r) return std::unexpected(r.error());
                    int c = *r;
                    if (c == 2) ok = false;
                    else if (op == "<") ok = c < 0;
                    else if (op == "<=") ok = c <= 0;
                    else if (op == ">") ok = c > 0;
                    else ok = c >= 0;
                }
                if (!ok) return Value::boolean(false);
                cur = std::move(*right);
            }
            return Value::boolean(true);
        }
    }
    return err("unsupported", "expression kind");
}

// ------------------------------------------------------------------------------------------------ statements

St Interp::assign(const Expr& target, const Value& v, const FrameP& f) {
    // a value nested this deep can only come from a loop wrapping its own result; freeing it would recurse as deep
    if (v.nest > kMaxValueNesting) return err("limit", "Template error: nested too deeply.");
    if (target.kind == EK::name) {
        f->set(target.name, v);
        return {};
    }
    if (target.kind == EK::nsref) {
        auto ns = lookup(target.name2, f);
        if (!ns) return std::unexpected(ns.error());
        if (ns->kind != VK::ns) return err("runtime", "cannot assign attribute on non-namespace object");
        if (opt.namespace_refuses_underscore && target.name.starts_with("_"))
            return err("security", std::format("Chat templates cannot store underscore-prefixed attributes on a namespace, but got {}. Please rename the attribute.",
                                               py_str_repr(target.name)));
        NamespaceData* d = ns->ns();
        if (Value* x = d->find(target.name)) *x = v;
        else d->attrs.emplace_back(target.name, v);
        return {};
    }
    if (target.kind == EK::tuple) {
        auto items = iterate(v);
        if (!items) return std::unexpected(items.error());
        std::size_t want = target.items.size();
        if (items->size() > want) return err("value", std::format("too many values to unpack (expected {})", want));
        if (items->size() < want)
            return err("value", std::format("not enough values to unpack (expected {}, got {})", want, items->size()));
        for (std::size_t k = 0; k < want; ++k) {
            if (auto st = assign(*target.items[k], (*items)[k], f); !st) return st;
        }
        return {};
    }
    return err("syntax", "can't assign to this target");
}

R<Flow> Interp::exec(const Body& body, const FrameP& f, std::string& out) {
    for (const auto& s : body) {
        auto r = exec_stmt(*s, f, out);
        if (!r) return r;
        if (*r != Flow::normal) return r;
    }
    return Flow::normal;
}

R<Flow> Interp::exec_for(const Stmt& s, const FrameP& f, std::string& out, const Value& iterable, std::size_t depth0) {
    auto items = iterate(iterable);
    if (!items) return std::unexpected(items.error());
    if (s.test) {
        List kept;
        for (auto& x : *items) {
            if (auto st = tick(); !st) return std::unexpected(st.error());
            auto fr = std::make_shared<Frame>();
            fr->parent = f;
            if (auto st = assign(*s.target, x, fr); !st) return std::unexpected(st.error());
            auto t = eval(*s.test, fr);
            if (!t) return std::unexpected(t.error());
            if (truthy(*t)) kept.push_back(std::move(x));
        }
        *items = std::move(kept);
    }
    if (items->empty()) {
        if (!s.else_body.empty()) {
            auto r = exec(s.else_body, f, out);
            if (!r) return r;
        }
        return Flow::normal;
    }
    auto loop = std::make_shared<LoopData>();
    track(loop);
    loop->items = std::move(*items);
    loop->depth0 = depth0;
    if (s.recursive) {
        loop->stmt = &s;
        loop->frame = f;
    }
    Value loop_v;
    loop_v.kind = VK::loop;
    loop_v.p = loop;
    for (std::size_t k = 0; k < loop->items.size(); ++k) {
        if (auto st = tick(); !st) return std::unexpected(st.error());
        loop->index0 = k;
        auto fr = std::make_shared<Frame>();
        fr->parent = f;
        if (auto st = assign(*s.target, loop->items[k], fr); !st) return std::unexpected(st.error());
        fr->set("loop", loop_v);
        auto r = exec(s.body, fr, out);
        if (!r) return r;
        if (*r == Flow::break_) break;
    }
    return Flow::normal;
}

R<Flow> Interp::exec_stmt(const Stmt& s, const FrameP& f, std::string& out) {
    DepthGuard g(depth);
    if (depth > kMaxEvalDepth) return err("recursion", "Template error: nested too deeply.");
    if (auto st = tick(); !st) return std::unexpected(st.error());
    bool top = &out == top_out_;
    switch (s.kind) {
        case SK::output: {
            for (const auto& e : s.exprs) {
                if (e->kind == EK::constant && e->name == "data") {
                    if (auto st = emit(out, e->constant.sv(), top); !st) return std::unexpected(st.error());
                    continue;
                }
                auto v = eval(*e, f);
                if (!v) return std::unexpected(v.error());
                auto text = to_str(*v);
                if (!text) return std::unexpected(text.error());
                if (auto st = emit(out, *text, top); !st) return std::unexpected(st.error());
            }
            return Flow::normal;
        }
        case SK::data:
            if (auto st = emit(out, s.data, top); !st) return std::unexpected(st.error());
            return Flow::normal;
        case SK::if_: {
            auto t = eval(*s.expr, f);
            if (!t) return std::unexpected(t.error());
            if (truthy(*t)) return exec(s.body, f, out);
            for (const auto& [test, body] : s.elifs) {
                auto t2 = eval(*test, f);
                if (!t2) return std::unexpected(t2.error());
                if (truthy(*t2)) return exec(body, f, out);
            }
            return exec(s.else_body, f, out);
        }
        case SK::for_: {
            auto it = eval(*s.expr, f);
            if (!it) return std::unexpected(it.error());
            return exec_for(s, f, out, *it, 0);
        }
        case SK::set: {
            auto v = eval(*s.expr, f);
            if (!v) return std::unexpected(v.error());
            if (auto st = assign(*s.target, *v, f); !st) return std::unexpected(st.error());
            return Flow::normal;
        }
        case SK::set_block: {
            auto fr = std::make_shared<Frame>();
            fr->parent = f;
            std::string buf;
            auto r = exec(s.body, fr, buf);
            if (!r) return r;
            Value v = Value::str(std::move(buf));
            if (s.filter) {
                auto fv = apply_filter_chain(*s.filter, std::move(v), f);
                if (!fv) return std::unexpected(fv.error());
                v = std::move(*fv);
            }
            if (auto st = assign(*s.target, v, f); !st) return std::unexpected(st.error());
            return Flow::normal;
        }
        case SK::macro: {
            auto m = std::make_shared<MacroData>();
            track(m);
            m->name = s.name;
            m->sig = s.sig;
            m->body = s.shared_body;
            m->closure = f;
            m->catch_kwargs = body_uses_name(*s.shared_body, "kwargs");
            m->catch_varargs = body_uses_name(*s.shared_body, "varargs");
            m->caller = body_uses_name(*s.shared_body, "caller");
            m->explicit_caller = std::find(s.sig->args.begin(), s.sig->args.end(), "caller") != s.sig->args.end();
            Value v;
            v.kind = VK::macro;
            v.p = std::move(m);
            f->set(s.name, std::move(v));
            return Flow::normal;
        }
        case SK::call_block: {
            auto m = std::make_shared<MacroData>();
            track(m);
            m->name = "caller";
            m->sig = s.sig;
            m->body = s.shared_body;
            m->closure = f;
            m->catch_kwargs = body_uses_name(*s.shared_body, "kwargs");
            m->catch_varargs = body_uses_name(*s.shared_body, "varargs");
            m->caller = body_uses_name(*s.shared_body, "caller");
            Value caller;
            caller.kind = VK::macro;
            caller.p = std::move(m);
            const Expr& c = *s.expr;
            auto fn = eval(*c.a, f);
            if (!fn) return std::unexpected(fn.error());
            auto args = eval_args(c, f);
            if (!args) return std::unexpected(args.error());
            args->kw.emplace_back("caller", std::move(caller));
            auto v = call(*fn, std::move(*args));
            if (!v) return std::unexpected(v.error());
            auto text = to_str(*v);
            if (!text) return std::unexpected(text.error());
            if (auto st = emit(out, *text, top); !st) return std::unexpected(st.error());
            return Flow::normal;
        }
        case SK::filter_block: {
            auto fr = std::make_shared<Frame>();
            fr->parent = f;
            std::string buf;
            auto r = exec(s.body, fr, buf);
            if (!r) return r;
            auto v = apply_filter_chain(*s.filter, Value::str(std::move(buf)), f);
            if (!v) return std::unexpected(v.error());
            auto text = to_str(*v);
            if (!text) return std::unexpected(text.error());
            if (auto st = emit(out, *text, top); !st) return std::unexpected(st.error());
            return Flow::normal;
        }
        case SK::scope: {
            auto fr = std::make_shared<Frame>();
            fr->parent = f;
            return exec(s.body, fr, out);
        }
        case SK::with: {
            std::vector<Value> values;
            for (const auto& e : s.exprs) {
                auto v = eval(*e, f);
                if (!v) return std::unexpected(v.error());
                values.push_back(std::move(*v));
            }
            auto fr = std::make_shared<Frame>();
            fr->parent = f;
            for (std::size_t k = 0; k < s.targets.size(); ++k) {
                if (auto st = assign(*s.targets[k], values[k], fr); !st) return std::unexpected(st.error());
            }
            return exec(s.body, fr, out);
        }
        case SK::break_: return Flow::break_;
        case SK::continue_: return Flow::continue_;
        case SK::block: {
            auto fr = std::make_shared<Frame>();
            fr->parent = root_;
            auto r = exec(s.body, fr, out);
            if (!r) return r;
            return Flow::normal;
        }
        case SK::include: {
            auto v = eval(*s.expr, f);
            if (!v) return std::unexpected(v.error());
            return err("type", "no loader for this environment specified");
        }
        case SK::unsupported:
            return err("unsupported", std::format("{} is not supported", s.data));
    }
    return Flow::normal;
}

R<std::string> Interp::run(const Template& tpl) {
    if (auto st = check_names(tpl.body); !st) return std::unexpected(st.error());
    std::string out;
    top_out_ = &out;
    auto r = exec(tpl.body, root_, out);
    if (!r) return std::unexpected(r.error());
    return out;
}

R<std::string> execute(const Template& tpl, const Json& context, const Options& options) {
    Interp in(options, context);
    return in.run(tpl);
}

}   // namespace astrala::jinja::detail

namespace astrala::jinja::detail {

// Empties every namespace, macro closure and loop frame the render made, holding them alive meanwhile: this breaks
// reference cycles (a frame holding a macro whose closure is that frame; ns.self = ns) and keeps the frees shallow
// (a chain of namespaces linked through attributes is freed link by link, not recursively).
Interp::~Interp() {
    std::vector<std::shared_ptr<NamespaceData>> nss;
    std::vector<std::shared_ptr<MacroData>> ms;
    std::vector<std::shared_ptr<LoopData>> ls;
    for (auto& w : namespaces_) {
        if (auto s = w.lock()) nss.push_back(std::move(s));
    }
    for (auto& w : macros_) {
        if (auto s = w.lock()) ms.push_back(std::move(s));
    }
    for (auto& w : loops_) {
        if (auto s = w.lock()) ls.push_back(std::move(s));
    }
    std::vector<Value> released;
    for (auto& n : nss) {
        for (auto& [k, v] : n->attrs) released.push_back(std::move(v));
        n->attrs.clear();
    }
    std::vector<FrameP> frames;
    for (auto& m : ms) frames.push_back(std::move(m->closure));
    for (auto& l : ls) {
        frames.push_back(std::move(l->frame));
        for (auto& v : l->items) released.push_back(std::move(v));
        l->items.clear();
        for (auto& v : l->last_changed) released.push_back(std::move(v));
        l->last_changed.clear();
    }
    frames.push_back(std::move(root_));
    for (auto& f : frames) {
        if (!f) continue;
        for (auto& [k, v] : f->vars) released.push_back(std::move(v));
        f->vars.clear();
    }
}

}   // namespace astrala::jinja::detail
