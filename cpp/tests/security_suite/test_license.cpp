// Port of tests/security/test_license.py (slice X1). Licensing security: the keys and the `required` switch cannot be
// changed through any settings route or the licence route; the environment overrides are ignored in a bundled app;
// licences signed by an unknown key or with algorithm / encoding confusion tricks are refused; the 402 gate has no
// path-normalisation bypass (raw requests: //, /./, /../, trailing slashes, HEAD/OPTIONS, case, the /v1 and /ollama
// prefixes, published-agent paths); a planted <img onerror> in the licence's customer fields stays inert in the
// browser.
//
// C++ stand-ins: astrala::license (parse_and_verify, the codec) for astrala/license.py, appmgmt::build_key_config and
// appmgmt::gate_allows for astrala/features/license.py, Security.framework (macOS) or OpenSSL (elsewhere) random keys for `cryptography`, and the
// helpers below for tools/dev_license.py (keys_file, make_payload, sign_envelope, issue, revocations).
#if ASTRALA_MACOS
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#else
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#endif

#include <array>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "../../src/feat_appmgmt/license_feature.hpp"
#if ASTRALA_MACOS
#include "astrala/license/cf.hpp"
#endif
#include "astrala/license/codec.hpp"
#include "astrala/license/keys.hpp"
#include "astrala/license/license.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "kit/kit.hpp"
#include "kit/test_crypto.hpp"

using namespace astrala::kit;
namespace L = astrala::license;
namespace F = astrala::appmgmt;

namespace {

const std::string EVIL = R"(<img src=x onerror="window.__pwned=1"><script>window.__pwned=2</script>)";

// ------------------------------------------------------------------ keys (cryptography's ec.generate_private_key)
// The signature hashes the tests use (cryptography's ec.ECDSA(hashes.X)); signatures are X9.62 DER.
enum class SigHash { sha256, sha384, sha512, sha1 };

#if ASTRALA_MACOS
struct EcKey {
    L::CFRef<SecKeyRef> priv;
    L::Bytes pub;    // X9.63 04||X||Y
    L::Bytes full;   // 04||X||Y||d
    int bits = 256;
};

L::Bytes cf_bytes_of(CFDataRef d) {
    const auto* p = CFDataGetBytePtr(d);
    return L::Bytes(p, p + CFDataGetLength(d));
}

std::shared_ptr<EcKey> gen_ec(int bits) {
    auto k = std::make_shared<EcKey>();
    k->bits = bits;
    L::CFRef<CFNumberRef> size(CFNumberCreate(nullptr, kCFNumberIntType, &bits));
    std::array<const void*, 2> keys = {kSecAttrKeyType, kSecAttrKeySizeInBits};
    std::array<const void*, 2> values = {kSecAttrKeyTypeECSECPrimeRandom, size.get()};
    L::CFRef<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys.data(), values.data(), 2,
                                                       &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    CFErrorRef err = nullptr;
    k->priv = L::CFRef<SecKeyRef>(SecKeyCreateRandomKey(attrs.get(), &err));
    if (!k->priv) throw std::runtime_error("SecKeyCreateRandomKey failed");
    L::CFRef<CFDataRef> full(SecKeyCopyExternalRepresentation(k->priv.get(), &err));
    k->full = cf_bytes_of(full.get());
    const std::size_t plen = bits == 256 ? 65 : 97;
    k->pub.assign(k->full.begin(), k->full.begin() + static_cast<long>(plen));
    return k;
}

L::Bytes sign_raw(const EcKey& k, std::string_view msg, SigHash hash) {
    SecKeyAlgorithm alg = kSecKeyAlgorithmECDSASignatureMessageX962SHA256;
    if (hash == SigHash::sha384) alg = kSecKeyAlgorithmECDSASignatureMessageX962SHA384;
    if (hash == SigHash::sha512) alg = kSecKeyAlgorithmECDSASignatureMessageX962SHA512;
    if (hash == SigHash::sha1) alg = kSecKeyAlgorithmECDSASignatureMessageX962SHA1;
    L::CFRef<CFDataRef> m(CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(msg.data()), static_cast<long>(msg.size())));
    CFErrorRef err = nullptr;
    L::CFRef<CFDataRef> sig(SecKeyCreateSignature(k.priv.get(), alg, m.get(), &err));
    if (!sig) throw std::runtime_error("SecKeyCreateSignature failed");
    return cf_bytes_of(sig.get());
}
#else
// OpenSSL (Linux, Windows): an in-memory EC key; the same byte layouts as Security.framework's external form.
struct PkeyFree {
    void operator()(EVP_PKEY* p) const noexcept { EVP_PKEY_free(p); }
};
struct EcKey {
    std::unique_ptr<EVP_PKEY, PkeyFree> priv;
    L::Bytes pub;    // X9.63 04||X||Y
    L::Bytes full;   // 04||X||Y||d
    int bits = 256;
};

