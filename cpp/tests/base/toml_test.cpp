// Tests of astrala::toml (reference: Python tomllib; golden corpus tests/base/corpus/ incl. astrala.example.toml).
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

#include "astrala/base/toml.hpp"
#include "test.hpp"

using astrala::Json;

namespace {
std::string slurp(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
Json T(std::string_view s) {
    auto r = astrala::toml::parse(s);
    if (!r) return Json(std::string("<<error: ") + r.error().message + ">>");
    return *r;
}
}   // namespace

TEST(toml_config_shapes) {
    auto j = T(R"(# Astrala configuration
mode = "server"

[server]
host = "0.0.0.0"          # comment
port = 8443
public_url = "https://ai.example.com"
trusted_proxies = ["127.0.0.1", "10.0.0.0/8"]
max_body_mb = 25

[auth]
admins = ["boss@example.com"]
allowed_email_domains = []

[[auth.oidc]]
id = "entra"
preset = "entra"
client_secret_env = "ASTRALA_OIDC_SECRET"
scopes = ["openid", "email"]

[[auth.oidc]]
id = "google"
preset = "google"

[branding]
name = "Astrala"
accent = "#4f46e5"
)");
    CHECK_EQ(j["mode"].str(), "server");
    CHECK_EQ(j.at_path({"server", "port"}).int_or(0), 8443);
    CHECK_EQ(j.at_path({"server", "trusted_proxies"})[1].str(), "10.0.0.0/8");
    CHECK_EQ(j.at_path({"auth", "oidc"}).size(), 2u);
    CHECK_EQ(j.at_path({"auth", "oidc"})[1]["id"].str(), "google");
    CHECK(j.at_path({"auth", "allowed_email_domains"}).is_array());
    CHECK_EQ(j.at_path({"branding", "accent"}).str(), "#4f46e5");
}

TEST(toml_datetimes_kept_as_strings) {
    auto j = T("odt1 = 1979-05-27T07:32:00Z\nodt2 = 1979-05-27T00:32:00-07:00\nodt3 = 1979-05-27T00:32:00.999999-07:00\n"
               "odt4 = 1979-05-27 07:32:00Z\nldt1 = 1979-05-27T07:32:00\nld1 = 1979-05-27\nlt1 = 07:32:00\n"
               "lt2 = 00:32:00.999999\narr = [1979-05-27, 07:32:00]\n");
    CHECK_EQ(j["odt1"].str(), "1979-05-27T07:32:00Z");
    CHECK_EQ(j["odt3"].str(), "1979-05-27T00:32:00.999999-07:00");
    CHECK_EQ(j["odt4"].str(), "1979-05-27 07:32:00Z");
    CHECK_EQ(j["ldt1"].str(), "1979-05-27T07:32:00");
    CHECK_EQ(j["ld1"].str(), "1979-05-27");
    CHECK_EQ(j["lt1"].str(), "07:32:00");
    CHECK_EQ(j["lt2"].str(), "00:32:00.999999");
    CHECK_EQ(j["arr"][1].str(), "07:32:00");
    for (const char* bad : {"d = 1979-02-30\n", "d = 1979-13-01\n", "d = 1979-05-27T25:00:00\n", "d = 07:60:00\n",
                            "d = 1979-05-27T07:32\n", "d = 1979-05-27T07:32:00+25:00\n", "d = 1979-05-27X07:32:00\n",
                            "d = 1979-05-27T07:32:00.\n"}) {
        CHECK(!astrala::toml::parse(bad));
    }
    CHECK(astrala::toml::parse("d = 2024-02-29\n").has_value());
}

TEST(toml_errors_have_line_numbers) {
    auto r = astrala::toml::parse("a = 1\nb = 2\nc = = 3\n");
    REQUIRE(!r);
    CHECK_EQ(r.error().code, "parse");
    CHECK(r.error().message.starts_with("line 3, column 5:"));
    auto d = astrala::toml::parse("a = 1\n\n[t]\na = 1\na = 2\n");
    REQUIRE(!d);
    CHECK(d.error().message.starts_with("line 5"));
    CHECK(d.error().message.find("duplicate key 'a'") != std::string::npos);
    CHECK(!astrala::toml::parse("a = \"\xFF\"\n"));
    CHECK_EQ(T("hex = 0x7FFFFFFFFFFFFFFF").at_path({"hex"}).int_or(0), 9223372036854775807);
    CHECK(!astrala::toml::parse("hex = 0x8000000000000000"));
    CHECK(!astrala::toml::parse("f = 1e400"));
}

TEST(toml_limits_and_hostile_input) {
    std::string deep = "a = ";
    for (int i = 0; i < 100; ++i) deep += "[";
    CHECK(!astrala::toml::parse(deep));
    std::string deep_inline = "a = ";
    for (int i = 0; i < 100; ++i) deep_inline += "{b=";
    CHECK(!astrala::toml::parse(deep_inline));
    std::string long_key = "a";
    for (int i = 0; i < 100; ++i) long_key += ".a";
    CHECK(!astrala::toml::parse(long_key + " = 1"));
    CHECK(!astrala::toml::parse("[" + long_key + "]"));
    std::string many;
    for (int i = 0; i < 20000; ++i) many += std::format("k{} = {}\n", i, i);
    auto m = astrala::toml::parse(many);
    REQUIRE(m.has_value());
    CHECK_EQ(m->size(), 20000u);
    CHECK(!astrala::toml::parse(std::string("a = \"x\0y\"", 9)));
    const std::string doc =
        "title = \"x\"\n[a]\nb = [1, 2.5, \"s\", {c = true}]\n[[t]]\nd = '''lit'''\ne = \"\"\"ml\\\n  x\"\"\"\n"
        "f = 1979-05-27T07:32:00Z\ng.h = 0xff\n";
    REQUIRE(astrala::toml::parse(doc).has_value());
    for (std::size_t n = 0; n < doc.size(); ++n) (void)astrala::toml::parse(doc.substr(0, n));
    std::mt19937 rng(77);
    int ok = 0;
    constexpr int kIterations = 6000;
    for (int it = 0; it < kIterations; ++it) {
        std::string s = doc;
        const int edits = 1 + static_cast<int>(rng() % 4);
        for (int e = 0; e < edits && !s.empty(); ++e) {
            const std::size_t at = rng() % s.size();
            switch (rng() % 4) {
                case 0: s[at] = static_cast<char>(rng() & 0xFF); break;
                case 1: s.insert(s.begin() + static_cast<std::ptrdiff_t>(at), "[]{}\"'=.,#\n_0x+-:"[rng() % 17]); break;
                case 2: s.erase(at, 1); break;
                default: s[at] = "[]{}\"'=.,#\n_0x+-:"[rng() % 17]; break;
            }
        }
        auto r = astrala::toml::parse(s);
        if (r) {
            ++ok;
            CHECK(r->is_object());
        }
    }
    CHECK(ok > 0);
}

TEST(toml_python_corpus) {
    const std::filesystem::path dir = std::filesystem::path(ASTRALA_BASE_CORPUS) / "toml";
    if (!std::filesystem::exists(dir)) {
        ::astrala::test::report("golden corpus missing:", "toml corpus", std::source_location::current());
        return;
    }
    int compared = 0;
    for (int i = 0;; ++i) {
        const auto base = dir / std::format("{:03}", i);
        if (!std::filesystem::exists(base.string() + ".toml")) break;
        const std::string doc = slurp(base.string() + ".toml");
        auto r = astrala::toml::parse(doc);
        // Intentional difference: TOML 1.0 requires an error for integers outside int64; tomllib keeps big ints.
        if (doc == "int = 9223372036854775808\n") {
            CHECK(!r);
            ++compared;
            continue;
        }
        if (std::filesystem::exists(base.string() + ".error")) {
            if (r) std::fputs(std::format("  toml {:03}: accepted, tomllib refuses\n", i).c_str(), stderr);
            CHECK(!r);
        } else {
            if (!r) std::fputs(std::format("  toml {:03}: refused ({}), tomllib accepts\n", i, r.error().message).c_str(), stderr);
            REQUIRE(r.has_value());
            const std::string want = slurp(base.string() + ".json");
            if (r->dump() != want) std::fputs(std::format("  toml {:03} differs\n", i).c_str(), stderr);
            CHECK_EQ(r->dump(), want);
        }
        ++compared;
    }
    CHECK(compared >= 70);
}
