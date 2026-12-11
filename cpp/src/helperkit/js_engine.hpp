// NP-02: a small RAII wrapper over the system JavaScriptCore C API, for the interpreter and custom_tool helpers only
// (library astrala_helperkit_js; never linked into the server). One Engine = one JSGlobalContext on one thread.
//
// What JavaScript sees: the language and its built-ins (JSON, Math, Date, RegExp, Map, Promise, typed arrays, ...),
// `console.log/info/debug` (to the out sink), `console.warn/error` (to the err sink), `print` (= console.log), and
// whatever the program adds with define(). No timers, no network, no file system, no modules: a bare JSContext has
// none of them. Values cross the boundary as JSON.
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::helperkit::js {

inline constexpr std::size_t kMaxNativeArgs = 16;

struct Outcome {
    bool ok = false;
    bool undefined = true;     // ok: the value was `undefined`
    Json value;                // ok: the value as JSON (null when it has no JSON form)
    bool json_ok = false;      // ok: `value` is its faithful JSON form (JSON.stringify gave a result)
    std::string display;       // ok: how the REPL shows it (strings quoted, objects as JSON, else String(v))
    std::string error;         // !ok: "<Name>: <message>"
    std::string stack;         // !ok: JavaScript stack ("fn@code:3:9" lines), may be empty
    long long line = 0;        // !ok: line of the throw (0 if unknown)
};

// A syntax problem found without running anything.
struct SyntaxProblem {
    long long line = 0;
    std::string message;
};

class Engine {
public:
    using Sink = std::function<void(std::string_view text)>;
    // A native function: JSON arguments in, a JSON value out; an error is thrown in JavaScript as Error(message).
    using Native = std::function<Result<Json>(const std::vector<Json>& args)>;

    Engine(Sink out, Sink err);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Adds `object.name` (object "" = the global object; a missing object is created) calling `fn`.
    void define(std::string_view object, std::string_view name, Native fn);
    // Runs a script (sloppy mode, like a REPL line); its completion value is the outcome's value.
    [[nodiscard]] Outcome eval(std::string_view code, std::string_view source_url);
    // Calls the global function `name` with one argument (a JSON value). A returned promise is settled before this
    // returns when it can be (the microtask queue runs when the call ends); a pending one is an error.
    [[nodiscard]] Outcome call(std::string_view name, const Json& arg);
    // True if the global `name` is a function.
    [[nodiscard]] bool has_function(std::string_view name);
    // Parses `code` as a script without running it.
    [[nodiscard]] std::optional<SyntaxProblem> check_syntax(std::string_view code, std::string_view source_url);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}   // namespace astrala::helperkit::js
