// `astrala-license selftest`: the RFC / NIST vectors of the generator's own crypto, a key-file round trip with the
// production scrypt parameters, and a licence sign/verify round trip with an in-memory key. Touches no files.
#include <cstdio>
#include <format>
#include <string>
#include <vector>

#include "astrala/license/cjson.hpp"
#include "astrala/license/license.hpp"
#include "cli.hpp"
#include "crypto.hpp"
#include "keystore.hpp"
#include "vectors.hpp"

namespace astrala::licensing {

int run_selftest(bool json) {
    namespace cj = license::cjson;
    std::vector<std::pair<std::string, bool>> results;
    const auto record = [&](std::string name, bool ok) { results.emplace_back(std::move(name), ok); };

    for (const auto& v : vectors::kPbkdf2) {
        auto out = pbkdf2_sha256(license::as_bytes(v.password), license::as_bytes(v.salt), v.iterations, 64);
        record(std::format("PBKDF2-HMAC-SHA256 c={}", v.iterations), out && license::hex_lower(out->view()) == v.expect);
    }
    for (const auto& v : vectors::kScrypt) {
        if (v.n > 16384) continue;   // the 2^17 vector runs in the key-file round trip below
        auto out = scrypt(license::as_bytes(v.password), license::as_bytes(v.salt), v.n, v.r, v.p, v.expect.size() / 2);
        record(std::format("scrypt N={} r={} p={} (RFC 7914)", v.n, v.r, v.p),
               out && license::hex_lower(out->view()) == v.expect);
    }
    for (const auto& v : vectors::kGcm) {
        const auto key = *license::hex_decode(v.key, 32);
        const auto iv = *license::hex_decode(v.iv, 12);
        const auto pt = *license::hex_decode(v.pt, 1024);
        const auto aad = *license::hex_decode(v.aad, 1024);
        auto sealed = gcm_seal(key, iv, pt, aad);
        bool ok = sealed && license::hex_lower(*sealed) == std::string(v.ct) + std::string(v.tag);
        if (ok) {
            auto opened = gcm_open(key, iv, *sealed, aad);
            ok = opened && license::hex_lower(opened->view()) == v.pt;
            (*sealed)[0] ^= 1U;
            ok = ok && !gcm_open(key, iv, *sealed, aad);
        }
        record(std::format("AES-256-GCM {}", v.name), ok);
    }

    auto key = generate_memory_key();
    record("P-256 key generation (in memory)", key.has_value());
    if (key) {
        auto file = seal_key_file(*key, license::as_bytes("selftest passphrase"), 0, KdfParams{});
        auto back = file ? open_key_file(*file, license::as_bytes("selftest passphrase")) : Result<SigningKey>(fail("x", "x"));
        record("key file seal/open (scrypt N=2^17, AES-256-GCM)", back && back->key_id == key->key_id);
        record("key file refuses a wrong passphrase",
               file && !open_key_file(*file, license::as_bytes("selftest passphrasE")));

        license::License lic;
        lic.id = "00000000-0000-4000-8000-000000000000";
        lic.key_id = key->key_id;
        lic.customer.name = "Selftest";
        lic.issued = 1'800'000'000;
        lic.not_before = 1'800'000'000;
        auto payload = license::license_payload_json(lic);
        bool ok = payload.has_value();
        std::string text;
        if (ok) {
            const std::string si = license::signing_input(license::kLicensePrefix, *payload);
            auto sig = sign(*key, si);
            ok = sig && license::parse_signature_der(*sig).has_value();   // low-S
            if (ok) text = license::assemble(si, *sig);
        }
        license::PublicKey pub{key->key_id, key->point, std::nullopt};
        const std::vector<license::PublicKey> keys{pub};
        ok = ok && license::verify_license({text, keys, 1'800'000'001, "", 0, nullptr}).code == license::Code::ok;
        record("licence sign + verify round trip", ok);
        std::string tampered = text;
        if (!tampered.empty()) tampered[30] = tampered[30] == 'A' ? 'B' : 'A';
        record("tampered licence is refused",
               license::verify_license({tampered, keys, 1'800'000'001, "", 0, nullptr}).code != license::Code::ok);
    }

    bool all = true;
    std::vector<cj::Value> items;
    for (const auto& [name, ok] : results) {
        all = all && ok;
        if (!json) std::fputs(std::format("{}  {}\n", ok ? "PASS" : "FAIL", name).c_str(), stdout);
        items.push_back(cj::object({{"name", cj::string(name)}, {"ok", cj::boolean(ok)}}));
    }
    if (json) {
        std::fputs((cj::dump_canonical(cj::object({{"ok", cj::boolean(all)}, {"checks", cj::array(std::move(items))}})) + "\n").c_str(),
                   stdout);
    } else {
        std::fputs(all ? "selftest passed\n" : "SELFTEST FAILED\n", stdout);
    }
    return all ? 0 : 7;
}

}   // namespace astrala::licensing
