// Page templates: the Jinja2 subset the server-rendered pages use (astrala/web.py + astrala/templates/*.html).
//
// Environment as web.py configures Jinja: autoescape on, StrictUndefined, trim_blocks, lstrip_blocks,
// keep_trailing_newline off; output byte-identical to Jinja 3.1 for the supported subset.
// Supported: {{ expr }}, {# comment #}, whitespace control {%- -%} {{- -}} {%+ +%}, {% if/elif/else/endif %},
// {% for x in expr %}...{% else %}...{% endfor %} (loop.index/index0/revindex/revindex0/first/last/length),
// {% block name %}/{% endblock [name] %}, {% extends "name" %} (multi-level), {% include "name" %} (current scope).
// Expressions: names, string/integer/float literals, true/false/none (any case as Jinja), attribute (a.b) and item
// (a['b'], a[0]) access, filters (urlencode, tojson, e/escape, safe, length/count, default/d), tests
// (is [not] defined/undefined/none), not/and/or (return operands like Python), == != < <= > >=, in / not in,
// x if c else y, parentheses.
// Not supported (a parse error names the tag): set, macro, call, import, raw, filter blocks, with, super(), arithmetic.
#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/base/result.hpp"

namespace astrala::textlib {

inline constexpr std::size_t kTemplateMaxBytes = 1024 * 1024;          // one template's source
inline constexpr std::size_t kTemplateMaxCount = 256;                  // templates in one set
inline constexpr std::size_t kTemplateMaxNesting = 64;                 // nested statements / expressions
inline constexpr std::size_t kTemplateMaxIncludeDepth = 16;            // include / extends chain
inline constexpr std::size_t kTemplateMaxOutputBytes = 16 * 1024 * 1024;

struct TemplateOptions {
    bool autoescape = true;
    bool strict_undefined = true;      // false: Jinja's default Undefined (prints "", is false, iterates empty)
    bool trim_blocks = true;
    bool lstrip_blocks = true;
    bool keep_trailing_newline = false;
};

// A parsed, immutable set of templates (one directory). Copies share the parsed form; render() is thread-safe.
class Templates {
public:
    // Parses every regular file in `dir` (not recursive) whose name ends in ".html". Errors: "template_syntax"
    // (file and line in the message), "io", "limit".
    [[nodiscard]] static Result<Templates> load_directory(const std::filesystem::path& dir, const TemplateOptions& options = {});
    // Parses (name, source) pairs.
    [[nodiscard]] static Result<Templates> from_sources(const std::vector<std::pair<std::string, std::string>>& sources,
                                                        const TemplateOptions& options = {});
    // Renders template `name` with the members of `context` (a JSON object) as variables. Errors: "not_found"
    // (unknown template), "template_undefined" (StrictUndefined: Jinja's message, e.g. "'x' is undefined"),
    // "template_error" (type errors), "limit".
    [[nodiscard]] Result<std::string> render(std::string_view name, const Json& context) const;
    // True if a template of that name was loaded.
    [[nodiscard]] bool contains(std::string_view name) const noexcept;

    struct Impl;

private:
    explicit Templates(std::shared_ptr<const Impl> impl) noexcept : impl_(std::move(impl)) {}
    std::shared_ptr<const Impl> impl_;
};

// MarkupSafe escape(): & < > " ' become &amp; &lt; &gt; &#34; &#39;.
[[nodiscard]] std::string html_escape(std::string_view text);

}   // namespace astrala::textlib
