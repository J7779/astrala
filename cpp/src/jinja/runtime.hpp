// astrala_jinja runtime: frames, macros, loop objects and the interpreter shared by interp.cpp (statements,
// expressions, operators) and builtins.cpp (filters, tests, methods, globals, string formatting).
// Python reference: jinja2 3.1.6 runtime.py / sandbox.py / compiler.py behaviour, template.py's Bounded environment.
#pragma once

#include <chrono>
#include <functional>
#include <span>

#include "internal.hpp"

namespace astrala::jinja::detail {

struct Frame;

// Deepest list/tuple/dict nesting a variable may hold (freeing a value recurses once per level).
inline constexpr std::uint32_t kMaxValueNesting = 1000;
using FrameP = std::shared_ptr<Frame>;

// One scope: the template root, one loop iteration, a macro call, a with/filter/set-block body.
struct Frame {
    std::vector<std::pair<std::string, Value>> vars;
    FrameP parent;
    Value* find_local(std::string_view name) noexcept;
    void set(std::string_view name, Value v);
};

struct MacroData {
    std::string name;
    std::shared_ptr<const MacroSig> sig;
    std::shared_ptr<const Body> body;
    FrameP closure;
    bool catch_kwargs = false;
    bool catch_varargs = false;
    bool caller = false;            // the body refers to `caller`
    bool explicit_caller = false;   // `caller` is one of the declared arguments
};

struct LoopData {
    List items;
    std::size_t index0 = 0;
    std::size_t depth0 = 0;
    const Stmt* stmt = nullptr;      // recursive loops: the for statement to run again
    FrameP frame;                    // recursive loops: the frame the loop runs in
    bool has_last_changed = false;
    List last_changed;
};

struct CyclerData {
    List items;
    std::size_t pos = 0;
};

// Builtin callables: globals, bound methods, loop helpers.
struct CallableData {
    std::string name;                // "range", "str.strip", "loop.cycle", "cycler.next", "joiner", ...
    Value self;                      // bound object (methods)
    std::shared_ptr<CyclerData> cycler;
    std::shared_ptr<std::pair<std::string, bool>> joiner;   // separator, used
};

struct Args {
    List pos;
    std::vector<std::pair<std::string, Value>> kw;
    [[nodiscard]] const Value* kwarg(std::string_view name) const noexcept;
};

enum class Flow : std::uint8_t { normal, break_, continue_ };

class Interp {
public:
    Interp(const Options& o, const Json& context);
    ~Interp();
    Interp(const Interp&) = delete;
    Interp& operator=(const Interp&) = delete;
    // Objects that can close a reference cycle (a macro's closure frame, a loop's frame, a namespace's attributes);
    // ~Interp() empties them so nothing a render made outlives it.
    void track(const std::shared_ptr<MacroData>& m) { remember(macros_, m); }
    void track(const std::shared_ptr<LoopData>& l) { remember(loops_, l); }
    void track(const std::shared_ptr<NamespaceData>& n) { remember(namespaces_, n); }

    R<std::string> run(const Template& tpl);

    // ---- evaluation (interp.cpp)
    R<Value> eval(const Expr& e, const FrameP& f);
    R<Flow> exec(const Body& body, const FrameP& f, std::string& out);
    R<Value> lookup(std::string_view name, const FrameP& f);
    R<Value> getattr(const Value& obj, std::string_view attr);
    R<Value> getitem(const Value& obj, const Value& key);
    R<Value> call(const Value& fn, Args args);
    R<Value> call_macro(const MacroData& m, Args args);
    R<Value> binop(std::string_view op, const Value& a, const Value& b, bool bounded_check = true);
    R<int> compare(const Value& a, const Value& b, std::string_view op);     // ordering: <0, 0, >0
    R<bool> contains(const Value& container, const Value& item);
    R<List> iterate(const Value& v);                                         // materialise an iterable
    St charge(std::size_t bytes);                                            // value-bytes budget
    St tick();                                                               // steps + time budget
    St check_string(std::size_t bytes);                                      // one string's size

    // ---- conversions (interp.cpp)
    R<std::string> to_str(const Value& v, int depth = 0);                   // str(v)
    R<std::string> repr(const Value& v, int depth = 0);                     // repr(v)
    R<Json> to_json(const Value& v, int depth = 0);
    R<bool> eq(const Value& a, const Value& b, int depth = 0);
    R<std::size_t> length(const Value& v);                                  // len(v)

    // ---- builtins (builtins.cpp)
    R<Value> call_filter(std::string_view name, const Value& value, Args args);
    R<bool> call_test(std::string_view name, const Value& value, Args args);
    R<Value> call_builtin(const CallableData& fn, Args args);
    R<std::optional<Value>> method_of(const Value& obj, std::string_view attr);   // bound method or nullopt
    R<std::string> percent_format(std::string_view fmt, const Value& args);
    R<std::string> str_format(std::string_view fmt, const Args& args);
    R<std::string> format_value(const Value& v, std::string_view spec);
    St too_big(const Value& v) const;                                       // template.py too_big()
    St too_big_args(const Args& a) const;

    const Options& opt;
    std::size_t depth = 0;            // evaluation recursion depth

private:
    std::shared_ptr<const DictData> context_;
    FrameP root_;
    std::uint64_t steps_ = 0;
    std::uint64_t charged_ = 0;
    std::chrono::steady_clock::time_point deadline_;
    std::size_t output_chars_ = 0;

    St emit(std::string& out, std::string_view text, bool top);
    R<Flow> exec_stmt(const Stmt& s, const FrameP& f, std::string& out);
    R<Flow> exec_for(const Stmt& s, const FrameP& f, std::string& out, const Value& iterable, std::size_t depth0);
    St assign(const Expr& target, const Value& v, const FrameP& f);
    R<Value> eval_call(const Expr& e, const FrameP& f);
    R<Args> eval_args(const Expr& e, const FrameP& f);
    R<Value> apply_filter_chain(const Expr& chain, Value input, const FrameP& f);
    R<Value> slice(const Value& obj, const Value& start, const Value& stop, const Value& step);
    R<Value> loop_attr(const LoopData& l, std::string_view attr, const Value& self);
    std::size_t macro_depth_ = 0;     // macros being called (Limits::max_call_depth)
    std::string* top_out_ = nullptr;
    template <class T>
    static void remember(std::vector<std::weak_ptr<T>>& v, const std::shared_ptr<T>& p) {
        if (v.size() == v.capacity() && v.size() >= 64) std::erase_if(v, [](const std::weak_ptr<T>& w) { return w.expired(); });
        v.push_back(p);
    }
    std::vector<std::weak_ptr<MacroData>> macros_;
    std::vector<std::weak_ptr<LoopData>> loops_;
    std::vector<std::weak_ptr<NamespaceData>> namespaces_;
};

// Python type name (for messages) and object_type_repr (for undefined messages).
[[nodiscard]] std::string type_name(const Value& v);
[[nodiscard]] std::string object_type_repr(const Value& v);
[[nodiscard]] bool truthy(const Value& v) noexcept;

// Scan a macro body for loads of `name` (jinja2 find_undeclared, blocks excluded).
[[nodiscard]] bool body_uses_name(const Body& body, std::string_view name);

// Checks every filter / test name exists (jinja2 raises TemplateAssertionError at compile time).
[[nodiscard]] St check_names(const Body& body);
[[nodiscard]] bool filter_exists(std::string_view name) noexcept;
[[nodiscard]] bool test_exists(std::string_view name) noexcept;

}   // namespace astrala::jinja::detail
