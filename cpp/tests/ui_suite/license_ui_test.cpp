// Port of tests/ui/test_ui_license.py (Playwright) onto the C++ CDP kit (uikit.hpp): Settings -> Licence in local
// mode with a throwaway P-256 key given through ASTRALA_LICENSE_KEYS_FILE (required: true), and a build without one.
// Licences are signed here with the crypto library exactly as tools/dev_license.py signed them (canonical JSON
// payload, low-S DER ECDSA-P256-SHA256, the "ASTRALA-LICENSE-1." envelope; same code as
// cpp/tests/integration_suite/test_license_server.cpp).
// Deliberate differences: "dialog[open], .dialog, [role=dialog]" .last is found with a script; screenshots go to the
// suite's scratch folder.
#ifdef UI_HAVE_KIT
#include <algorithm>
#include <array>
#include <cstdlib>
#include <ctime>

#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/crypto/signature.hpp"
#include "ui2_support.hpp"

using namespace ui2;
namespace crypto = astrala::crypto;

namespace {

std::int64_t now() { return static_cast<std::int64_t>(std::time(nullptr)); }

crypto::EcPrivateKey new_key() {
    auto k = crypto::EcPrivateKey::generate_p256();
    if (!k) throw std::runtime_error("P-256 key generation failed");
    return std::move(*k);
}

crypto::EcPrivateKey& PRIV() {
    static crypto::EcPrivateKey k = new_key();
    return k;
}

std::string key_id_of(const crypto::EcPrivateKey& k) {
    auto der = k.public_key()->spki_der();
    if (!der) throw std::runtime_error("spki der");
    const auto d = crypto::sha256(crypto::ByteView(*der));
    return crypto::codec::hex_encode(crypto::ByteView(d.data(), d.size())).substr(0, 16);
}

void der_int(std::vector<std::uint8_t>& out, const std::array<std::uint8_t, 32>& v) {
    std::size_t i = 0;
    while (i < 31 && v[i] == 0) ++i;
    std::vector<std::uint8_t> body(v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
    if ((body[0] & 0x80U) != 0) body.insert(body.begin(), 0);
    out.push_back(0x02);
    out.push_back(static_cast<std::uint8_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
}

// Low-S DER ECDSA-P256-SHA256 (dev_license.sign_envelope: s = min(s, N - s)), base64url.
std::string sign_low_s(const crypto::EcPrivateKey& k, std::string_view message) {
    static constexpr std::array<std::uint8_t, 32> N{0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF,
                                                    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xBC, 0xE6, 0xFA, 0xAD, 0xA7, 0x17,
                                                    0x9E, 0x84, 0xF3, 0xB9, 0xCA, 0xC2, 0xFC, 0x63, 0x25, 0x51};
    auto raw = k.sign_ecdsa_sha256_raw(crypto::as_bytes(message));
    if (!raw || raw->size() != 64) throw std::runtime_error("sign");
    std::array<std::uint8_t, 32> r{}, s{};
    for (std::size_t i = 0; i < 32; ++i) {
        r[i] = static_cast<std::uint8_t>((*raw)[i]);
        s[i] = static_cast<std::uint8_t>((*raw)[32 + i]);
    }
    std::array<std::uint8_t, 32> half{};
    unsigned carry = 0;
    for (std::size_t i = 0; i < 32; ++i) {
        const unsigned cur = (carry << 8U) | N[i];
        half[i] = static_cast<std::uint8_t>(cur >> 1U);
        carry = cur & 1U;
    }
    if (std::ranges::lexicographical_compare(half, s)) {
        int borrow = 0;
        for (int i = 31; i >= 0; --i) {
            const auto u = static_cast<std::size_t>(i);
            int d = static_cast<int>(N[u]) - s[u] - borrow;
            borrow = d < 0 ? 1 : 0;
            if (d < 0) d += 256;
            s[u] = static_cast<std::uint8_t>(d);
        }
    }
    std::vector<std::uint8_t> body;
    der_int(body, r);
    der_int(body, s);
    std::vector<std::uint8_t> der{0x30, static_cast<std::uint8_t>(body.size())};
    der.insert(der.end(), body.begin(), body.end());
    return crypto::codec::base64url_encode(std::as_bytes(std::span(der)));
}

std::string uuid4() {
    std::array<std::uint8_t, 16> r{};
    arc4random_buf(r.data(), r.size());
    r[6] = static_cast<std::uint8_t>((r[6] & 0x0FU) | 0x40U);
    r[8] = static_cast<std::uint8_t>((r[8] & 0x3FU) | 0x80U);
    const std::string h = crypto::codec::hex_encode(std::as_bytes(std::span(r)));
    return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) + "-" + h.substr(20);
}

// D.issue(private_key, name=..., company=..., edition=..., seats=..., note=...)
std::string issue(const crypto::EcPrivateKey& k, std::string_view name, std::string_view company = {}, std::string_view edition = "personal",
                  std::int64_t seats = 1, std::string_view note = {}) {
    const auto t = now();
    Json customer = Json::object({{"name", name}});
    if (!company.empty()) customer.set("company", company);
    Json p = Json::object({{"v", 1}, {"id", uuid4()}, {"product", "astrala"}, {"key_id", key_id_of(k)}, {"customer", customer},
                           {"edition", edition}, {"seats", seats}, {"features", Json::array()}, {"issued", t}, {"not_before", t},
                           {"expires", nullptr}, {"updates_until", nullptr}, {"machine", nullptr}, {"trial", false}});
    if (!note.empty()) p.set("note", note);
    const std::string payload = crypto::codec::base64url_encode(crypto::as_bytes(p.canonical()));
    const std::string signed_part = "ASTRALA-LICENSE-1." + payload;
    return signed_part + "." + sign_low_s(k, signed_part);
}

// D.keys_file([PRIV], required=True)
Json keys_file(const crypto::EcPrivateKey& k) {
    auto pem = k.public_key()->spki_pem();
    if (!pem) throw std::runtime_error("spki pem");
    return Json::object({{"_comment", "THROWAWAY developer keys of the UI test. Never ship these."}, {"required", true}, {"released", nullptr},
                         {"keys", Json(Json::Array{Json::object({{"key_id", key_id_of(k)}, {"public_key_pem", *pem}, {"retired_after", nullptr}})})}});
}

struct LicWorld {
    fs::path keys = [] {
        const fs::path f = scratch_root() / "license-ui-keys" / "license_keys.json";
        write_text(f, keys_file(PRIV()).dump());
        return f;
    }();
    Local l{"license-ui", Json::object({{"preload_on_open", false}}), Json(), {"ASTRALA_LICENSE_KEYS_FILE=" + keys.string()}};
    bool ok = l.start();
};

LicWorld& lic_world() {
    static LicWorld w;
    return w;
}

void open_section(Browser& b, const std::string& base, int width, std::string_view scheme, bool watch) {
    REQUIRE(b.new_page({.width = width, .height = 900, .scheme = std::string(scheme), .nosplash_script = false}));
    REQUIRE(b.goto_url(base + "/?nosplash#/chat"));
    REQUIRE(b.wait_visible("#page-chat:not([hidden])"));
    if (watch) (void)b.eval("import('/static/js/settings/license.js').then((m) => m.watch())");
    (void)b.eval("import('/static/js/app.js').then((m) => m.openSettings('license'))");
    REQUIRE(b.wait_visible(".lic-sec .lic-status"));
}

std::string alert_text(Browser& b) { return b.inner_text(".lic-sec .lic-install [role=alert]"); }

void section_install_and_remove(int width, std::string_view scheme) {
    LicWorld& w = lic_world();
    REQUIRE(w.ok);
    (void)http(w.l.srv.port(), "DELETE", "/api/license", {}, {}, 10s);
    Browser b;
    REQUIRE(b.ok());
    open_section(b, w.l.srv.base(), width, scheme, true);
    CHECK_EQ(b.inner_text(".settings-pane h3.title-l"), std::string("Licence"));
    CHECK(b.inner_text(".lic-sec .lic-status").contains("Trial: 14 days left."));
    CHECK_EQ(b.inner_text(".lic-sec .lic-chip"), std::string("Trial"));
    CHECK(b.wait_js("(document.querySelector('#lic-global')?.innerText || '').includes('Trial: 14 days left.')", 5s));   // the admin banner
    CHECK_EQ(b.inner_text(".lic-sec .lic-code").size(), std::size_t{64});
    CHECK(uikit::count_is([&] { return b.count_role("button", "Copy the machine code", false, ".lic-sec"); }, 1));
    // a bad licence: plain-language error
    CHECK(b.fill(".lic-sec .lic-paste", "ASTRALA-LICENSE-1.nope.nope"));
    CHECK(b.click_role("button", "Install", false, ".lic-sec"));
    REQUIRE(b.wait_visible(".lic-sec .lic-install [role=alert]"));
    CHECK(alert_text(b).contains("not a valid Astrala licence"));
    // a good one
    CHECK(b.fill(".lic-sec .lic-paste", issue(PRIV(), "Ann Example", "Example Ltd", "team", 3, "Line one\nline two")));
    CHECK(b.click_role("button", "Install", false, ".lic-sec"));
    REQUIRE(b.wait_visible(".lic-sec .lic-details"));
    const std::string details = b.inner_text(".lic-sec .lic-details");
    CHECK(details.contains("Ann Example") && details.contains("Example Ltd") && details.contains("No end date") && details.contains("All versions"));
    CHECK(b.inner_text(".lic-sec .lic-status").contains("Licensed: Team edition."));
    CHECK_EQ(b.inner_text(".lic-sec .lic-chip"), std::string("Licensed"));
    (void)b.screenshot(shot(std::format("license-{}-{}.png", width, scheme)));
    // a bad one (another key) does not replace it
    const crypto::EcPrivateKey other = new_key();
    CHECK(b.fill(".lic-sec .lic-paste", issue(other, "Mallory")));
    CHECK(b.click_role("button", "Install", false, ".lic-sec"));
    CHECK(b.wait_js("(document.querySelector('.lic-sec .lic-install [role=alert]')?.innerText || '').includes('not issued for this build')", 10s));
    CHECK(b.inner_text(".lic-sec .lic-details").contains("Ann Example"));
    // remove, with confirmation
    CHECK(b.click_role("button", "Remove licence", false, ".lic-sec"));
    CHECK(b.click_js("(() => { const d = [...document.querySelectorAll('dialog[open], .dialog, [role=dialog]')].pop();"
                     " return d && [...d.querySelectorAll('button')].find((x) => x.innerText.trim() === 'Remove'); })()"));
    CHECK(b.wait_js("[...document.querySelectorAll('.lic-sec .lic-chip')].some((e) => e.innerText.trim() === 'Trial')"));
    CHECK(uikit::count_is([&] { return b.count(".lic-sec .lic-details"); }, 0));
    CHECK(no_horizontal_overflow(b));
    const auto errors = b.errors();
    std::vector<std::string> unexpected;
    int expected = 0;   // the two refused licences (the browser logs them)
    for (const auto& e : errors) {
        if (e.contains("status of 400")) ++expected;
        else unexpected.push_back(e);
    }
    CHECK_EQ(expected, 2);
    CHECK(report(unexpected));
}

}   // namespace

TEST(ui_license_test_section_install_and_remove_1280_light) { section_install_and_remove(1280, "light"); }
TEST(ui_license_test_section_install_and_remove_390_dark) { section_install_and_remove(390, "dark"); }

TEST(ui_license_test_source_build_says_not_enforced) {
    Local l("license-ui-src", Json::object({{"preload_on_open", false}}));
    REQUIRE(l.start());
    Browser b;
    REQUIRE(b.ok());
    open_section(b, l.srv.base(), 1280, "light", false);
    CHECK(b.inner_text(".lic-sec").contains("Licensing is not enforced in this build."));
    CHECK(uikit::count_is([&] { return b.count(".lic-sec .lic-install"); }, 0));
    CHECK(uikit::count_is([&] { return b.count(".lic-sec .lic-chip"); }, 0));
    CHECK(report(b.errors()));
}
#endif
