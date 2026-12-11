// Golden comparisons: outputs and error classes captured from jinja2 3.1.6 in cpp/helpers/template.py's bounded
// sandbox and in transformers 5.26's chat-template environment (fixtures/*.json; provenance in
// cpp/docs/status/jinja.md). Equality is byte for byte; errors compare the Python exception class, and for
// TemplateError (raise_exception) and SecurityError also the message.
#include <ctime>
#include <format>

#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"
#include "astrala/jinja/template.hpp"
#include "golden.hpp"
#include "test.hpp"

using astrala::Json;
namespace jj = astrala::jinja;

namespace golden {

std::string fixed_strftime(std::string_view fmt) {
    std::tm tm{};
    tm.tm_year = 2026 - 1900;
    tm.tm_mon = 11;
    tm.tm_mday = 9;
    tm.tm_hour = 14;
    tm.tm_min = 5;
    tm.tm_sec = 9;
    tm.tm_wday = 3;
    tm.tm_yday = 342;
    std::string f(fmt);
    std::string buf(4096, '\0');
    std::size_t n = std::strftime(buf.data(), buf.size(), f.c_str(), &tm);
    buf.resize(n);
    return buf;
}

jj::Options options_for(std::string_view env) {
    jj::Options o;
    o.strftime_now = fixed_strftime;
    if (env == "transformers") {
        o.bounded = false;
        o.namespace_refuses_underscore = true;
    }
    return o;
}

Json load(std::string_view name) {
    auto text = astrala::fs::read_file(std::string(ASTRALA_JINJA_FIXTURES) + "/" + std::string(name));
    if (!text) return Json();
    Json::ParseOptions po;
    po.max_depth = 512;
    auto j = Json::parse(*text, po);
    return j ? *j : Json();
}

// Compares one case; returns "" when it matches, else a description. `refused` is set when the C++ side refused
// with "unsupported" or "limit" where Python produced output.
std::string compare(std::string_view tpl, const Json& ctx, std::string_view env, const Json& expected, bool& refused) {
    refused = false;
    auto r = jj::render(tpl, ctx, options_for(env));
    const Json* out = expected.find("out");
    const Json* cls = expected.find("error");
    if (out) {
        if (r && *r == out->str()) return {};
        if (!r && (r.error().code == "unsupported" || r.error().code == "limit")) {
            refused = true;
            return std::format("refused ({}: {})", r.error().code, r.error().message);
        }
        if (!r) return std::format("expected output {:?}, got error {}: {}", out->str().substr(0, 300), r.error().code, r.error().message);
        return std::format("expected {:?}\n      got {:?}", out->str().substr(0, 600), r->substr(0, 600));
    }
    std::string want = cls ? cls->str() : "?";
    std::string want_msg = expected.find("message") ? expected.find("message")->str() : "";
    if (r) return std::format("expected {} ({}), got output {:?}", want, want_msg, r->substr(0, 300));
    std::string_view got = jj::python_error_class(r.error().code);
    if (got == "Unsupported" || got == "Limit") {
        refused = true;   // Python failed too; a refusal is the correct direction
        return {};
    }
    if (got != want) return std::format("expected {} ({}), got {} ({}: {})", want, want_msg, got, r.error().code, r.error().message);
    if ((want == "TemplateError" || want == "SecurityError") && r.error().message != want_msg)
        return std::format("{} message: expected {:?}, got {:?}", want, want_msg, r.error().message);
    return {};
}

}   // namespace golden

TEST(jinja_golden_features) {
    Json doc = golden::load("features.json");
    REQUIRE(doc.find("cases") != nullptr);
    const Json& base = *doc.find("context");
    int pass = 0, refused_n = 0, fail = 0;
    for (const Json& c : doc.find("cases")->items()) {
        Json ctx = base;
        if (const Json* extra = c.find("ctx")) {
            for (const auto& [k, v] : extra->members()) ctx.set(k, v);
        }
        bool refused = false;
        std::string d = golden::compare(c.find("template")->str(), ctx, c.find("env")->str(), c, refused);
        if (refused) ++refused_n;
        if (d.empty()) {
            ++pass;
            continue;
        }
        if (refused && golden::refusal_allowed("features", c.find("id")->int_or(-1))) continue;
        ++fail;
        std::fprintf(stderr, "  feature #%lld %s [%s]\n    %s\n", static_cast<long long>(c.find("id")->int_or(-1)),
                     c.find("template")->str().substr(0, 160).c_str(), c.find("env")->str().c_str(), d.c_str());
    }
    std::fprintf(stderr, "  features: %d match, %d refused, %d differ\n", pass, refused_n, fail);
    CHECK_EQ(fail, 0);
}

TEST(jinja_golden_models) {
    Json doc = golden::load("models.json");
    REQUIRE(doc.find("cases") != nullptr);
    const Json& templates = *doc.find("templates");
    const Json& contexts = *doc.find("contexts");
    int pass = 0, refused_n = 0, fail = 0, idx = -1;
    for (const Json& c : doc.find("cases")->items()) {
        ++idx;
        const Json* t = templates.find(c.find("t")->str());
        const Json* ctx = contexts.find(c.find("ctx")->str());
        REQUIRE(t != nullptr && ctx != nullptr);
        bool refused = false;
        std::string d = golden::compare(t->find("template")->str(), *ctx, c.find("env")->str(), c, refused);
        if (refused) ++refused_n;
        if (d.empty()) {
            ++pass;
            continue;
        }
        ++fail;
        if (fail <= 40)
            std::fprintf(stderr, "  model case %d template %s ctx %s [%s]\n    %s\n", idx, c.find("t")->str().c_str(),
                         c.find("ctx")->str().c_str(), c.find("env")->str().c_str(), d.c_str());
    }
    std::fprintf(stderr, "  models: %d match, %d refused, %d differ\n", pass, refused_n, fail);
    CHECK_EQ(fail, 0);
}
