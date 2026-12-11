// `template` helper program: renders one chat template per process with astrala_jinja in the bounded sandbox.
// Replaces cpp/helpers/template.py (and astrala/modelsx.py _render_child / _render_bounded) with the same protocol-v1
// messages:
//
//   render {template, messages, add_generation_prompt, bos_token, eos_token, extra} -> {text} | error "template"
//
// One render per process (a second one is "bad_request"). Besides the interpreter's own limits (jinja::Limits) the
// process limits its CPU time and sets an alarm, as template.py's _limit_self does; the host adds the sandbox
// profile and its memory limit.
#if ASTRALA_WINDOWS
#include <windows.h>

#include <thread>
#else
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <atomic>
#include <format>

#include "astrala/helperkit/helper.hpp"
#include "astrala/jinja/template.hpp"

using astrala::Json;
using astrala::Result;
namespace jj = astrala::jinja;

namespace {

constexpr std::size_t kMaxErrorChars = 500;          // template.py: str(e)[:500]
constexpr long kRenderSeconds = 5;                   // template.py RENDER_SECONDS
constexpr int kStoppedExit = 77;                     // template.py watchdog: os._exit(77)

// template.py SAMPLE_CONVERSATION
Json sample_conversation() {
    auto j = Json::parse(R"([{"role":"system","content":"You are a helpful assistant."},)"
                         R"({"role":"user","content":"What is the capital of France?"},)"
                         R"({"role":"assistant","content":"Paris."},{"role":"user","content":"And of Italy?"}])");
    return j ? *j : Json::array();
}

std::string cut_chars(std::string_view s, std::size_t n) {
    std::size_t i = 0, cps = 0;
    while (i < s.size() && cps < n) {
        auto c = static_cast<unsigned char>(s[i]);
        i += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        ++cps;
    }
    return std::string(s.substr(0, std::min(i, s.size())));
}

// Python str() of a non-string parameter value, as template.py's str(p.get(...)) (strings pass unchanged).
std::string py_str(const Json& v, std::string_view fallback) {
    if (v.is_null() && fallback.empty()) return "None";
    if (v.is_string()) return v.str();
    if (v.is_null()) return "None";
    if (v.kind() == Json::Kind::boolean) return v.bool_or(false) ? "True" : "False";
    return v.dump();
}

#if ASTRALA_WINDOWS
// Windows form of the two limits: the CPU limit is a job object of this process alone (nested in the host's job) with a
// per-process user-time limit (the job ends the process when it is used up); the alarm is a timer thread that ends
// the process (exit status 142, as a shell reports SIGALRM).
void limit_self() {
    if (HANDLE job = ::CreateJobObjectW(nullptr, nullptr); job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_TIME;
        li.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart = static_cast<LONGLONG>(kRenderSeconds + 1) * 10'000'000;
        if (::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li) != FALSE) {
            (void)::AssignProcessToJobObject(job, ::GetCurrentProcess());
        }
        // The handle stays open for the life of the process (closing it would not lift the limit either).
    }
    std::thread([] {
        ::Sleep(static_cast<DWORD>(kRenderSeconds) * 1000 + 500);
        (void)::TerminateProcess(::GetCurrentProcess(), 142);
    }).detach();
}
#else
void limit_self() {
    rlimit cpu{static_cast<rlim_t>(kRenderSeconds + 1), static_cast<rlim_t>(kRenderSeconds + 2)};
    (void)setrlimit(RLIMIT_CPU, &cpu);
    itimerval alarm{};
    alarm.it_value.tv_sec = kRenderSeconds;
    alarm.it_value.tv_usec = 500'000;
    (void)setitimer(ITIMER_REAL, &alarm, nullptr);   // SIGALRM's default action ends the process
}
#endif

std::atomic_flag used = ATOMIC_FLAG_INIT;

Result<Json> render(astrala::helperkit::Request& req) {
    auto fail = [](std::string code, std::string msg) -> Result<Json> { return std::unexpected(astrala::Error{std::move(code), std::move(msg), 0}); };
    if (used.test_and_set()) return fail("bad_request", "This helper renders one template per process.");
    limit_self();
    const Json& p = req.params();
    const Json* tpl = p.find("template");
    bool blank = true;
    if (tpl && tpl->is_string()) {
        for (char c : tpl->str()) blank = blank && (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v');
    }
    if (!tpl || !tpl->is_string() || blank) return fail("template", "The template is empty.");
    jj::Options opt;
    Json ctx = Json::object();
    const Json* extra = p.find("extra");
    const Json* messages = p.find("messages");
    const Json* agp = p.find("add_generation_prompt");
    const Json* bos = p.find("bos_token");
    const Json* eos = p.find("eos_token");
    ctx.set("messages", messages && messages->is_array() && !messages->items().empty() ? *messages : sample_conversation());
    ctx.set("add_generation_prompt", Json(agp ? (agp->is_null() ? false : agp->kind() == Json::Kind::boolean ? agp->bool_or(true)
                                                                         : agp->is_string() ? !agp->str().empty()
                                                                         : agp->is_array() ? !agp->items().empty()
                                                                         : agp->is_object() ? !agp->members().empty()
                                                                         : agp->double_or(0.0) != 0.0)
                                              : true));
    ctx.set("bos_token", Json(bos ? py_str(*bos, "") : std::string("<s>")));
    ctx.set("eos_token", Json(eos ? py_str(*eos, "") : std::string("</s>")));
    ctx.set("tools", Json());
    if (extra && extra->is_object()) {
        for (const auto& [k, v] : extra->members()) ctx.set(k, v);
    }
    auto r = jj::render(tpl->str(), ctx, opt);
    if (r) return Json::object({{"text", Json(std::move(*r))}});
    const astrala::Error& e = r.error();
    if (e.code == "limit" && e.message == "The template is too long.") return fail("template", e.message);
    // time, steps or memory: end the process as template.py's alarm and memory watchdog do; the host reports it
    if (e.code == "limit") _exit(kStoppedExit);
    if (e.code == "too_long" || e.message.starts_with("Template error: ")) return fail("template", e.message);
    std::string msg = e.message.empty() ? std::string(jj::python_error_class(e.code)) : cut_chars(e.message, kMaxErrorChars);
    return fail("template", "Template error: " + msg);
}

}   // namespace

int main() {
    astrala::helperkit::Helper helper({.name = "template", .max_workers = 1});
    if (auto st = helper.method("render", render); !st) return 2;
    return helper.run();
}