std::shared_ptr<EcKey> gen_ec(int bits) {
    auto k = std::make_shared<EcKey>();
    k->bits = bits;
    k->priv.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", bits == 256 ? "P-256" : "P-384"));
    if (!k->priv) throw std::runtime_error("EVP_PKEY_Q_keygen failed");
    std::size_t len = 0;
    if (EVP_PKEY_get_octet_string_param(k->priv.get(), OSSL_PKEY_PARAM_PUB_KEY, nullptr, 0, &len) != 1)
        throw std::runtime_error("EC public key");
    k->pub.resize(len);
    if (EVP_PKEY_get_octet_string_param(k->priv.get(), OSSL_PKEY_PARAM_PUB_KEY, k->pub.data(), k->pub.size(), &len) != 1)
        throw std::runtime_error("EC public key");
    k->pub.resize(len);
    BIGNUM* d = nullptr;
    if (EVP_PKEY_get_bn_param(k->priv.get(), OSSL_PKEY_PARAM_PRIV_KEY, &d) != 1) throw std::runtime_error("EC private key");
    L::Bytes scalar(bits == 256 ? 32 : 48);
    const int ok = BN_bn2binpad(d, scalar.data(), static_cast<int>(scalar.size()));
    BN_clear_free(d);
    if (ok < 0) throw std::runtime_error("EC private key");
    k->full = k->pub;
    k->full.insert(k->full.end(), scalar.begin(), scalar.end());
    return k;
}

L::Bytes sign_raw(const EcKey& k, std::string_view msg, SigHash hash) {
    const EVP_MD* md = EVP_sha256();
    if (hash == SigHash::sha384) md = EVP_sha384();
    if (hash == SigHash::sha512) md = EVP_sha512();
    if (hash == SigHash::sha1) md = EVP_sha1();
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    const auto* in = reinterpret_cast<const unsigned char*>(msg.data());
    std::size_t len = 0;
    L::Bytes sig;
    bool ok = ctx != nullptr && EVP_DigestSignInit(ctx, nullptr, md, nullptr, k.priv.get()) == 1 &&
              EVP_DigestSign(ctx, nullptr, &len, in, msg.size()) == 1;
    if (ok) {
        sig.resize(len);
        ok = EVP_DigestSign(ctx, sig.data(), &len, in, msg.size()) == 1;
        sig.resize(len);
    }
    EVP_MD_CTX_free(ctx);
    if (!ok) throw std::runtime_error("EVP_DigestSign failed");
    return sig;
}
#endif

L::EcPoint point_of(const EcKey& k) {
    L::EcPoint p{};
    std::copy(k.pub.begin(), k.pub.begin() + 65, p.begin());
    return p;
}

std::string b64u(const L::Bytes& b) { return L::base64url_encode(b); }
std::string b64u(std::string_view s) { return L::base64url_encode(L::as_bytes(s)); }

std::string pem(std::string_view label, const L::Bytes& der) {
    const std::string b = L::base64_encode(der);
    std::string out = std::format("-----BEGIN {}-----\n", label);
    for (std::size_t i = 0; i < b.size(); i += 64) out += b.substr(i, 64) + "\n";
    return out + std::format("-----END {}-----\n", label);
}

