// astrala_jinja internals: value model, AST, lexer/parser/interpreter entry points (not a public header).
// Python reference: jinja2 3.1.6 (lexer.py, parser.py, runtime.py, sandbox.py, filters.py, tests.py) as configured by
// cpp/helpers/template.py.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"
#include "astrala/jinja/template.hpp"

namespace astrala::jinja::detail {

// ------------------------------------------------------------------------------------------------ errors
// A template error travels as a value (Error) through every evaluation function.
template <class T>
using R = Result<T>;
using St = Result<void>;

[[nodiscard]] std::unexpected<Error> err(std::string_view code, std::string message);

// ------------------------------------------------------------------------------------------------ text helpers
// Python str semantics over UTF-8 text (the source and every string value are valid UTF-8).
[[nodiscard]] std::size_t cp_count(std::string_view s) noexcept;               // len(s)
[[nodiscard]] std::u32string decode(std::string_view s);                      // code points
[[nodiscard]] std::string encode(std::u32string_view s);
void append_cp(std::string& out, char32_t c);
[[nodiscard]] bool is_ascii(std::string_view s) noexcept;
[[nodiscard]] bool py_isspace(char32_t c) noexcept;                           // str.isspace / re \s
[[nodiscard]] bool py_isprintable(char32_t c) noexcept;
[[nodiscard]] bool py_isalpha(char32_t c) noexcept;
[[nodiscard]] bool py_isdecimal(char32_t c) noexcept;
[[nodiscard]] bool py_isdigit(char32_t c) noexcept;
[[nodiscard]] bool py_isalnum(char32_t c) noexcept;
[[nodiscard]] bool py_islower_cp(char32_t c) noexcept;
[[nodiscard]] bool py_isupper_cp(char32_t c) noexcept;
[[nodiscard]] bool py_isword(char32_t c) noexcept;                            // re \w
[[nodiscard]] std::string py_upper(std::string_view s);
[[nodiscard]] std::string py_lower(std::string_view s);
[[nodiscard]] std::string py_titlecase_cp(char32_t c);                         // one code point, title case
[[nodiscard]] std::string py_str_repr(std::string_view s);                     // repr(str)

// ------------------------------------------------------------------------------------------------ values
struct Value;
using List = std::vector<Value>;

struct DictData;
struct NamespaceData;
struct MacroData;
struct LoopData;
struct CallableData;
struct IterData;
struct UndefData;

enum class VK : std::uint8_t {
    undefined, none, boolean, integer, real, string, markup,
    list, tuple, dict, range, view, iter,         // view = dict_keys / dict_values / dict_items
    ns, macro, callable, loop, cycler, joiner,
};

struct RangeData { std::int64_t start = 0, stop = 0, step = 1; };

struct ListData { List items; std::string type_name; };    // type_name: "list", "tuple", "dict_items", ...

struct Value {
    VK kind = VK::undefined;
    std::uint32_t nest = 0;   // container nesting (0: not a list, tuple or dict); bounded at assignment
    bool b = false;
    std::int64_t i = 0;
    double d = 0.0;
    // Payload of the reference kinds (one at a time).
    std::variant<std::monostate, std::shared_ptr<const std::string>, std::shared_ptr<const ListData>,
                 std::shared_ptr<const DictData>, std::shared_ptr<const RangeData>, std::shared_ptr<NamespaceData>,
                 std::shared_ptr<MacroData>, std::shared_ptr<CallableData>, std::shared_ptr<LoopData>,
                 std::shared_ptr<IterData>, std::shared_ptr<const UndefData>>
        p;

    template <class T>
    [[nodiscard]] const std::shared_ptr<T>* get() const noexcept { return std::get_if<std::shared_ptr<T>>(&p); }
    [[nodiscard]] const DictData* dict() const noexcept { auto* x = get<const DictData>(); return x ? x->get() : nullptr; }
    [[nodiscard]] const RangeData* range() const noexcept { auto* x = get<const RangeData>(); return x ? x->get() : nullptr; }
    [[nodiscard]] NamespaceData* ns() const noexcept { auto* x = get<NamespaceData>(); return x ? x->get() : nullptr; }
    [[nodiscard]] MacroData* macro() const noexcept { auto* x = get<MacroData>(); return x ? x->get() : nullptr; }
    [[nodiscard]] CallableData* fn() const noexcept { auto* x = get<CallableData>(); return x ? x->get() : nullptr; }
    [[nodiscard]] LoopData* loop() const noexcept { auto* x = get<LoopData>(); return x ? x->get() : nullptr; }
    [[nodiscard]] IterData* iter() const noexcept { auto* x = get<IterData>(); return x ? x->get() : nullptr; }
    [[nodiscard]] const UndefData* undef() const noexcept { auto* x = get<const UndefData>(); return x ? x->get() : nullptr; }
    [[nodiscard]] const ListData* listdata() const noexcept { auto* x = get<const ListData>(); return x ? x->get() : nullptr; }

    static Value none() { Value v; v.kind = VK::none; return v; }
    static Value boolean(bool x) { Value v; v.kind = VK::boolean; v.b = x; return v; }
    static Value integer(std::int64_t x) { Value v; v.kind = VK::integer; v.i = x; return v; }
    static Value real(double x) { Value v; v.kind = VK::real; v.d = x; return v; }
    static Value str(std::string x);
    static Value markup(std::string x);
    static Value list(List items);
    static Value tuple(List items);
    static Value view(List items, std::string type_name);
    static Value dict_of(std::shared_ptr<const DictData> d);
    static Value undefined(std::string name, std::string hint = {}, std::string obj_desc = {}, bool has_obj = false,
                           bool security = false, bool name_is_str = true);

