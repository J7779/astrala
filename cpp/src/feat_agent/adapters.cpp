// Adapters to other packages: the chats store (feat_chats::ChatStore) as the SessionSink, and the custom_tool helper
// (WP-25) as the CustomToolRunner.
#include <cmath>
#include <format>
#include <fstream>

#include "astrala/app/helper.hpp"
#include "astrala/base/text.hpp"
#include "astrala/helperkit/customtool.hpp"
#include "astrala/helperkit/customtool_http.hpp"
#include "internal.hpp"
#include "service.hpp"

#if defined(ASTRALA_HAVE_CHATS)
#include "astrala/feat_chats/chat_store.hpp"
#endif

namespace astrala::feat_agent {

#if defined(ASTRALA_HAVE_CHATS)
namespace {
class ChatSink final : public SessionSink {
public:
    explicit ChatSink(std::shared_ptr<feat_chats::ChatStore> store) : store_(std::move(store)) {}
    Result<std::optional<Json>> get(std::string_view id) override { return store_->get(id); }
    Result<std::optional<std::string>> owner(std::string_view id) override { return store_->owner(id); }
    Status put(std::string_view id, const Json& chat) override { return store_->put(id, chat); }

private:
    std::shared_ptr<feat_chats::ChatStore> store_;
};
}   // namespace

std::shared_ptr<SessionSink> chat_store_sink(app::Services& svc) {
    auto store = svc.find<feat_chats::ChatStore>();
    if (!store) return nullptr;
    return std::make_shared<ChatSink>(std::move(store));
}
#else
std::shared_ptr<SessionSink> chat_store_sink(app::Services&) { return nullptr; }
#endif

namespace {
constexpr std::int64_t kSyntaxCheckMs = 10000;

class HelperRunner final : public CustomToolRunner {
public:
    explicit HelperRunner(app::Services& svc) : svc_(&svc) {}

    Json run(std::string_view code, const Json& args, double timeout_seconds, std::string_view cwd, std::stop_token stop) override {
        (void)cwd;   // the helper runs in its own temporary folder (customtools.run_tool used the working folder)
        auto& host = svc_->helpers();
        app::HelperSpec spec;
        spec.name = "custom_tool";
        spec.program = host.program("custom_tool");
        spec.request_timeout = std::chrono::milliseconds(static_cast<std::int64_t>(timeout_seconds * 1000) + 5000);
        auto helper = host.once(spec);
        if (!helper)
            return Json::object({{"ok", false}, {"error", "Custom tools cannot run: " + helper.error().message}});
        proc::CallOptions opts;
        opts.timeout = std::chrono::milliseconds(static_cast<std::int64_t>(timeout_seconds * 1000));
        opts.stop = stop;
        // The tool reaches the network only through ask("http"), answered by the guarded client (public addresses).
        opts.on_ask = helperkit::customtool::on_ask({}, stop);
        const auto t0 = std::chrono::steady_clock::now();
        auto r = (*helper)->call("run", Json::object({{"code", std::string(code)}, {"args", args}}), opts);
        const double duration =
            std::round(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * 1000) / 1000;
        if (!r) {
            if (r.error().code == "timeout")
                return Json::object({{"ok", false}, {"error", std::format("Timed out after {} s and was stopped.", timeout_seconds)},
                                     {"stdout", ""}, {"duration", duration}, {"timed_out", true}});
            return Json::object({{"ok", false}, {"error", r.error().message}, {"stdout", ""}, {"duration", duration}, {"timed_out", false}});
        }
        Json out = *r;
        std::string log;
        if (out["log_path"].is_string()) {
            std::ifstream in(out["log_path"].str(), std::ios::binary);
            std::string buf(1u << 20, '\0');
            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            buf.resize(static_cast<std::size_t>(in.gcount()));
            log = text::repair_utf8(buf);
        }
        out.erase("log_path");
        out.set("stdout", std::string(detail::cp_tail(log, 8000)));
        out.set("duration", duration);
        out.set("timed_out", false);
        return out;
    }

    // customtools.validate's compile(code) at save time, done by the custom_tool helper's "check" method in a one-shot
    // process (never in the server): JavaScriptCore parses the code and nothing runs. Fails closed: when the helper
    // cannot answer, the tool is refused (not stored as runnable).
    std::optional<std::string> syntax_problem(std::string_view code) override {
        auto& host = svc_->helpers();
        app::HelperSpec spec;
        spec.name = "custom_tool";
        spec.program = host.program("custom_tool");
        spec.request_timeout = std::chrono::milliseconds(kSyntaxCheckMs + 5000);
        auto helper = host.once(spec);
        if (!helper) return "the code could not be checked (" + helper.error().message + ")";
        proc::CallOptions opts;
        opts.timeout = std::chrono::milliseconds(kSyntaxCheckMs);
        auto r = (*helper)->call("check", Json::object({{"code", std::string(code)}}), opts);
        if (!r) return "the code could not be checked (" + r.error().message + ")";
        if ((*r)["python"].truthy()) return std::string(helperkit::customtool::kPythonToolMessage);
        const Json& res = (*r)["problem"];
        if (!res.is_object()) return std::nullopt;
        // As Python's f"syntax error on line {e.lineno}: {e.msg}" (lineno may be None).
        const std::string line = res["lineno"].is_null() ? std::string("None") : res["lineno"].dump();
        return "syntax error on line " + line + ": " + std::string(res["msg"].string_or(""));
    }

private:
    app::Services* svc_;
};
}   // namespace

std::shared_ptr<CustomToolRunner> helper_tool_runner(app::Services& svc) { return std::make_shared<HelperRunner>(svc); }

}   // namespace astrala::feat_agent