L::Bytes hex(std::string_view h) { return *L::hex_decode(h, 512); }
L::Bytes cat(L::Bytes a, const L::Bytes& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

std::string public_pem(const EcKey& k) {   // D.public_pem (SubjectPublicKeyInfo)
    if (k.bits == 256) return L::spki_pem(point_of(k));
    return pem("PUBLIC KEY", cat(hex("3076301006072a8648ce3d020106052b81040022036200"), k.pub));
}

std::string key_id(const EcKey& k) { return L::key_id_of(point_of(k)); }

std::string uuid4() {
    const std::string h = uuid_hex();
    return std::format("{}-{}-{}-{}-{}", h.substr(0, 8), h.substr(8, 4), h.substr(12, 4), h.substr(16, 4), h.substr(20));
}

std::string canonical(const Json& v) {   // L.canonical
    return astrala::python_json_dumps(v, {.ensure_ascii = false, .sort_keys = true, .separators = std::pair{",", ":"}});
}

struct PayloadOpts {
    std::string name;
    std::optional<std::string> email, company, note;
    std::vector<std::string> features;
    std::optional<std::int64_t> issued, not_before;
};

Json make_payload(const EcKey& k, const PayloadOpts& o) {   // D.make_payload
    const auto now = static_cast<std::int64_t>(wall_s());
    Json customer = obj({{"name", o.name}});
    if (o.email) customer.set("email", *o.email);
    if (o.company) customer.set("company", *o.company);
    Json features = Json::array();
    for (const auto& f : o.features) features.push_back(f);
    Json p = obj({{"v", 1},
                  {"id", uuid4()},
                  {"product", "astrala"},
                  {"key_id", key_id(k)},
                  {"customer", customer},
                  {"edition", "personal"},
                  {"seats", 1},
                  {"features", features},
                  {"issued", o.issued.value_or(now)},
                  {"not_before", o.not_before.value_or(now)},
                  {"expires", nullptr},
                  {"updates_until", nullptr},
                  {"machine", nullptr},
                  {"trial", false}});
    if (o.note) p.set("note", *o.note);
    return p;
}

std::string sign_envelope(std::string_view prefix, const Json& payload, const EcKey& k) {   // D.sign_envelope
    const std::string p = b64u(canonical(payload));
    const std::string signed_ = std::string(prefix) + p;
    L::Bytes sig = sign_raw(k, signed_, SigHash::sha256);
    if (k.bits == 256) sig = *L::normalize_signature_der(sig);   // low-S
    return std::format("{}{}.{}", prefix, p, b64u(sig));
}

std::string issue(const EcKey& k, const PayloadOpts& o) { return sign_envelope(L::kLicensePrefix, make_payload(k, o), k); }

std::string revocations(const EcKey& k) {   // D.revocations(k, [])
    const auto now = static_cast<std::int64_t>(wall_s());
    return sign_envelope(L::kRevokedPrefix, obj({{"v", 1}, {"key_id", key_id(k)}, {"issued", now}, {"revoked", Json::array()}}), k);
}

Json keys_file(const EcKey& k, bool required = true) {   // D.keys_file([k], required=True)
    return obj({{"_comment", "THROWAWAY developer keys from tools/dev_license.py. Never ship these."},
                {"required", required},
                {"released", nullptr},
                {"keys", arr({obj({{"key_id", key_id(k)}, {"public_key_pem", public_pem(k)}, {"retired_after", nullptr}})})}});
}

const EcKey& PRIV() {
    static const auto k = gen_ec(256);
    return *k;
}
std::vector<L::PublicKey> KEYS() {
    L::PublicKey pk;
    pk.point = point_of(PRIV());
    pk.key_id = L::key_id_of(pk.point);
    return {pk};
}

stdfs::path keys_json(const stdfs::path& tmp) {
    const auto f = tmp / "license_keys.json";
    write_file(f, dumps(keys_file(PRIV())));
    return f;
}

std::string code_of(std::string_view text) {
    const auto keys = KEYS();
    auto r = L::parse_and_verify(text, keys, static_cast<std::int64_t>(wall_s()), "", 0, nullptr);
    if (r) fail("LicenseError not raised");
    return r.error().code;
}

std::string rsplit_head(const std::string& s) { return s.substr(0, s.rfind('.')); }
std::string rsplit_tail(const std::string& s) { return s.substr(s.rfind('.') + 1); }

}   // namespace

