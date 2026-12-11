// WP-19 modelsx: chat-template preview. Python reference: astrala/modelsx.py render_template (the parent half; the
// child half _render_child / _render_bounded is cpp/helpers/template.py, a verbatim copy run by WP-25's host).
//
// A chat template is a program supplied by the model (security round 6, S1): it is never rendered in this process.
// Every render starts one `template` helper (sandbox-exec: no network, writes only to its temp folder; the helper
// limits its own CPU time, sets an alarm and watches its resident memory) and the host kills its process group
// after kRenderCallTimeout or when it holds more than kRenderHelperMemory.
#include <format>

#include "astrala/feat_modelsx/tools.hpp"
#include "astrala/proc/helper.hpp"

namespace astrala::feat_modelsx {

namespace {
Error refusal(std::string message) { return Error{"invalid", std::move(message), 400}; }

bool blank(std::string_view s) {
    for (char c : s) {
        if (!(c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v' || c == '\x1c' || c == '\x1d' || c == '\x1e' ||
              c == '\x1f'))
            return false;
    }
    return true;
}
}   // namespace

Result<std::string> render_template(app::HelperHost& host, const RenderRequest& rq, const std::string& program) {
    if (blank(rq.template_text)) return std::unexpected(refusal("The template is empty."));
    if (py_len(rq.template_text) > kMaxTemplateChars) return std::unexpected(refusal("The template is too long."));
    Json params = Json::object({{"template", rq.template_text},
                                {"messages", rq.messages},
                                {"add_generation_prompt", rq.add_generation_prompt},
                                {"bos_token", rq.bos_token},
                                {"eos_token", rq.eos_token},
                                {"extra", rq.extra}});
    if (py_len(python_json_dumps(params)) > kMaxRenderRequestChars) return std::unexpected(refusal("The messages are too long."));
    app::HelperSpec spec;
    spec.name = "template";
    spec.program = program.empty() ? host.program("template") : program;
    spec.request_timeout = kRenderCallTimeout;
    spec.max_resident_bytes = kRenderHelperMemory;
    spec.idle_stop = std::chrono::seconds(30);
    auto helper = host.once(spec);
    if (!helper) return std::unexpected(refusal("The template could not be rendered (OSError)."));
    proc::CallOptions opts;
    opts.timeout = kRenderCallTimeout;
    auto res = (*helper)->call("render", std::move(params), opts);
    (*helper)->kill();   // one render per process: the group goes now, whatever happened
    if (!res) {
        const Error& e = res.error();
        if (e.code == "template" || e.code == "bad_request") return std::unexpected(refusal(e.message));
        if (e.code == "timeout")
            return std::unexpected(refusal("The template took longer than 5 s to render and was stopped."));
        if (e.code == "invalid") return std::unexpected(refusal("The messages are too long."));
        return std::unexpected(refusal("The template needed more than 5 s or too much memory and was stopped."));
    }
    const Json& text = (*res)["text"];
    if (!text.is_string()) return std::unexpected(refusal("The template could not be rendered."));
    if (py_len(text.str()) > kMaxRenderedChars) return std::unexpected(refusal("The rendered prompt is too long."));
    return text.str();
}

}   // namespace astrala::feat_modelsx
