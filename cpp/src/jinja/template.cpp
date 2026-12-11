// astrala_jinja public entry points. Python reference: cpp/helpers/template.py `_render_bounded` (environment,
// source limit, output limit) and jinja2 3.1.6 Environment.from_string / Template.generate.
#include "astrala/jinja/template.hpp"

#include <pthread.h>

#include <format>

#include "runtime.hpp"

namespace astrala::jinja {

namespace {

constexpr std::size_t kRenderStackBytes = 64 * 1024 * 1024;   // the interpreter recurses; see kMaxEvalDepth

bool valid_utf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        auto c = static_cast<unsigned char>(s[i]);
        std::size_t n = 0;
        std::uint32_t cp = 0;
        if (c < 0x80U) {
            ++i;
            continue;
        }
        if (c >= 0xC2U && c <= 0xDFU) {
            n = 1;
            cp = c & 0x1FU;
        } else if (c >= 0xE0U && c <= 0xEFU) {
            n = 2;
            cp = c & 0x0FU;
        } else if (c >= 0xF0U && c <= 0xF4U) {
            n = 3;
            cp = c & 0x07U;
        } else {
            return false;
        }
        for (std::size_t k = 1; k <= n; ++k) {
            if (i + k >= s.size()) return false;
            auto cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0U) != 0x80U) return false;
            cp = (cp << 6) | (cc & 0x3FU);
        }
        if ((n == 2 && cp < 0x800U) || (n == 3 && (cp < 0x10000U || cp > 0x10FFFFU)) || (cp >= 0xD800U && cp <= 0xDFFFU)) return false;
        i += n + 1;
    }
    return true;
}

Status check_source(std::string_view source, const Options& options) {
    if (!valid_utf8(source)) return fail("encoding", "The template is not valid UTF-8.");
    if (source.size() > options.limits.max_source_chars * 4 || detail::cp_count(source) > options.limits.max_source_chars)
        return fail("limit", "The template is too long.");
    return {};
}

struct Job {
    std::string_view source;
    const Json* context = nullptr;
    const Options* options = nullptr;
    bool syntax_only = false;
    Result<std::string> result = std::string();
};

void run_job(Job& job) {
    auto tpl = detail::parse(job.source, *job.options);
    if (!tpl) {
        job.result = std::unexpected(tpl.error());
        return;
    }
    if (job.syntax_only) {
        auto st = detail::check_names((*tpl)->body);
        job.result = st ? Result<std::string>(std::string()) : Result<std::string>(std::unexpected(st.error()));
        return;
    }
    job.result = detail::execute(**tpl, *job.context, *job.options);
}

extern "C" void* render_thread(void* arg) {
    run_job(*static_cast<Job*>(arg));   // C API boundary: pthread passes our Job back as void*
    return nullptr;
}

// Runs the job on a thread with a large stack (deep templates recurse); falls back to the calling thread only if
// a thread cannot be created, with the depth limits still in force.
void run_on_big_stack(Job& job) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        run_job(job);
        return;
    }
    struct AttrGuard {
        pthread_attr_t* a;
        explicit AttrGuard(pthread_attr_t* x) : a(x) {}
        ~AttrGuard() { pthread_attr_destroy(a); }
        AttrGuard(const AttrGuard&) = delete;
        AttrGuard& operator=(const AttrGuard&) = delete;
    } guard{&attr};
    pthread_t th{};
    if (pthread_attr_setstacksize(&attr, kRenderStackBytes) != 0 || pthread_create(&th, &attr, render_thread, &job) != 0) {
        job.result = fail("limit", "Template error: no thread for rendering.");
        return;
    }
    pthread_join(th, nullptr);
}

}   // namespace

Result<std::string> render(std::string_view source, const Json& context, const Options& options) {
    if (auto st = check_source(source, options); !st) return std::unexpected(st.error());
    Job job;
    job.source = source;
    job.context = &context;
    job.options = &options;
    run_on_big_stack(job);
    return std::move(job.result);
}

Status check_syntax(std::string_view source, const Options& options) {
    if (auto st = check_source(source, options); !st) return st;
    Json empty = Json::object();
    Job job;
    job.source = source;
    job.context = &empty;
    job.options = &options;
    job.syntax_only = true;
    run_on_big_stack(job);
    if (!job.result) return std::unexpected(job.result.error());
    return {};
}

std::string_view python_error_class(std::string_view code) noexcept {
    static constexpr std::pair<std::string_view, std::string_view> table[] = {
        {"syntax", "TemplateSyntaxError"},
        {"python_syntax", "SyntaxError"},
        {"assertion", "TemplateAssertionError"},
        {"undefined", "UndefinedError"},
        {"security", "SecurityError"},
        {"raised", "TemplateError"},
        {"runtime", "TemplateRuntimeError"},
        {"filter_argument", "FilterArgumentError"},
        {"type", "TypeError"},
        {"value", "ValueError"},
        {"key", "KeyError"},
        {"index", "IndexError"},
        {"attribute", "AttributeError"},
        {"overflow", "OverflowError"},
        {"assert", "AssertionError"},
        {"runtime_error", "RuntimeError"},
        {"zero_division", "ZeroDivisionError"},
        {"recursion", "RecursionError"},
        {"too_long", "ValueError"},
        {"encoding", "UnicodeDecodeError"},
        {"limit", "Limit"},
        {"unsupported", "Unsupported"},
    };
    for (auto& [c, n] : table) {
        if (c == code) return n;
    }
    return "Exception";
}

}   // namespace astrala::jinja