// ------------------------------------------------------------------ signatures: unknown key and confusion tricks

TEST(test_unknown_key_and_algorithm_confusion) {
    const auto now = static_cast<std::int64_t>(wall_s());
    const auto attacker = gen_ec(256);
    // signed by another key but claiming the embedded key's id
    Json p = make_payload(*attacker, {.name = "M", .issued = now, .not_before = now});
    p.set("key_id", KEYS()[0].key_id);
    CHECK_EQ(code_of(sign_envelope(L::kLicensePrefix, p, *attacker)), "bad_signature");
    // the same with a P-384 key
    const auto p384 = gen_ec(384);
    CHECK_EQ(code_of(sign_envelope(L::kLicensePrefix, p, *p384)), "bad_signature");
    // an attacker's own key id
    CHECK_EQ(code_of(issue(*attacker, {.name = "M"})), "unknown_key");
    // "alg": "none" in the payload changes nothing: a signature is always required
    Json q = make_payload(PRIV(), {.name = "A", .issued = now, .not_before = now});
    q.set("alg", "none");
    q.set("typ", "JWT");
    const std::string pq = b64u(canonical(q));
    for (const std::string& sig : {std::string(""), std::string(1, '\0'), std::string("none")}) {
        const auto c = code_of(std::format("{}{}.{}", L::kLicensePrefix, pq, b64u(sig)));
        CHECK(c == "malformed" || c == "bad_signature");
    }
    // HMAC-SHA256 keyed with the public key (classic RS/HS confusion)
    const std::string pemtext = public_pem(PRIV());
    const std::string mac = hmac_sha256_raw(pemtext, std::string(L::kLicensePrefix) + pq);
    CHECK_EQ(code_of(std::format("{}{}.{}", L::kLicensePrefix, pq, b64u(mac))), "bad_signature");
    // the right key, the wrong hash
    for (auto alg : {SigHash::sha384, SigHash::sha512, SigHash::sha1}) {
        const auto sig = sign_raw(PRIV(), std::string(L::kLicensePrefix) + pq, alg);
        CHECK_EQ(code_of(std::format("{}{}.{}", L::kLicensePrefix, pq, b64u(sig))), "bad_signature");
    }
    // a signed revocation list cannot be passed off as a licence (and vice versa)
    const std::string rl = revocations(PRIV());
    const auto c = code_of(std::string(L::kLicensePrefix) + rl.substr(L::kRevokedPrefix.size()));
    CHECK(c == "bad_signature" || c == "malformed");
    // licence signatures do not transfer between licences
    const auto a = issue(PRIV(), {.name = "A"});
    const auto b = issue(PRIV(), {.name = "B"});
    CHECK_EQ(code_of(rsplit_head(a) + "." + rsplit_tail(b)), "bad_signature");
}

