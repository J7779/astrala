// Licence format version 1: envelope, payload schema, verification and (for the generator) serialisation.
// Python reference for the same checks: licensing/reference_verify.py (the contract shared with the Python app).
#include "astrala/license/license.hpp"

#include <algorithm>
#include <format>
#include <utility>

#include "astrala/license/cjson.hpp"

namespace astrala::license {
namespace {

using cjson::Value;
using Kind = cjson::Value::Kind;

constexpr std::size_t kMaxEmailBytes = 1024;

std::string_view trim(std::string_view s) noexcept {
    const auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && ws(s.front())) s.remove_prefix(1);
    while (!s.empty() && ws(s.back())) s.remove_suffix(1);
    return s;
}

struct Envelope {
    std::string_view signed_part;   // prefix + P
    std::string payload;            // decoded JSON text
    Bytes signature;
};

struct EnvError {
    Code code;
    std::string detail;
};

std::expected<Envelope, EnvError> open_envelope(std::string_view text, std::string_view prefix, std::size_t max_bytes) {
    const std::string_view t = trim(text);
    if (t.size() > max_bytes) return std::unexpected(EnvError{Code::too_large, "document is too large"});
    if (!t.starts_with(prefix)) return std::unexpected(EnvError{Code::malformed, "wrong prefix"});
    const std::string_view rest = t.substr(prefix.size());
    const auto dot = rest.find('.');
    if (dot == std::string_view::npos || rest.find('.', dot + 1) != std::string_view::npos) {
        return std::unexpected(EnvError{Code::malformed, "expected exactly two dots"});
    }
    const std::string_view p = rest.substr(0, dot);
    const std::string_view s = rest.substr(dot + 1);
    if (p.empty() || s.empty()) return std::unexpected(EnvError{Code::malformed, "empty part"});
    auto payload = base64url_decode(p, max_bytes);
    if (!payload) return std::unexpected(EnvError{Code::malformed, "payload is not strict base64url"});
    // Bounded by the document limit only, as Python's b64url_decode: a well-formed signature of the wrong size (a
    // P-384 one) is a bad_signature after the key lookup (parse_signature_der), not a malformed document.
    auto sig = base64url_decode(s, max_bytes);
    if (!sig) return std::unexpected(EnvError{Code::malformed, "signature is not strict base64url"});
    return Envelope{t.substr(0, prefix.size() + p.size()), std::string(as_chars(*payload)), std::move(*sig)};
}

// ---- field readers (all return false on a type or range error)
bool chars_in(std::string_view s, std::size_t min, std::size_t max) {
    const auto n = utf8_length(s);
    return n && *n >= min && *n <= max;
}

bool read_int(const Value* v, std::int64_t min, std::int64_t max, std::int64_t& out) {
    if (v == nullptr || v->kind != Kind::integer || v->integer < min || v->integer > max) return false;
    out = v->integer;
    return true;
}

bool read_opt_int(const Value* v, std::int64_t min, std::int64_t max, std::optional<std::int64_t>& out) {
    if (v == nullptr) return false;   // key required (null allowed)
    if (v->is_null()) {
        out.reset();
        return true;
    }
    std::int64_t x = 0;
    if (!read_int(v, min, max, x)) return false;
    out = x;
    return true;
}

bool read_str(const Value* v, std::size_t min, std::size_t max, std::string& out) {
    if (v == nullptr || v->kind != Kind::string || !chars_in(v->string, min, max)) return false;
    out = v->string;
    return true;
}

// Optional string: absent or null -> nullopt.
bool read_opt_str(const Value* v, std::size_t max, std::optional<std::string>& out) {
    if (v == nullptr || v->is_null()) {
        out.reset();
        return true;
    }
    std::string s;
    if (!read_str(v, 0, max, s)) return false;
    out = std::move(s);
    return true;
}

std::unexpected<Error> bad(std::string_view field) {
    return fail(std::string(code_name(Code::malformed)), std::format("field '{}' is missing or invalid", field));
}

Result<License> license_from_json(const Value& root) {
    if (root.kind != Kind::object) return fail(std::string(code_name(Code::malformed)), "payload is not an object");
    License lic;
    std::int64_t v = 0;
    if (!read_int(root.find("v"), 1, 1, v)) return bad("v");
    if (!read_str(root.find("id"), 36, 36, lic.id) || !is_uuid_v4(lic.id)) return bad("id");
    if (!read_str(root.find("product"), 1, 64, lic.product)) return bad("product");
    if (!read_str(root.find("key_id"), 16, 16, lic.key_id) || !is_lower_hex(lic.key_id, 16)) return bad("key_id");
    const Value* cust = root.find("customer");
    if (cust == nullptr || cust->kind != Kind::object) return bad("customer");
    if (!read_str(cust->find("name"), 1, kMaxNameChars, lic.customer.name)) return bad("customer.name");
    if (!read_opt_str(cust->find("email"), kMaxEmailChars, lic.customer.email) ||
        (lic.customer.email && lic.customer.email->size() > kMaxEmailBytes)) {
        return bad("customer.email");
    }
    if (!read_opt_str(cust->find("company"), kMaxCompanyChars, lic.customer.company)) return bad("customer.company");
    std::string edition;
    if (!read_str(root.find("edition"), 1, 32, edition)) return bad("edition");
    const auto ed = parse_edition(edition);
    if (!ed) return bad("edition");
    lic.edition = *ed;
    if (!read_int(root.find("seats"), 1, kMaxSeats, lic.seats)) return bad("seats");
    const Value* features = root.find("features");
    if (features == nullptr || features->kind != Kind::array || features->items.size() > kMaxFeatures) {
        return bad("features");
    }
    for (const auto& f : features->items) {
        std::string name;
        if (!read_str(&f, 1, kMaxFeatureChars, name)) return bad("features");
        lic.features.push_back(std::move(name));
    }
    if (!read_int(root.find("issued"), 0, kMaxTime, lic.issued)) return bad("issued");
    if (!read_int(root.find("not_before"), 0, kMaxTime, lic.not_before)) return bad("not_before");
    if (!read_opt_int(root.find("expires"), 0, kMaxTime, lic.expires)) return bad("expires");
    if (lic.expires && *lic.expires <= lic.not_before) return bad("expires");
    if (!read_opt_int(root.find("updates_until"), 0, kMaxTime, lic.updates_until)) return bad("updates_until");
    const Value* machine = root.find("machine");
    if (machine == nullptr) return bad("machine");
    if (!machine->is_null()) {
        if (machine->kind != Kind::string || !is_lower_hex(machine->string, 64)) return bad("machine");
        lic.machine = machine->string;
    }
    const Value* trial = root.find("trial");
    if (trial == nullptr || trial->kind != Kind::boolean) return bad("trial");
    lic.trial = trial->boolean;
    if (!read_opt_str(root.find("note"), kMaxNoteChars, lic.note)) return bad("note");
    return lic;
}

Result<License> decode_payload(const std::string& payload) {
    auto root = cjson::parse_canonical(payload, cjson::Limits{kMaxDepth, kMaxLicenseBytes});
    if (!root) return fail(std::string(code_name(Code::malformed)), root.error().message);
    auto lic = license_from_json(*root);
    if (lic) lic->payload_json = payload;
    return lic;
}

const PublicKey* find_key(std::span<const PublicKey> keys, std::string_view key_id) noexcept {
    for (const auto& k : keys) {
        if (k.key_id == key_id) return &k;
    }
    return nullptr;
}

Value str_or_null(const std::optional<std::string>& s) { return s ? cjson::string(*s) : cjson::null(); }
Value int_or_null(const std::optional<std::int64_t>& v) { return v ? cjson::integer(*v) : cjson::null(); }

}   // namespace

