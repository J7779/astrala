// Python matched: astrala/web.py (Jinja2 Environment: autoescape=True, StrictUndefined, trim_blocks, lstrip_blocks;
// _on_accent; ERROR_TEXT), Jinja's htmlsafe_json_dumps (|tojson) and markupsafe.escape. Interim renderer for the
// subset astrala/templates/{app,base,error}.html use; the textlib template engine (WP-03) replaces render_page().
#include <cmath>
#include <format>
#include <map>

#include "astrala/app/limits.hpp"
#include "astrala/textlib/template.hpp"
#include <mutex>
#include "astrala/base/text.hpp"
#include "internal.hpp"

namespace astrala::app {

std::string html_escape_jinja(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&#34;"; break;
            case '\'': out += "&#39;"; break;
            default: out += c;
        }
    }
    return out;
}

std::string html_safe_json(const Json& value) {
    const std::string dumped = python_json_dumps(value, PythonDumpOptions{.ensure_ascii = true, .sort_keys = true});
    std::string out;
    out.reserve(dumped.size());
    for (char c : dumped) {
        switch (c) {
            case '<': out += "\\u003c"; break;
            case '>': out += "\\u003e"; break;
            case '&': out += "\\u0026"; break;
            case '\'': out += "\\u0027"; break;
            default: out += c;
        }
    }
    return out;
}

std::string on_accent(std::string_view accent) {
    std::string h(text::trim_chars(accent, "#"));
    if (h.size() == 3) h = std::string{h[0], h[0], h[1], h[1], h[2], h[2]};
    double rgb[3] = {0, 0, 0};
    for (std::size_t i = 0; i < 3; ++i) {
        if (h.size() < 2 * i + 2) return "#ffffff";
        auto v = text::parse_int<int>(std::string_view(h).substr(2 * i, 2), 16);
        if (!v) return "#ffffff";
        rgb[i] = static_cast<double>(*v) / 255.0;
    }
    double lin[3];
    for (std::size_t i = 0; i < 3; ++i) lin[i] = rgb[i] <= 0.04045 ? rgb[i] / 12.92 : std::pow((rgb[i] + 0.055) / 1.055, 2.4);
    return 0.2126 * lin[0] + 0.7152 * lin[1] + 0.0722 * lin[2] > 0.4 ? "#000000" : "#ffffff";
}

std::pair<std::string_view, std::string_view> error_text(int status) noexcept {
    switch (status) {
        case 400: return {"Bad request", "That request could not be understood."};
        case 401: return {"Sign in required", "Sign in to continue."};
        case 403: return {"Not allowed", "You do not have permission to do that."};
        case 404: return {"Not found", "There is nothing at this address."};
        case 405: return {"Not allowed", "That action is not available here."};
        case 413: return {"Too large", "That request is too large."};
        case 429: return {"Too many requests", "Please wait a moment and try again."};
        case 502: return {"Service unavailable", "A service this page depends on could not be reached. Please try again later."};
        default: return {"Something went wrong", "The server ran into a problem. Please try again."};
    }
}

namespace {

// One parsed template set per directory, built on first use and shared (Templates::render is thread-safe).
std::mutex g_templates_mutex;   // guards g_templates
std::map<std::string, textlib::Templates, std::less<>> g_templates;

Result<textlib::Templates> templates_for(std::string_view dir) {
    std::lock_guard lock(g_templates_mutex);
    if (auto it = g_templates.find(dir); it != g_templates.end()) return it->second;
    auto loaded = textlib::Templates::load_directory(std::string(dir));
    if (!loaded) return std::unexpected(loaded.error());
    g_templates.emplace(std::string(dir), *loaded);
    return std::move(*loaded);
}

}   // namespace

Result<std::string> render_page(std::string_view templates_dir, std::string_view name, const Json& context) {
    auto set = templates_for(templates_dir);
    if (!set) return std::unexpected(set.error());
    return set->render(name, context);
}

}   // namespace astrala::app