TEST(test_key_file_accepts_p256_spki_only) {
    const auto tmp = tmp_path();
    std::vector<std::string> pems;
    // Ed25519 (SPKI with a random 32-byte public key), RSA-2048 and P-384 public keys
    pems.push_back(pem("PUBLIC KEY", cat(hex("302a300506032b6570032100"), hex(random_hex(32)))));
    pems.push_back(RsaKey::generate(2048).public_pem());
    pems.push_back(public_pem(*gen_ec(384)));
    // the P-256 private key as PKCS#8
    const auto& k = PRIV();
    const L::Bytes d(k.full.begin() + 65, k.full.end());
    const L::Bytes ecpriv = cat(cat(cat(hex("3077020101" "0420"), d), hex("a00a06082a8648ce3d030107" "a144034200")), k.pub);
    const L::Bytes pkcs8 = cat(hex("308193020100301306072a8648ce3d020106082a8648ce3d030107" "0479"), ecpriv);
    pems.push_back(pem("PRIVATE KEY", pkcs8));
    Json keys = Json::array();
    for (const auto& p : pems) keys.push_back(obj({{"public_key_pem", p}}));
    const auto f = tmp / "k.json";
    write_file(f, dumps(obj({{"required", true}, {"keys", keys}})));
    const std::map<std::string, std::string> env{{"ASTRALA_LICENSE_KEYS_FILE", f.string()}};
    const auto c = F::build_key_config("/nonexistent-root", [&](std::string_view n) -> std::optional<std::string> {
        auto it = env.find(std::string(n));
        if (it == env.end()) return std::nullopt;
        return it->second;
    });
    CHECK(c.keys.empty() && c.errors.size() == 4 && c.required);
}

// ------------------------------------------------------------------ overrides ignored when bundled
// Python ran `L.build_config()`, `F._trial_days()` and `L.machine_uuid()` in a child process with ASTRALA_BUNDLED 0
// and 1. Here: build_key_config with the same environment for source / keys / required, and the server binary with
// the same environment for the trial length and the machine-UUID override (GET /api/license, /api/license/machine).
TEST(test_env_overrides_ignored_when_bundled) {
    if (server_bin().empty()) skip("no server binary");
    const auto f = keys_json(tmp_path());
    std::map<std::string, Json> out;
    for (const std::string bundled : {"0", "1"}) {
        const std::map<std::string, std::string> env{{"ASTRALA_LICENSE_KEYS_FILE", f.string()},
                                                     {"ASTRALA_LICENSE_TRIAL_DAYS", "0"},
                                                     {"ASTRALA_LICENSE_MACHINE_UUID", "fake-uuid"},
                                                     {"ASTRALA_BUNDLED", bundled}};
        const auto c = F::build_key_config(repo_root().string(), [&](std::string_view n) -> std::optional<std::string> {
            auto it = env.find(std::string(n));
            if (it == env.end()) return std::nullopt;
            return it->second;
        });
        Server srv(make_data("license-sec-env-" + bundled, {.settings = obj({{"preload_on_open", false}}), .lfm = false}),
                   {.env = {env.begin(), env.end()}});
        srv.start();
        Http h(srv.base());
        const Json st = h.get("/api/license").json();
        const Json machine = h.get("/api/license/machine").json();
        srv.stop();
        // trial: 0 days -> the trial is already over (when required); 14 days -> 14 left
        const Json trial = st["state"] == Json("trial_expired") ? Json(0) : st["trial_days_left"];
        // L.machine_uuid() == "FAKE-UUID": the server uses the override exactly when its machine code is not this
        // Mac's own (FAKE-UUID is no UUID, so the override gives no code at all)
        const auto here = astrala::proc::hardware_uuid();
        REQUIRE(here.has_value());
        const auto real_fp = L::machine_fingerprint(*here);
        REQUIRE(real_fp.has_value());
        const bool uuid = machine["machine_code"] != Json(*real_fp);
        out[bundled] = obj({{"source", c.source},
                            {"keys", static_cast<long long>(c.keys.size())},
                            {"required", c.required},
                            {"trial", trial},
                            {"uuid", uuid}});
    }
    ASSERT_MSG(out["0"] == obj({{"source", "test override"}, {"keys", 1}, {"required", true}, {"trial", 0}, {"uuid", true}}),
               dumps(out["0"]));
    ASSERT_MSG(out["1"]["source"] == Json("build") && out["1"]["keys"] == Json(0) && out["1"]["trial"] == Json(14) &&
                   !out["1"]["uuid"].truthy(),
               dumps(out["1"]));
}