std::string_view code_name(Code code) noexcept {
    switch (code) {
        case Code::ok: return "ok";
        case Code::malformed: return "malformed";
        case Code::too_large: return "too_large";
        case Code::unknown_key: return "unknown_key";
        case Code::retired_key: return "retired_key";
        case Code::bad_signature: return "bad_signature";
        case Code::wrong_product: return "wrong_product";
        case Code::not_yet_valid: return "not_yet_valid";
        case Code::expired: return "expired";
        case Code::wrong_machine: return "wrong_machine";
        case Code::revoked: return "revoked";
        case Code::updates_ended: return "updates_ended";
    }
    return "malformed";
}

std::string_view edition_name(Edition edition) noexcept {
    switch (edition) {
        case Edition::personal: return "personal";
        case Edition::team: return "team";
        case Edition::enterprise: return "enterprise";
    }
    return "personal";
}

std::optional<Edition> parse_edition(std::string_view name) noexcept {
    if (name == "personal") return Edition::personal;
    if (name == "team") return Edition::team;
    if (name == "enterprise") return Edition::enterprise;
    return std::nullopt;
}

bool License::has_feature(std::string_view name) const noexcept {
    return std::ranges::find(features, name) != features.end();
}

bool RevocationList::contains(std::string_view licence_id) const noexcept {
    return std::ranges::any_of(revoked, [&](const RevocationEntry& e) { return e.id == licence_id; });
}

