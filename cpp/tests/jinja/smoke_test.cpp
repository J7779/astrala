// Smoke tests of astrala_jinja (the golden comparisons are in golden_test.cpp).
#include "astrala/jinja/template.hpp"
#include "test.hpp"

using astrala::Json;
namespace jj = astrala::jinja;

TEST(jinja_smoke_chatml) {
    auto ctx = Json::parse(R"({"messages":[{"role":"user","content":"hi"}],"add_generation_prompt":true})");
    REQUIRE(ctx.has_value());
    auto r = jj::render("{% for m in messages %}<|im_start|>{{ m.role }}\n{{ m['content'] }}<|im_end|>\n{% endfor %}"
                        "{% if add_generation_prompt %}<|im_start|>assistant\n{% endif %}", *ctx);
    REQUIRE(r.has_value());
    CHECK_EQ(*r, std::string("<|im_start|>user\nhi<|im_end|>\n<|im_start|>assistant\n"));
}
