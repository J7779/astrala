// Chat-template renderer: an interpreter for the Jinja language as model chat templates use it (hand-written; no
// third-party code). Library `astrala_jinja`, namespace `astrala::jinja`.
//
// Specification: cpp/helpers/template.py `_bounded_environment` / `_render_bounded` (jinja2 3.1.6
// ImmutableSandboxedEnvironment with trim_blocks, lstrip_blocks, the loopcontrols extension, the `{% generation %}`
// tag, `raise_exception`, `strftime_now`, a bounded `range` and transformers' `tojson`) and what transformers 5.26 /
// mlx_lm 0.32 / mlx_vlm 0.8 pass to a template. Output is byte-identical to jinja2 for every supported construct
// (golden fixtures under cpp/tests/jinja/fixtures). A construct that is not supported is an error with code
// "unsupported" naming it; it never renders something different from jinja2.
//
// Templates are hostile input. Every size, depth, loop and the time are bounded by `Limits`; the language reaches
// only the context it is given (no files, no environment, no clock except `strftime_now`, no mutation of the
// context: the sandbox is immutable, as ImmutableSandboxedEnvironment).
//
// Value model: the context is an `astrala::Json` object (its members become the template's top-level names).
// Json integers are Python ints within int64 (a result outside int64 is an "unsupported" error); reals are Python
// floats (printed as repr(float)); objects are dicts in insertion order; arrays are lists; null is None.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::jinja {

// Defaults are template.py's constants where it has one.
inline constexpr std::size_t kMaxSourceChars = 200'000;        // MAX_TEMPLATE_CHARS (code points of the source)
inline constexpr std::size_t kMaxOutputChars = 400'000;        // MAX_RENDERED_CHARS (code points of the output)
inline constexpr std::int64_t kBigNumber = 1'000'000;          // _BIG_NUMBER (call/filter arguments, range length)
inline constexpr std::size_t kMaxNesting = 200;                // nested blocks + expressions in the parser
inline constexpr std::size_t kMaxCallDepth = 100;              // macro / caller / recursive-loop call depth
inline constexpr std::uint64_t kMaxSteps = 20'000'000;         // evaluation steps (each node, each loop iteration)
inline constexpr std::chrono::milliseconds kMaxTime{5'000};    // RENDER_SECONDS
inline constexpr std::size_t kMaxValueBytes = 64 * 1024 * 1024; // bytes held by values built while rendering

struct Limits {
    std::size_t max_source_chars = kMaxSourceChars;
    std::size_t max_output_chars = kMaxOutputChars;
    std::int64_t big_number = kBigNumber;
    std::size_t max_nesting = kMaxNesting;
    std::size_t max_call_depth = kMaxCallDepth;
    std::uint64_t max_steps = kMaxSteps;
    std::chrono::milliseconds max_time = kMaxTime;               // checked during rendering (wall clock)
    std::size_t max_value_bytes = kMaxValueBytes;                // sum of string/list bytes created (allocation bound)
};

struct Options {
    Limits limits;
    // Environment switches (jinja2 Environment arguments). Defaults = template.py and transformers.
    bool trim_blocks = true;
    bool lstrip_blocks = true;
    bool keep_trailing_newline = false;
    // template.py's `Bounded` checks: '*' repeat <= big_number elements, '**' exponent <= 64 (and int result <= 512
    // bits), '%' format string without a 6-digit width or '*', '+' result <= max_output_chars, every call / filter
    // argument number |n| <= big_number (floats <= 1e15), format widths. false = transformers' plain sandbox.
    bool bounded = true;
    // transformers 5.x `TemplateNamespace`: namespace() refuses names starting with '_' (SecurityError).
    bool namespace_refuses_underscore = false;
    // `strftime_now(format)`: empty = local time through strftime(3) with the format cut to 200 characters
    // (template.py). Tests set a fixed clock here.
    std::function<std::string(std::string_view format)> strftime_now;
};

// Error codes of render() (Error::code). `python_error_class(code)` gives the jinja2 / Python exception class name
// the reference raises in that case (used by the golden tests).
//   "syntax"          TemplateSyntaxError (parse errors, unknown tags, unbalanced blocks)
//   "undefined"       UndefinedError (attribute of / call of / arithmetic on an undefined value)
//   "security"        SecurityError (sandbox refusal, Bounded refusal: "a number in the template is too large", ...)
//   "raised"          TemplateError from raise_exception(message); the message is the template's own text
//   "type"            TypeError
//   "value"           ValueError
//   "zero_division"   ZeroDivisionError
//   "key" / "index" / "attribute" / "overflow" / "assert" / "runtime_error"   KeyError / IndexError / AttributeError /
//                     OverflowError (range above the sandbox MAX_RANGE when not bounded) / AssertionError / RuntimeError
//   "runtime"         TemplateRuntimeError (assignment to a non-namespace, unknown filter or test inside map/select)
//   "assertion"       TemplateAssertionError (unknown filter or test name found before rendering)
//   "filter_argument" FilterArgumentError
//   "python_syntax"   SyntaxError (break / continue outside a loop: jinja2 leaves this to Python's compiler)
//   "encoding"        the source is not valid UTF-8 (cannot happen through Json strings)
//   "recursion"       RecursionError (call depth above Limits::max_call_depth; parser nesting above max_nesting)
//   "too_long"        the output passed max_output_chars (template.py: ValueError "The rendered prompt is too long.")
//   "limit"           a bound of this renderer with no jinja2 counterpart (steps, time, value bytes, source size)
//   "unsupported"     a construct or value this renderer does not implement (names it); jinja2 might accept it
// Error::message follows str(exception) of the reference where tests pin it (raise_exception text, sandbox and
// Bounded messages); other messages are descriptive and may differ in wording.

// Renders `source` with `context` (a Json object; anything else is treated as an empty context).
[[nodiscard]] Result<std::string> render(std::string_view source, const Json& context, const Options& options = {});

// Parses `source` only (syntax check), with the same limits and environment switches.
[[nodiscard]] Status check_syntax(std::string_view source, const Options& options = {});

// The Python exception class name for an Error::code of render() ("TemplateSyntaxError", "UndefinedError", ...);
// "Exception" for an unknown code.
[[nodiscard]] std::string_view python_error_class(std::string_view code) noexcept;

}   // namespace astrala::jinja