bool is_uuid_v4(std::string_view t) noexcept {
    if (t.size() != 36) return false;
    for (std::size_t i = 0; i < t.size(); ++i) {
        const char c = t[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return t[14] == '4' && (t[19] == '8' || t[19] == '9' || t[19] == 'a' || t[19] == 'b');
}

Result<std::string> machine_fingerprint(std::string_view hardware_uuid) {
    if (hardware_uuid.size() != 36) return fail("invalid", "hardware UUID must be 8-4-4-4-12 hex digits");
    std::string upper;
    for (std::size_t i = 0; i < hardware_uuid.size(); ++i) {
        const char c = hardware_uuid[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return fail("invalid", "hardware UUID must be 8-4-4-4-12 hex digits");
            upper.push_back('-');
        } else if (c >= '0' && c <= '9') {
            upper.push_back(c);
        } else if (c >= 'a' && c <= 'f') {
            upper.push_back(static_cast<char>(c - 'a' + 'A'));
        } else if (c >= 'A' && c <= 'F') {
            upper.push_back(c);
        } else {
            return fail("invalid", "hardware UUID must be 8-4-4-4-12 hex digits");
        }
    }
    return sha256_hex(std::string(kMachinePrefix) + upper);
}

Outcome verify_license(const VerifyInput& in) {
    Outcome out;
    auto env = open_envelope(in.text, kLicensePrefix, kMaxLicenseBytes);
    if (!env) {
        out.code = env.error().code;
        out.detail = env.error().detail;
        return out;
    }
    auto lic = decode_payload(env->payload);
    if (!lic) {
        out.code = Code::malformed;
        out.detail = lic.error().message;
        return out;
    }
    const PublicKey* key = find_key(in.keys, lic->key_id);
    if (key == nullptr) {
        out.code = Code::unknown_key;
        out.detail = std::format("no embedded key with key_id {}", lic->key_id);
        return out;
    }
    if (!parse_signature_der(env->signature)) {
        out.code = Code::bad_signature;
        out.detail = "signature is not a strict low-S DER ECDSA signature";
        return out;
    }
    if (!verify_p256(key->point, as_bytes(env->signed_part), env->signature)) {
        out.code = Code::bad_signature;
        out.detail = "signature does not verify";
        return out;
    }
    // From here on the payload is authentic.
    out.updates_covered = !lic->updates_until || in.app_release_time <= *lic->updates_until;
    const auto finish = [&](Code code, std::string detail) {
        out.code = code;
        out.detail = std::move(detail);
        out.license = std::move(*lic);
        return out;
    };
    if (key->retired_after && lic->issued > *key->retired_after) {
        return finish(Code::retired_key, "the signing key was retired before this licence was issued");
    }
    if (lic->product != kProduct) return finish(Code::wrong_product, "licence is for another product");
    if (in.revoked != nullptr && in.revoked->contains(lic->id)) return finish(Code::revoked, "licence was revoked");
    if (in.now < lic->not_before) return finish(Code::not_yet_valid, "licence is not valid yet");
    if (lic->expires && in.now >= *lic->expires) return finish(Code::expired, "licence has expired");
    if (lic->machine) {
        auto fp = machine_fingerprint(in.machine_uuid);
        if (!fp || !equal_constant_time(as_bytes(*fp), as_bytes(*lic->machine))) {
            return finish(Code::wrong_machine, "licence is bound to another Mac");
        }
    }
    if (!out.updates_covered) return finish(Code::updates_ended, "this app version is newer than the licence's updates");
    return finish(Code::ok, "");
}

Result<Verified> parse_and_verify(std::string_view text, std::span<const PublicKey> keys, std::int64_t now,
                                  std::string_view machine_uuid, std::int64_t app_release_time,
                                  const RevocationList* revoked) {
    Outcome o = verify_license(VerifyInput{text, keys, now, machine_uuid, app_release_time, revoked});
    if ((o.code == Code::ok || o.code == Code::updates_ended) && o.license) {
        return Verified{std::move(*o.license), o.updates_covered};
    }
    return fail(std::string(code_name(o.code)), std::move(o.detail), 403);
}

Result<License> decode_unverified(std::string_view text) {
    auto env = open_envelope(text, kLicensePrefix, kMaxLicenseBytes);
    if (!env) return fail(std::string(code_name(env.error().code)), env.error().detail);
    return decode_payload(env->payload);
}

Result<RevocationList> parse_and_verify_revocations(std::string_view text, std::span<const PublicKey> keys) {
    const std::string malformed(code_name(Code::malformed));
    auto env = open_envelope(text, kRevokedPrefix, kMaxRevocationBytes);
    if (!env) return fail(std::string(code_name(env.error().code)), env.error().detail);
    auto root = cjson::parse_canonical(env->payload, cjson::Limits{kMaxDepth, kMaxRevocationBytes});
    if (!root) return fail(malformed, root.error().message);
    RevocationList list;
    std::int64_t v = 0;
    if (root->kind != Kind::object || !read_int(root->find("v"), 1, 1, v)) return fail(malformed, "field 'v'");
    if (!read_str(root->find("key_id"), 16, 16, list.key_id) || !is_lower_hex(list.key_id, 16)) {
        return fail(malformed, "field 'key_id'");
    }
    if (!read_int(root->find("issued"), 0, kMaxTime, list.issued)) return fail(malformed, "field 'issued'");
    const Value* revoked = root->find("revoked");
    if (revoked == nullptr || revoked->kind != Kind::array || revoked->items.size() > kMaxRevocations) {
        return fail(malformed, "field 'revoked'");
    }
    for (const auto& e : revoked->items) {
        RevocationEntry entry;
        if (e.kind != Kind::object || !read_str(e.find("id"), 36, 36, entry.id) || !is_uuid_v4(entry.id) ||
            !read_str(e.find("reason"), 0, kMaxReasonChars, entry.reason) ||
            !read_int(e.find("at"), 0, kMaxTime, entry.at)) {
            return fail(malformed, "a revocation entry is invalid");
        }
        list.revoked.push_back(std::move(entry));
    }
    const PublicKey* key = find_key(keys, list.key_id);
    if (key == nullptr) return fail(std::string(code_name(Code::unknown_key)), "revocation list signed by an unknown key");
    if (!verify_p256(key->point, as_bytes(env->signed_part), env->signature)) {
        return fail(std::string(code_name(Code::bad_signature)), "revocation list signature does not verify");
    }
    if (key->retired_after && list.issued > *key->retired_after) {
        return fail(std::string(code_name(Code::retired_key)), "revocation list signed by a retired key");
    }
    return list;
}

Result<std::string> license_payload_json(const License& lic) {
    std::vector<cjson::Member> customer;
    customer.push_back({"name", cjson::string(lic.customer.name)});
    if (lic.customer.email) customer.push_back({"email", cjson::string(*lic.customer.email)});
    if (lic.customer.company) customer.push_back({"company", cjson::string(*lic.customer.company)});
    std::vector<Value> features;
    for (const auto& f : lic.features) features.push_back(cjson::string(f));
    std::vector<cjson::Member> m;
    m.push_back({"v", cjson::integer(1)});
    m.push_back({"id", cjson::string(lic.id)});
    m.push_back({"product", cjson::string(lic.product)});
    m.push_back({"key_id", cjson::string(lic.key_id)});
    m.push_back({"customer", cjson::object(std::move(customer))});
    m.push_back({"edition", cjson::string(std::string(edition_name(lic.edition)))});
    m.push_back({"seats", cjson::integer(lic.seats)});
    m.push_back({"features", cjson::array(std::move(features))});
    m.push_back({"issued", cjson::integer(lic.issued)});
    m.push_back({"not_before", cjson::integer(lic.not_before)});
    m.push_back({"expires", int_or_null(lic.expires)});
    m.push_back({"updates_until", int_or_null(lic.updates_until)});
    m.push_back({"machine", str_or_null(lic.machine)});
    m.push_back({"trial", cjson::boolean(lic.trial)});
    if (lic.note) m.push_back({"note", cjson::string(*lic.note)});
    std::string json = cjson::dump_canonical(cjson::object(std::move(m)));
    // Validate with the very reader the app uses, so the generator cannot produce a licence the app refuses.
    auto check = decode_payload(json);
    if (!check) return std::unexpected(check.error());
    if (signing_input(kLicensePrefix, json).size() + 1 + 96 > kMaxLicenseBytes) {
        return fail(std::string(code_name(Code::too_large)), "licence would exceed 8 KB");
    }
    return json;
}

Result<std::string> revocation_payload_json(const RevocationList& list) {
    std::vector<Value> entries;
    for (const auto& e : list.revoked) {
        if (!is_uuid_v4(e.id) || !chars_in(e.reason, 0, kMaxReasonChars) || e.at < 0 || e.at > kMaxTime) {
            return fail(std::string(code_name(Code::malformed)), "invalid revocation entry");
        }
        entries.push_back(cjson::object({{"id", cjson::string(e.id)},
                                         {"reason", cjson::string(e.reason)},
                                         {"at", cjson::integer(e.at)}}));
    }
    if (entries.size() > kMaxRevocations || !is_lower_hex(list.key_id, 16) || list.issued < 0 ||
        list.issued > kMaxTime) {
        return fail(std::string(code_name(Code::malformed)), "invalid revocation list");
    }
    std::string json = cjson::dump_canonical(cjson::object({{"v", cjson::integer(1)},
                                                            {"key_id", cjson::string(list.key_id)},
                                                            {"issued", cjson::integer(list.issued)},
                                                            {"revoked", cjson::array(std::move(entries))}}));
    if (signing_input(kRevokedPrefix, json).size() + 1 + 96 > kMaxRevocationBytes) {
        return fail(std::string(code_name(Code::too_large)), "revocation list would exceed 1 MiB");
    }
    return json;
}

std::string signing_input(std::string_view prefix, std::string_view payload_json) {
    return std::string(prefix) + base64url_encode(as_bytes(payload_json));
}

std::string assemble(std::string_view signed_part, ByteView signature_der) {
    return std::string(signed_part) + "." + base64url_encode(signature_der);
}

}   // namespace astrala::license