// Keys and `required` come from the build file only: the licence modules never read the settings store.
TEST(test_sources_never_read_settings) {
    const auto root = repo_root() / "cpp";
    for (const auto& path : {root / "src/feat_appmgmt/license_feature.cpp", root / "src/feat_appmgmt/license_feature.hpp",
                             root / "src/license/license.cpp", root / "src/license/state.cpp"}) {
        if (!path_exists(path)) continue;
        const std::string src = read_file(path);
        ASSERT_MSG(src.find("svc.settings()") == std::string::npos && src.find("svc_.settings()") == std::string::npos &&
                       src.find("update_settings") == std::string::npos && src.find(".settings(") == std::string::npos,
                   path.string());
    }
    const std::string src = read_file(root / "src/feat_appmgmt/license_feature.cpp");
    std::set<std::string> found;
    const std::regex re(R"re(kv_(?:get|set)\([^,]+,\s*"([^"]+)")re");
    for (std::sregex_iterator it(src.begin(), src.end(), re), end; it != end; ++it) found.insert((*it)[1].str());
    CHECK_EQ(std::vector<std::string>(found.begin(), found.end()),
             (std::vector<std::string>{"license.first_run", "license.high_water", "license.revocations"}));
}

// ------------------------------------------------------------------ the gate: pure allow-list

namespace {
const std::vector<std::pair<std::string, std::string>> BYPASS{
    {"POST", "//api/chat"}, {"POST", "/api//chat"}, {"POST", "/api/./chat"}, {"POST", "/api/../api/chat"},
    {"POST", "/api/license/../chat"}, {"POST", "/api/license/./"}, {"POST", "/api/me/../chat"},
    {"GET", "/static/../v1/models"}, {"GET", "/api/../v1/models"}, {"GET", "/v1/models"}, {"HEAD", "/v1/models"},
    {"OPTIONS", "/v1/chat/completions"}, {"OPTIONS", "/api/chat"}, {"GET", "/V1/models"}, {"GET", "/v1/models/"},
    {"POST", "/api/chat/"}, {"GET", "/api/pub/agent"}, {"GET", "/api/./pub/agent"}, {"GET", "/a/x"}, {"GET", "/a/x/"},
    {"GET", "/embed/x"}, {"POST", "/ollama/api/chat"}, {"GET", "/ollama/api/tags"}, {"POST", "/api/license/x"},
    {"POST", "/api/licensex"}, {"POST", "/api/settings/x"}, {"POST", "/v1/mcp"}, {"GET", "/v1/mcp"},
    {"POST", "/api\\chat"}, {"POST", "/api/%2e%2e/chat"}, {"GET", "/api"}, {"POST", "/api/imagegen/jobs"},
    {"PUT", "/api/agents/x"}, {"POST", "/static/x"}, {"POST", "/"}, {"GET", "/canvas/other"}, {"GET", "/icons/a/b"}};
const std::vector<std::pair<std::string, std::string>> OPEN{
    {"GET", "/"}, {"GET", "/static/js/app.js"}, {"GET", "/healthz"}, {"POST", "/auth/login"}, {"GET", "/login"},
    {"POST", "/api/license"}, {"DELETE", "/api/license"}, {"GET", "/api/license/machine"}, {"PUT", "/api/settings"},
    {"GET", "/api/chats"}, {"GET", "/api/export/sessions"}, {"POST", "/api/appx/lock/unlock"},
    {"POST", "/api/dataops/backups"}, {"PUT", "/api/admin/users/u_1"}, {"HEAD", "/api/status"}};
}   // namespace

TEST(test_gate_allow_list_pure) {
    for (const auto& [m, p] : BYPASS) ASSERT_MSG(!F::gate_allows(m, p), m + " " + p);
    for (const auto& [m, p] : OPEN) ASSERT_MSG(F::gate_allows(m, p), m + " " + p);
}

// ------------------------------------------------------------------ live: raw requests against a blocked server

namespace {
std::pair<int, std::string> raw(std::uint16_t port, std::string_view method, std::string_view path,
                                std::string_view body = "{}") {
    const std::string req = std::format(
        "{} {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nContent-Type: application/json\r\nContent-Length: {}\r\n"
        "Connection: close\r\n\r\n{}",
        method, path, port, body.size(), body);
    const std::string data = raw_request(port, req, 20);
    const auto line = data.substr(0, data.find("\r\n"));
    const auto sp = line.find(' ');
    if (sp == std::string::npos) return {0, data};
    return {std::stoi(line.substr(sp + 1, 3)), data};
}

Server& blocked() {
    if (server_bin().empty()) skip("no server binary");
    return fixture<Server>("blocked", [] {
        const auto f = keys_json(run_dir("license-sec-keys"));
        auto srv = std::make_shared<Server>(
            make_data("license-sec", {.settings = obj({{"preload_on_open", false}}), .lfm = false}),
            ServerOptions{.env = {{"ASTRALA_LICENSE_KEYS_FILE", f.string()}, {"ASTRALA_LICENSE_TRIAL_DAYS", "0"}}});
        srv->start();
        return srv;
    });
}
}   // namespace

TEST(test_no_path_normalisation_bypass) {
    const auto port = blocked().port();
    for (const auto& [method, path] : BYPASS) {
        const auto [status, data] = raw(port, method, path);
        if (path == "/api\\chat" || path == "/api/%2e%2e/chat") {
            ASSERT_MSG(status == 400 || status == 402 || status == 404, std::format("{} {} {}", method, path, status));
        } else {
            ASSERT_MSG(status == 402, std::format("{} {} {} {}", method, path, status, data.substr(0, 300)));
        }
    }
    CHECK_EQ(raw(port, "GET", "/healthz").first, 200);
    CHECK_EQ(raw(port, "GET", "/api/license").first, 200);
}

TEST(test_settings_routes_cannot_change_keys_or_switch) {
    Client c(blocked().base());
    const auto other = gen_ec(256);
    const Json evil_keys = arr({obj({{"key_id", std::string(16, '0')}, {"public_key_pem", public_pem(*other)}})});
    const Json attempts = obj({{"license_required", false},
                               {"license", obj({{"required", false}, {"keys", evil_keys}})},
                               {"required", false},
                               {"license_keys", evil_keys},
                               {"keys", evil_keys},
                               {"licensing", false},
                               {"license_trial_days", 9999}});
    (void)c.http().put("/api/settings", {.json = attempts});
    for (const char* path : {"/api/appx/prefs", "/api/me"}) (void)c.http().put(path, {.json = attempts});
    const Json st = c.get("/api/license");
    CHECK(st["required"] == Json(true) && st["keys"] == Json(1) && st["blocked"].truthy() &&
          st["state"] == Json("trial_expired"));
    CHECK_EQ(c.http().post("/api/chat", {.json = J(R"({"messages": [{"role": "user", "content": "x"}]})")}).status_code, 402);
    // the licence route takes a licence, nothing else: a key file or a PEM is refused
    for (const std::string& text : {dumps(evil_keys), evil_keys[0]["public_key_pem"].str(), dumps(J(R"({"required": false})"))}) {
        const auto r = c.http().post("/api/license", {.json = obj({{"text", text}})});
        CHECK(r.status_code == 400 && r.json()["code"] == Json("malformed"));
    }
    CHECK(c.get("/api/license")["blocked"].truthy());
}

// ------------------------------------------------------------------ browser: licence text is never HTML

TEST(test_planted_html_in_licence_is_inert) {
    Client c(blocked().base());
    const auto text = issue(PRIV(), {.name = EVIL, .email = "a@example.com", .company = EVIL, .note = EVIL,
                                     .features = {EVIL.substr(0, 64)}});
    try {
        CHECK(c.post("/api/license", obj({{"text", text}}))["license"]["customer"]["name"] == Json(EVIL));
    } catch (...) {
        (void)c.http().del("/api/license");
        throw;
    }
    (void)c.http().del("/api/license");
    // The browser half (Playwright: the licence details render EVIL as text, no <img>/<script> in .lic-sec,
    // window.__pwned stays undefined, no page errors) waits for the kit's browser driver.
    skip("browser part waits for the test kit's UI driver (not published); the API part above passed");
}

KIT_MAIN