    [[nodiscard]] bool is_undef() const noexcept { return kind == VK::undefined; }
    [[nodiscard]] bool is_str() const noexcept { return kind == VK::string; }
    [[nodiscard]] bool is_int() const noexcept { return kind == VK::integer || kind == VK::boolean; }   // Python int incl. bool
    [[nodiscard]] bool is_num() const noexcept { return kind == VK::integer || kind == VK::boolean || kind == VK::real; }
    [[nodiscard]] bool is_seq() const noexcept { return kind == VK::list || kind == VK::tuple; }
    [[nodiscard]] const std::string& sv() const noexcept;          // string payload ("" otherwise)
    [[nodiscard]] const List& items() const noexcept;               // list/tuple/view payload (empty otherwise)
    [[nodiscard]] std::int64_t as_int() const noexcept { return kind == VK::boolean ? (b ? 1 : 0) : i; }
    [[nodiscard]] double as_double() const noexcept;
};

struct DictData {
    std::vector<std::pair<Value, Value>> entries;    // insertion order
    std::map<std::string, std::size_t, std::less<>> str_index;     // string keys -> position
    [[nodiscard]] const Value* find_str(std::string_view k) const noexcept;
};

struct NamespaceData {
    std::vector<std::pair<std::string, Value>> attrs;
    Value* find(std::string_view k) noexcept;
};

struct UndefData {
    std::string name;          // _undefined_name
    std::string hint;          // _undefined_hint (empty = none)
    std::string obj_desc;      // object_type_repr(obj) when has_obj
    bool has_obj = false;
    bool name_is_str = true;   // name is a str (else it is the repr of a non-str key)
    bool security = false;     // raising produces SecurityError (unsafe attribute)
};

// The message UndefinedError / SecurityError would carry for this undefined value.
[[nodiscard]] std::string undefined_message(const UndefData& u);
[[nodiscard]] std::unexpected<Error> undefined_error(const Value& v);

// Generators (map/select/reverse/items...): single pass. Items are produced eagerly; an error met while producing
// is kept and raised when iteration reaches its position, as Python's lazy generator would raise it.
struct IterData {
    List items;
    std::size_t pos = 0;
    std::optional<Error> error;    // raised after items are consumed
    std::string type_name = "generator";
};

// ------------------------------------------------------------------------------------------------ JSON <-> values
[[nodiscard]] Value from_json(const Json& j);

// ------------------------------------------------------------------------------------------------ lexer
enum class TT : std::uint8_t {
    data, variable_begin, variable_end, block_begin, block_end, name, string, integer, real, op, eof,
};

struct Token {
    TT type = TT::eof;
    std::string value;          // name / string / data / operator text
    std::int64_t ival = 0;
    double dval = 0.0;
    std::size_t line = 1;
};

[[nodiscard]] R<std::vector<Token>> tokenize(std::string_view source, const Options& options);

// ------------------------------------------------------------------------------------------------ AST
struct Expr;
struct Stmt;
using ExprP = std::unique_ptr<Expr>;
using StmtP = std::unique_ptr<Stmt>;
using Body = std::vector<StmtP>;

enum class EK : std::uint8_t {
    constant, name, nsref, tuple, list, dict, getattr, getitem, slice, call, filter, test,
    unary_not, neg, pos, binop, compare, and_, or_, condexpr, concat,
};

struct Keyword { std::string name; ExprP value; };

struct Expr {
    EK kind = EK::constant;
    std::size_t line = 1;
    Value constant;                     // constant
    std::string name;                   // name / attr / filter / test name / binop operator / nsref attr
    std::string name2;                  // nsref: namespace name
    std::vector<ExprP> items;           // tuple/list elements, dict keys+values interleaved, call args, compare operands
    std::vector<std::string> ops;       // compare operators
    std::vector<Keyword> kwargs;
    ExprP a, b, c;                      // operands; getattr/getitem: a = object, b = index; condexpr: a=test b=then c=else
    ExprP dyn_args, dyn_kwargs;
    ExprP slice_start, slice_stop, slice_step;
    bool has_slice[3] = {false, false, false};
};

enum class SK : std::uint8_t {
    output, data, if_, for_, set, set_block, macro, call_block, filter_block, scope, with, break_, continue_,
    block, include, unsupported,
};

struct MacroSig {
    std::vector<std::string> args;
    std::vector<ExprP> defaults;          // for the LAST defaults.size() args
};

struct Stmt {
    SK kind = SK::data;
    std::size_t line = 1;
    std::string data;                     // data text; unsupported: what
    std::vector<ExprP> exprs;             // output expressions; with: values
    std::vector<ExprP> targets;           // with: targets
    ExprP target;                         // for / set target
    ExprP expr;                           // for iterable / set value / if test / call_block call
    ExprP test;                           // for filter
    ExprP filter;                         // set_block / filter_block: filter chain with a null innermost node
    Body body, else_body;
    std::vector<std::pair<ExprP, Body>> elifs;
    bool recursive = false;
    std::string name;                     // macro / block name
    std::shared_ptr<MacroSig> sig;        // macro / call_block
    std::shared_ptr<Body> shared_body;    // macro / call_block body (shared with the runtime macro objects)
};

struct Template {
    Body body;
};

[[nodiscard]] R<std::unique_ptr<Template>> parse(std::string_view source, const Options& options);

// ------------------------------------------------------------------------------------------------ runtime
[[nodiscard]] R<std::string> execute(const Template& tpl, const Json& context, const Options& options);

}   // namespace astrala::jinja::detail
