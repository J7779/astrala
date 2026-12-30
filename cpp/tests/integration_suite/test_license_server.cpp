// Port of tests/integration/test_license_server.py (slice I3).
//
// Licensing on real harness servers with a throwaway key (ASTRALA_LICENSE_KEYS_FILE, required: true): trial running,
// trial expired -> 402 on every choke point and 200 on the allow-list, install a valid licence -> works, an expired /
// wrong-machine licence (POST refused; dropped in as astrala.lic -> blocked), a bad licence never replaces a good one,
// server mode (roles on each route, seats: account creation / re-enabling refused, over_seats keeps existing accounts
// working, a non-admin's 402 body carries no licence details), and a source build (required: false) is unaffected.
//
// tools/dev_license.py (issue, keys_file, revocations) and astrala.license (machine_code, this_machine_code) are
// re-implemented below on astrala_crypto (Security.framework P-256) and Json::canonical(), byte for byte the v1
// envelope: prefix + b64url(canonical JSON) + "." + b64url(low-S DER ECDSA-P256-SHA256).
#include <algorithm>
#include <array>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/hash.hpp"
#include "astrala/crypto/signature.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "kit/kit.hpp"

using namespace astrala::kit;
namespace crypto = astrala::crypto;

namespace {

constexpr std::string_view OTHER_HW = "00000000-1111-2222-3333-444444444444";
constexpr std::string_view PREFIX = "ASTRALA-LICENSE-1.";
constexpr std::string_view REVOKED_PREFIX = "ASTRALA-REVOKED-1.";
constexpr std::string_view MACHINE_SALT = "astrala-machine-v1:";

const Json& HI() {
    static const Json hi = J(R"([{"role": "user", "content": "hello"}])");
    return hi;
}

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

std::string public_pem(const crypto::EcPrivateKey& k) {
    auto pub = k.public_key();
    if (!pub) throw std::runtime_error("public key");
    auto pem = pub->spki_pem();
    if (!pem) throw std::runtime_error("spki pem");
    return *pem;
}

// L.key_id_of: first 16 hex chars of SHA-256 over the SubjectPublicKeyInfo DER.
std::string key_id_of(const crypto::EcPrivateKey& k) {
    auto der = k.public_key()->spki_der();
    if (!der) throw std::runtime_error("spki der");
    const auto d = crypto::sha256(crypto::ByteView(*der));
    return crypto::codec::hex_encode(crypto::ByteView(d.data(), d.size())).substr(0, 16);
}

// L.machine_code
std::string machine_code(std::string_view hw) {
    std::string up(hw);
    std::ranges::transform(up, up.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    return crypto::sha256_hex(std::string(MACHINE_SALT) + up);
}

// L.this_machine_code (None -> "")
std::string this_machine_code() {
    auto u = astrala::proc::hardware_uuid();
    return u ? machine_code(*u) : std::string();
}

// DER INTEGER of a 32-byte big-endian magnitude (minimal, positive).
void der_int(std::vector<std::uint8_t>& out, const std::array<std::uint8_t, 32>& v) {
    std::size_t i = 0;
    while (i < 31 && v[i] == 0) ++i;
    std::vector<std::uint8_t> body(v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
    if (body[0] & 0x80) body.insert(body.begin(), 0);
    out.push_back(0x02);
    out.push_back(static_cast<std::uint8_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
}

// Low-S DER ECDSA-P256-SHA256 signature (dev_license.sign_envelope: s = min(s, N - s)).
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
    // half = N >> 1; if s > half: s = N - s
    std::array<std::uint8_t, 32> half{};
    unsigned carry = 0;
    for (std::size_t i = 0; i < 32; ++i) {
        const unsigned cur = (carry << 8) | N[i];
        half[i] = static_cast<std::uint8_t>(cur >> 1);
        carry = cur & 1;
    }
    if (std::ranges::lexicographical_compare(half, s)) {
        int borrow = 0;
        for (int i = 31; i >= 0; --i) {
            int d = static_cast<int>(N[static_cast<std::size_t>(i)]) - s[static_cast<std::size_t>(i)] - borrow;
            borrow = d < 0 ? 1 : 0;
            if (d < 0) d += 256;
            s[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(d);
        }
    }
    std::vector<std::uint8_t> body;
    der_int(body, r);
    der_int(body, s);
    std::vector<std::uint8_t> der{0x30, static_cast<std::uint8_t>(body.size())};
    der.insert(der.end(), body.begin(), body.end());
    return crypto::codec::base64url_encode(std::as_bytes(std::span(der)));
}

std::string sign_envelope(std::string_view prefix, const Json& payload, const crypto::EcPrivateKey& k) {
    const std::string canon = payload.canonical();
    const std::string p = crypto::codec::base64url_encode(crypto::as_bytes(canon));
    const std::string signed_part = std::string(prefix) + p;
    return signed_part + "." + sign_low_s(k, signed_part);
}

std::string uuid4() {
    const std::string h = uuid_hex();
    return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) + "-" + h.substr(20);
}

// D.keys_file
Json keys_file_json(const crypto::EcPrivateKey& k, bool required) {
    return obj({{"_comment", "THROWAWAY developer keys from tools/dev_license.py. Never ship these."},
                {"required", required},
                {"released", nullptr},
                {"keys", arr({obj({{"key_id", key_id_of(k)}, {"public_key_pem", public_pem(k)}, {"retired_after", nullptr}})})}});
}

struct IssueOpts {
    std::string name = "Ann Example";
    std::optional<std::string> email, company;
    std::string edition = "personal";
    std::int64_t seats = 1;
    std::optional<std::int64_t> issued, not_before, expires;
    std::optional<std::string> machine;
};

// D.issue(private_key, **kw)
std::string d_issue(const crypto::EcPrivateKey& k, const IssueOpts& o) {
    const auto t = now();
    Json customer = obj({{"name", o.name}});
    if (o.email) customer.set("email", *o.email);
    if (o.company) customer.set("company", *o.company);
    Json p = obj({{"v", 1}, {"id", uuid4()}, {"product", "astrala"}, {"key_id", key_id_of(k)}, {"customer", customer},
                  {"edition", o.edition}, {"seats", o.seats}, {"features", Json::array()},
                  {"issued", o.issued.value_or(t)}, {"not_before", o.not_before.value_or(t)},
                  {"expires", o.expires ? Json(*o.expires) : Json()}, {"updates_until", nullptr},
                  {"machine", o.machine ? Json(*o.machine) : Json()}, {"trial", false}});
    return sign_envelope(PREFIX, p, k);
}

// issue(**kw) of the test: name "Ann Example", issued / not_before a minute ago unless given.
std::string issue(IssueOpts o = {}) {
    if (!o.issued) o.issued = now() - 60;
    if (!o.not_before) o.not_before = now() - 60;
    return d_issue(PRIV(), o);
}

// D.revocations
std::string revocations(const std::vector<std::string>& lids, std::optional<std::int64_t> issued = std::nullopt) {
    const auto t = now();
    Json revoked = Json::array();
    for (const auto& i : lids) revoked.push_back(obj({{"id", i}, {"reason", "revoked"}, {"at", t}}));
    Json payload = obj({{"v", 1}, {"key_id", key_id_of(PRIV())}, {"issued", issued.value_or(t)}, {"revoked", revoked}});
    return sign_envelope(REVOKED_PREFIX, payload, PRIV());
}

struct FakesFx {
    Fakes f;
    ~FakesFx() { f.shutdown(); }
};
const std::map<std::string, std::uint16_t>& fakes() {
    return fixture<FakesFx>("fakes", [] {
               auto x = std::make_shared<FakesFx>();
               x->f = start_fakes();
               return x;
           }).f.ports;
}

// tmp_path_factory.mktemp("license-keys"): outside the repository, as pytest's tmp dirs are.
struct KeysDir {
    stdfs::path dir, file;
    ~KeysDir() {
        std::error_code ec;
        stdfs::remove_all(dir, ec);
    }
};
const stdfs::path& keys_file() {
    return fixture<KeysDir>("keys_file", [] {
               auto k = std::make_shared<KeysDir>();
               std::string tmpl = (stdfs::temp_directory_path() / "license-keys-XXXXXX").string();
               if (mkdtemp(tmpl.data()) == nullptr) throw std::runtime_error("mkdtemp");
               k->dir = stdfs::canonical(tmpl);
               const auto root = stdfs::canonical(repo_root());
               ASSERT_MSG(!k->dir.string().starts_with(root.string() + "/"), k->dir.string());
               k->file = k->dir / "license_keys.json";
               write_file(k->file, dumps(keys_file_json(PRIV(), true)));
               return k;
           }).file;
}

std::pair<int, std::string> chat_status(Client& c) {
    auto r = c.http().post("/api/chat", {.json = obj({{"request_id", uuid_hex()}, {"messages", HI()}, {"model", std::string(FAKE)}})});
    return {r.status_code, r.text};
}

struct Local {
    std::unique_ptr<Server> srv;
    std::unique_ptr<Client> c;
};
Local local(std::string_view name, std::vector<std::pair<std::string, std::string>> env) {
    auto data = make_data(name, {.settings = obj({{"default_model", std::string(FAKE)}}),
                                 .providers = fake_provider_config(fakes()), .lfm = false});
    Local l;
    l.srv = std::make_unique<Server>(data, ServerOptions{.env = std::move(env)});
    l.srv->start();
    l.c = std::make_unique<Client>(l.srv->base());
    return l;
}

struct Work {
    std::string method, path;
    std::optional<Json> body;
};
const std::vector<Work>& WORK() {
    static const std::vector<Work> w = [] {
        const std::string f(FAKE);
        const Json hi = HI();
        return std::vector<Work>{
            {"POST", "/api/chat", obj({{"messages", hi}})}, {"POST", "/api/compact", obj({{"messages", hi}})},
            {"POST", "/v1/chat/completions", obj({{"model", f}, {"messages", hi}})}, {"GET", "/v1/models", std::nullopt},
            {"POST", "/v1/messages", obj({{"model", f}, {"messages", hi}, {"max_tokens", 5}})},
            {"POST", "/v1/embeddings", obj({{"input", "x"}})},
            {"POST", "/v1/mcp", J(R"({"jsonrpc": "2.0", "id": 1, "method": "tools/list"})")},
            {"POST", "/v1/images/generations", obj({{"prompt", "x"}})},
            {"POST", "/ollama/api/chat", obj({{"model", f}, {"messages", hi}})}, {"GET", "/ollama/api/tags", std::nullopt},
            {"POST", "/api/imagegen/jobs", obj({{"prompt", "x"}})}, {"POST", "/api/videogen/jobs", obj({{"prompt", "x"}})},
            {"POST", "/api/threed/jobs", obj({{"prompt", "x"}})}, {"POST", "/api/audiogen/jobs", obj({{"prompt", "x"}})},
            {"POST", "/api/runs", obj({{"prompt", "x"}})}, {"POST", "/api/actions/triggers/t1/run", Json::object()},
            {"POST", "/api/pub/session", Json::object()}, {"GET", "/api/pub/agent", std::nullopt},
            {"GET", "/a/some-agent", std::nullopt}, {"GET", "/embed/some-agent", std::nullopt},
            {"POST", "/api/agents", obj({{"name", "x"}})}, {"POST", "/api/models/load", obj({{"model", f}})},
            {"POST", "/api/kb/new", Json::object()}, {"POST", "/api/mcp", Json::object()},
            {"OPTIONS", "/v1/chat/completions", std::nullopt},
        };
    }();
    return w;
}
const std::vector<std::pair<std::string, std::string>> OPEN{
    {"GET", "/"}, {"GET", "/healthz"}, {"GET", "/readyz"}, {"GET", "/api/license"}, {"GET", "/api/status"},
    {"GET", "/api/chats"}, {"GET", "/api/settings"}, {"GET", "/static/js/core.js"}, {"GET", "/api/license/machine"},
    {"GET", "/api/me"}, {"GET", "/api/models"}, {"GET", "/api/export/sessions?format=json"}};

void assert_blocked(Client& c, const std::string& state) {
    for (const auto& [method, path, body] : WORK()) {
        RequestOptions o;
        if (body) o.json = *body;
        auto r = c.http().request(method, path, o);
        ASSERT_MSG(r.status_code == 402, std::format("{} {} {} {}", method, path, r.status_code, r.text.substr(0, 200)));
        const Json j = r.json();
        ASSERT_MSG(j["detail"].truthy() && j["license"]["state"] == Json(state) && j["license"]["blocked"].truthy(), path);
    }
    for (const auto& [method, path] : OPEN) {
        RequestOptions o;
        if (path == "/") o.headers = {{"accept", "text/html"}};
        auto r = c.http().request(method, path, o);
        ASSERT_MSG(r.status_code == 200, std::format("{} {} {} {}", method, path, r.status_code, r.text.substr(0, 200)));
    }
    CHECK_EQ(c.http().put("/api/settings", {.json = J(R"({"theme": "dark"})")}).status_code, 200);
}

Json wait_state(Client& c, const std::string& want, double timeout = 10.0) {
    const double t0 = wall_s();
    while (true) {
        Json st = c.get("/api/license");
        if (st["state"] == Json(want) || wall_s() - t0 > timeout) return st;
        sleep_s(0.3);
    }
}

unsigned mode_of(const stdfs::path& p) {
#if ASTRALA_WINDOWS   // the access list read back as mode bits
    return static_cast<unsigned>(astrala::fs::get_mode(p).value_or(0777)) & 0777U;
#else
    return static_cast<unsigned>(stdfs::status(p).permissions()) & 0777U;
#endif
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

std::set<std::string> key_set(const Json& o) {
    std::set<std::string> s;
    for (const auto& [k, v] : o.members()) s.insert(k);
    return s;
}

std::string chat_text(Client& c) { return c.chat(HI(), obj({{"model", std::string(FAKE)}})).text; }

struct StopServer {
    Server& s;
    ~StopServer() { s.stop(); }
};

}   // namespace

// ------------------------------------------------------------------ local mode

TEST(test_trial_running_install_and_remove) {
    auto [srv, c] = local("license-trial", {{"ASTRALA_LICENSE_KEYS_FILE", keys_file().string()}});
    StopServer stop{*srv};
    Json st = c->get("/api/license");
    CHECK(st["required"].truthy() && st["state"] == Json("trial") && st["trial_days_left"] == Json(14) && !st["blocked"].truthy());
    CHECK(st["banners"].truthy() && st["banners"][0]["text"].str().contains("14 days left"));
    CHECK(!chat_text(*c).empty());   // works during the trial
    const std::string good = issue({.email = "ann@example.com", .company = "Ex", .edition = "team", .seats = 3});
    st = c->post("/api/license", obj({{"text", good + "\n"}}));
    CHECK(st["state"] == Json("licensed") && st["edition"] == Json("team") &&
          st["license"]["customer"]["name"] == Json("Ann Example"));
    const auto f = srv->data() / "astrala.lic";
    CHECK(mode_of(f) == 0600 && trim(read_file(f)) == good);
    auto other = new_key();
    const std::vector<std::pair<std::string, std::string>> bads{
        {d_issue(other, {.name = "X"}), "unknown_key"},
        {issue({.not_before = now() - 100, .expires = now() - 1}), "expired"},
        {issue({.machine = machine_code(OTHER_HW)}), "wrong_machine"},
        {good.substr(0, good.size() - 3) + (!good.ends_with("AAA") ? "AAA" : "BBB"), "bad_signature"},
        {"hello", "malformed"},
        {std::string(9000, 'A'), "too_large"}};
    for (const auto& [bad, code] : bads) {
        auto r = c->http().post("/api/license", {.json = obj({{"text", bad}})});
        ASSERT_MSG(r.status_code == 400 && r.json()["code"] == Json(code), std::format("{} {}", code, r.text));
        CHECK_EQ(trim(read_file(f)), good);   // a bad one never replaces the good one
    }
    CHECK_EQ(c->http().post("/api/license", {.content = "{not json"}).status_code, 400);
    CHECK_EQ(c->http().post("/api/license", {.json = obj({{"text", std::string(1'700'000, 'x')}})}).status_code, 413);
    CHECK(!chat_text(*c).empty());
    // a revocation list for this licence turns it invalid; an older list cannot replace a newer one
    const std::string lid = c->get("/api/license")["license"]["id"].str();
    CHECK_EQ(c->post("/api/license", obj({{"text", revocations({lid})}}))["kind"], Json("revocations"));
    st = c->get("/api/license");
    CHECK(st["state"] == Json("invalid") && st["reason"] == Json("revoked"));
    auto r = c->http().post("/api/license", {.json = obj({{"text", revocations({}, 1)}})});
    CHECK_EQ(r.status_code, 400);
    // replay protection: removing the file or dropping in an older list does not un-revoke
    stdfs::remove(srv->data() / "astrala.revoked");
    CHECK_EQ(wait_state(*c, "licensed", 4)["reason"], Json("revoked"));
    write_file(srv->data() / "astrala.revoked", revocations({}, 5));
    st = wait_state(*c, "licensed", 4);
    CHECK(st["reason"] == Json("revoked") && st["revocation_error"] == Json("older_list_ignored"));
    stdfs::remove(srv->data() / "astrala.revoked");
    st = c->del("/api/license");
    CHECK(st["removed"].truthy() && st["state"] == Json("trial") && !stdfs::exists(f));
    const std::string here = this_machine_code();
    CHECK_EQ(c->get("/api/license/machine")["machine_code"], here.empty() ? Json() : Json(here));
}

TEST(test_trial_expired_blocks_then_licence_unblocks) {
    auto [srv, c] = local("license-expired", {{"ASTRALA_LICENSE_KEYS_FILE", keys_file().string()},
                                              {"ASTRALA_LICENSE_TRIAL_DAYS", "0"}});
    StopServer stop{*srv};
    Json st = c->get("/api/license");
    CHECK(st["state"] == Json("trial_expired") && st["blocked"].truthy());
    assert_blocked(*c, "trial_expired");
    // install a valid licence: work runs again
    CHECK_EQ(c->post("/api/license", obj({{"text", issue({.seats = 1})}}))["state"], Json("licensed"));
    CHECK(!chat_text(*c).empty());
    CHECK_EQ(c->http().get("/v1/models").status_code, 200);
    // an expired licence dropped in the data folder (the POST would refuse it)
    const auto lic = srv->data() / "astrala.lic";
    write_file(lic, issue({.not_before = now() - 500, .expires = now() - 5}));
    stdfs::permissions(lic, static_cast<stdfs::perms>(0644));
    st = wait_state(*c, "expired");
    CHECK(st["state"] == Json("expired") && st["blocked"].truthy() && st["reason"] == Json("expired"));
    assert_blocked(*c, "expired");
    CHECK_EQ(mode_of(lic), 0600U);   // a dropped-in file is made private
    // a licence for another Mac
    write_file(lic, issue({.machine = machine_code(OTHER_HW)}));
    st = wait_state(*c, "invalid");
    CHECK(st["reason"] == Json("wrong_machine") && st["license"].is_null());
    CHECK_EQ(chat_status(*c).first, 402);
    // bound to this Mac: fine
    const std::string here = this_machine_code();
    if (!here.empty()) {
        CHECK_EQ(c->post("/api/license", obj({{"text", issue({.machine = here})}}))["license"]["machine_ok"], Json(true));
        CHECK_EQ(chat_status(*c).first, 200);
    }
}

TEST(test_source_build_is_unaffected) {
    auto [srv, c] = local("license-source", {{"ASTRALA_LICENSE_TRIAL_DAYS", "0"}});
    StopServer stop{*srv};
    const Json st = c->get("/api/license");
    CHECK(st["required"] == Json(false) && st["message"] == Json("Licensing is not enforced in this build.") &&
          !st["blocked"].truthy());
    CHECK(!chat_text(*c).empty() && c->http().get("/v1/models").status_code == 200);
    auto r = c->http().post("/api/license", {.json = obj({{"text", issue()}})});
    CHECK(r.status_code == 400 && r.json()["detail"].str().contains("no licence keys"));
}

// ------------------------------------------------------------------ server mode

TEST(test_server_mode_roles_and_seats) {
    ServerMode sm("license-srv", fakes());
    sm.server.env().emplace_back("ASTRALA_LICENSE_KEYS_FILE", keys_file().string());
    sm.start();
    const std::set<std::string> PUBLIC_KEYS{"required", "state", "licensed", "edition", "blocked", "message", "admin"};
    const std::string upw(USER_PW);
    // roles on each route
    for (auto* who : {sm.user_a.get(), sm.builder.get()}) {
        const Json st = who->get("/api/license");
        CHECK(key_set(st) == PUBLIC_KEYS && !st["admin"].truthy());
        CHECK_EQ(who->http().post("/api/license", {.json = obj({{"text", issue()}})}).status_code, 403);
        CHECK_EQ(who->http().del("/api/license").status_code, 403);
        CHECK_EQ(who->http().get("/api/license/machine").status_code, 403);
    }
    CHECK_EQ(sm.anon->http().get("/api/license").status_code, 401);
    Json st = sm.admin->get("/api/license");
    CHECK(st["state"] == Json("trial") && st["seats"] == Json(5) && st["seats_used"] == Json(5));
    auto r = sm.admin->r("POST", "/api/admin/users", obj({{"email", "trial6@example.com"}, {"password", upw}, {"role", "user"}}));
    CHECK(r.status_code == 402 && r.text.contains("trial allows 5 accounts"));   // 5 seats during the built-in trial
    // 5 accounts exist (admin + 4); a 5-seat licence is full
    st = sm.admin->post("/api/license", obj({{"text", issue({.edition = "team", .seats = 5})}}));
    CHECK(st["state"] == Json("licensed") && st["seats_used"] == Json(5));
    CHECK_EQ(sm.user_a->get("/api/license"),
             J(R"({"required": true, "state": "licensed", "licensed": true, "edition": "team", "blocked": false,
                   "message": "Licensed: Team edition.", "admin": false})"));
    r = sm.admin->r("POST", "/api/admin/users", obj({{"email", "six@example.com"}, {"password", upw}, {"role", "user"}}));
    CHECK(r.status_code == 402 && r.text.contains("allows 5 accounts"));
    // disable one, then a new account fits, and re-enabling the old one is refused
    const std::string uid_b = sm.user_b->id;
    CHECK_EQ(sm.admin->r("PUT", "/api/admin/users/" + uid_b, J(R"({"disabled": true})")).status_code, 200);
    const int made = sm.admin->r("POST", "/api/admin/users", obj({{"email", "six@example.com"}, {"password", upw}, {"role", "user"}})).status_code;
    CHECK(made == 200 || made == 201);
    r = sm.admin->r("PUT", "/api/admin/users/" + uid_b, J(R"({"disabled": false})"));
    ASSERT_MSG(r.status_code == 402, r.text);
    // over seats: existing accounts keep working, nothing is blocked
    st = sm.admin->post("/api/license", obj({{"text", issue({.seats = 2})}}));
    bool warn = false;
    for (const auto& b : st["banners"].items()) warn = warn || b["kind"] == Json("warn");
    CHECK(st["state"] == Json("over_seats") && !st["blocked"].truthy() && warn);
    CHECK(!sm.user_a->chat(HI(), obj({{"model", std::string(FAKE)}})).text.empty());
    CHECK_EQ(sm.admin->r("POST", "/api/admin/users", obj({{"email", "seven@example.com"}, {"password", upw}})).status_code, 402);
    // an expiring licence: once expired, a non-admin's 402 says nothing about the licence
    (void)sm.admin->post("/api/license", obj({{"text", issue({.seats = 10, .expires = now() + 3})}}));
    sleep_s(4);
    r = sm.user_a->http().post("/api/chat", {.json = obj({{"messages", HI()}, {"model", std::string(FAKE)}})});
    CHECK_EQ(r.status_code, 402);
    const Json j = r.json();
    CHECK(key_set(j["license"]) == PUBLIC_KEYS);
    CHECK(!r.text.contains("Ann") && j["detail"].str().contains("administrator"));
    r = sm.admin->http().post("/api/chat", {.json = obj({{"messages", HI()}, {"model", std::string(FAKE)}})});
    CHECK(r.status_code == 402 && r.json()["license"]["license"].is_null() && r.json()["license"]["reason"] == Json("expired"));
    CHECK_EQ(sm.user_a->http().get("/api/chats").status_code, 200);   // reading still works
    CHECK_EQ(sm.admin->r("POST", "/api/admin/users", obj({{"email", "eight@example.com"}, {"password", upw}})).status_code, 402);
    CHECK_EQ(sm.admin->http().del("/api/license").status_code, 200);   // back to the (still running) trial
    CHECK(!sm.user_a->chat(HI(), obj({{"model", std::string(FAKE)}})).text.empty());
    sm.stop();
}

KIT_MAIN
