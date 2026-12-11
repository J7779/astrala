// astrala-license: the company's licence generator (never shipped with the app). Commands and exit codes are
// documented in licensing/README.md; `astrala-license help` prints a summary.
#include "cli.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <format>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "astrala/license/cjson.hpp"
#include "astrala/license/license.hpp"
#include "crypto.hpp"
#include "keystore.hpp"
#include "ledger.hpp"
#include "system.hpp"

namespace astrala::licensing {
namespace {

namespace cj = license::cjson;
using license::License;
using license::PublicKey;

constexpr std::size_t kMaxFlagBytes = 2048;
constexpr std::size_t kMaxArgs = 128;
constexpr std::size_t kMaxPublicKeysFile = 1024 * 1024;
constexpr std::int64_t kMaxDays = 36'500;
constexpr std::int64_t kNotBeforeSkew = 600;   // seconds of clock-skew allowance in the default not_before
constexpr std::string_view kPublicKeys = "public-keys.json";
constexpr std::string_view kLedgerFile = "ledger.jsonl";
constexpr std::string_view kRevokedFile = "revoked.txt";
constexpr std::string_view kLicensesDir = "licenses";

// ---------------------------------------------------------------------------------------------- arguments
struct Args {
    std::string command;
    std::vector<std::string> positional;
    std::map<std::string, std::vector<std::string>> options;
    std::set<std::string> flags;

    [[nodiscard]] std::optional<std::string> get(const std::string& name) const {
        const auto it = options.find(name);
        if (it == options.end() || it->second.empty()) return std::nullopt;
        return it->second.back();
    }
    [[nodiscard]] bool has(const std::string& name) const { return flags.contains(name); }
};

const std::set<std::string> kFlagNames = {"json", "perpetual", "trial", "keychain", "help"};
const std::set<std::string> kOptionNames = {
    "home", "key-file", "keychain-path", "passphrase-fd", "customer", "email", "company", "edition", "seats",
    "days", "expires", "updates-until", "not-before", "machine", "feature", "note", "out", "public-keys", "at",
    "revoked", "release-date", "reason", "retire-after", "format", "keychain-tag"};

Result<Args> parse_args(int argc, char** argv) {
    if (argc < 2) return fail("usage", "no command (try: astrala-license help)");
    if (static_cast<std::size_t>(argc) > kMaxArgs) return fail("usage", "too many arguments");
    Args a;
    std::vector<std::string> raw;
    for (int i = 1; i < argc; ++i) {
        const std::string_view s(argv[i]);   // argv strings are NUL-terminated by the OS
        if (s.size() > kMaxFlagBytes) return fail("usage", std::format("argument {} is longer than {} bytes", i, kMaxFlagBytes));
        raw.emplace_back(s);
    }
    a.command = raw[0];
    for (std::size_t i = 1; i < raw.size(); ++i) {
        const std::string& s = raw[i];
        if (!s.starts_with("--")) {
            a.positional.push_back(s);
            continue;
        }
        std::string name = s.substr(2);
        std::optional<std::string> value;
        if (const auto eq = name.find('='); eq != std::string::npos) {
            value = name.substr(eq + 1);
            name = name.substr(0, eq);
        }
        if (kFlagNames.contains(name)) {
            if (value) return fail("usage", std::format("--{} takes no value", name));
            a.flags.insert(name);
        } else if (kOptionNames.contains(name)) {
            if (!value) {
                if (i + 1 >= raw.size()) return fail("usage", std::format("--{} needs a value", name));
                value = raw[++i];
            }
            a.options[name].push_back(*value);
        } else {
            return fail("usage", std::format("unknown option --{}", name));
        }
    }
    return a;
}

// ---------------------------------------------------------------------------------------------- output
struct Out {
    bool json = false;
    void text(std::string_view s) const {
        if (!json) std::fputs(std::string(s).c_str(), stdout);
    }
    void emit(cj::Value v) const {
        if (json) std::fputs((cj::dump_canonical(v) + "\n").c_str(), stdout);
    }
};

int exit_code_for(const Error& e) {
    if (e.code == "usage") return 2;
    if (e.code == "invalid" || e.code == "parse" || e.code == "limit" || e.code == "malformed") return 3;
    if (e.code == "io" || e.code == "permission" || e.code == "hygiene") return 4;
    if (e.code == "crypto" || e.code == "auth" || e.code == "keychain") return 5;
    if (e.code == "tamper") return 6;
    return 7;
}

// ---------------------------------------------------------------------------------------------- validation
bool has_control(std::string_view s) {
    return std::ranges::any_of(s, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
}

Result<std::string> text_flag(const Args& a, const std::string& name, std::size_t max_chars, bool required) {
    auto v = a.get(name);
    if (!v) {
        if (required) return fail("invalid", std::format("--{} is required", name));
        return std::string();
    }
    const auto n = license::utf8_length(*v);
    if (!n || *n == 0 || *n > max_chars || has_control(*v)) {
        return fail("invalid", std::format("--{} must be 1..{} characters of valid UTF-8 text without control characters",
                                           name, max_chars));
    }
    return *v;
}

Result<std::int64_t> int_flag(std::string_view s, std::int64_t min, std::int64_t max, std::string_view name) {
    std::int64_t v = 0;
    if (s.empty() || s.size() > 12) return fail("invalid", std::format("--{} must be a whole number", name));
    for (const char c : s) {
        if (c < '0' || c > '9') return fail("invalid", std::format("--{} must be a whole number", name));
        v = v * 10 + (c - '0');
    }
    if (v < min || v > max) return fail("invalid", std::format("--{} must be between {} and {}", name, min, max));
    return v;
}

bool valid_email(std::string_view e) {
    const auto at = e.find('@');
    return e.size() <= license::kMaxEmailChars && at != std::string_view::npos && at > 0 && at + 1 < e.size() &&
           e.find('@', at + 1) == std::string_view::npos &&
           std::ranges::none_of(e, [](char c) { return c == ' ' || static_cast<unsigned char>(c) < 0x21; });
}

bool valid_feature(std::string_view f) {
    if (f.empty() || f.size() > license::kMaxFeatureChars) return false;
    return std::ranges::all_of(f, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    });
}

bool valid_hex_tag(std::string_view s) {
    return s.size() <= 128 && !s.empty() && std::ranges::all_of(s, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
    });
}

// ---------------------------------------------------------------------------------------------- key records
struct KeyRecord {
    std::string key_id;
    std::string pem;
    std::int64_t created = 0;
    std::optional<std::int64_t> retired_after;
    std::string storage;         // "file" | "keychain"
    std::string location;        // key file path | keychain application tag
    std::string keychain_path;   // "" = login keychain
};

cj::Value record_json(const KeyRecord& r, bool public_only) {
    std::vector<cj::Member> m = {{"key_id", cj::string(r.key_id)},
                                 {"public_key_pem", cj::string(r.pem)},
                                 {"retired_after", r.retired_after ? cj::integer(*r.retired_after) : cj::null()}};
    if (!public_only) {
        m.push_back({"created", cj::integer(r.created)});
        m.push_back({"storage", cj::string(r.storage)});
        m.push_back({"location", cj::string(r.location)});
        m.push_back({"keychain_path", cj::string(r.keychain_path)});
    }
    return cj::object(std::move(m));
}

std::string records_text(const std::vector<KeyRecord>& recs, bool public_only) {
    std::vector<cj::Value> items;
    for (const auto& r : recs) items.push_back(record_json(r, public_only));
    return cj::dump_canonical(cj::object({{"v", cj::integer(1)}, {"keys", cj::array(std::move(items))}})) + "\n";
}

// Parses public-keys.json (full) or an export (public only).
Result<std::vector<KeyRecord>> parse_records(std::string_view text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.remove_suffix(1);
    auto root = cj::parse(text, cj::Limits{3, kMaxPublicKeysFile});
    if (!root) return fail("invalid", "public keys file is not valid JSON");
    const cj::Value* keys = root->find("keys");
    if (keys == nullptr || keys->kind != cj::Value::Kind::array || keys->items.size() > 64) {
        return fail("invalid", "public keys file has no 'keys' array");
    }
    std::vector<KeyRecord> out;
    for (const auto& k : keys->items) {
        KeyRecord r;
        const auto str = [&](std::string_view name) -> std::string {
            const cj::Value* v = k.find(name);
            return (v != nullptr && v->kind == cj::Value::Kind::string) ? v->string : std::string();
        };
        r.key_id = str("key_id");
        r.pem = str("public_key_pem");
        r.storage = str("storage");
        r.location = str("location");
        r.keychain_path = str("keychain_path");
        if (const cj::Value* c = k.find("created"); c != nullptr && c->kind == cj::Value::Kind::integer) r.created = c->integer;
        if (const cj::Value* ra = k.find("retired_after"); ra != nullptr && ra->kind == cj::Value::Kind::integer) {
            r.retired_after = ra->integer;
        }
        auto pk = license::public_key_from_pem(r.pem, r.retired_after);
        if (!pk || pk->key_id != r.key_id) return fail("invalid", std::format("public key {} does not match its key_id", r.key_id));
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<PublicKey> to_public(const std::vector<KeyRecord>& recs) {
    std::vector<PublicKey> out;
    for (const auto& r : recs) {
        if (auto pk = license::public_key_from_pem(r.pem, r.retired_after)) out.push_back(*pk);
    }
    return out;
}

struct Home {
    std::string dir;
    [[nodiscard]] std::string keys() const { return join(dir, kPublicKeys); }
    [[nodiscard]] std::string ledger() const { return join(dir, kLedgerFile); }
    [[nodiscard]] std::string revoked() const { return join(dir, kRevokedFile); }
    [[nodiscard]] std::string licenses() const { return join(dir, kLicensesDir); }
};

Result<Home> open_home(const Args& a, bool create) {
    std::string dir;
    if (auto h = a.get("home")) {
        dir = *h;
    } else if (const char* env = std::getenv("ASTRALA_LICENSING_HOME"); env != nullptr) {
        dir = std::string(std::string_view(env).substr(0, kMaxFlagBytes));
    } else {
        dir = join(home_dir(), "AstralaLicensing");
    }
    if (dir.empty() || dir.front() != '/') return fail("invalid", "--home must be an absolute path");
    if (auto st = check_secret_location(dir); !st) return std::unexpected(st.error());
    if (create) {
        if (auto st = ensure_private_dir(dir); !st) return std::unexpected(st.error());
    } else if (auto st = check_private_dir(dir); !st) {
        return std::unexpected(st.error());
    }
    return Home{dir};
}

Result<std::vector<KeyRecord>> load_records(const Home& h) {
    if (auto st = check_private_file(h.keys()); !st) return fail("io", "not initialised (run: astrala-license init)");
    auto text = read_file(h.keys(), kMaxPublicKeysFile);
    if (!text) return std::unexpected(text.error());
    return parse_records(*text);
}

std::optional<int> passphrase_fd(const Args& a) {
    auto v = a.get("passphrase-fd");
    if (!v) return std::nullopt;
    auto n = int_flag(*v, 0, 1024, "passphrase-fd");
    if (!n) return -1;
    return static_cast<int>(*n);
}

Result<SigningKey> load_signing_key(const KeyRecord& r, const Args& a) {
    if (r.storage == "keychain") return keychain_load(r.location, r.keychain_path);
    if (auto st = check_private_file(r.location); !st) return std::unexpected(st.error());
    if (auto st = check_private_dir(parent_dir(r.location)); !st) return std::unexpected(st.error());
    auto text = read_file(r.location, kMaxKeyFileBytes);
    if (!text) return std::unexpected(text.error());
    auto pass = read_passphrase(std::format("Passphrase for signing key {}: ", r.key_id), passphrase_fd(a), false, false);
    if (!pass) return std::unexpected(pass.error());
    auto key = open_key_file(*text, pass->view());
    if (key && key->key_id != r.key_id) return fail("crypto", "the key file holds a different key than recorded");
    return key;
}

const KeyRecord* active_record(const std::vector<KeyRecord>& recs) {
    for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
        if (!it->retired_after) return &*it;
    }
    return nullptr;
}

// Creates a new key (file or keychain) according to the flags; fills the record.
Result<std::pair<SigningKey, KeyRecord>> create_key(const Args& a, std::int64_t now) {
    KeyRecord rec;
    rec.created = now;
    if (a.has("keychain")) {
        if (a.get("key-file")) return fail("usage", "use either --keychain or --key-file");
        auto rnd = random_bytes(8);
        if (!rnd) return std::unexpected(rnd.error());
        rec.storage = "keychain";
        rec.location = a.get("keychain-tag").value_or("com.astrala.license-signing." + license::hex_lower(*rnd));
        if (!valid_hex_tag(rec.location)) return fail("invalid", "--keychain-tag may use a-z 0-9 . - only");
        rec.keychain_path = a.get("keychain-path").value_or("");
        auto key = keychain_create(rec.location, rec.keychain_path);
        if (!key) return std::unexpected(key.error());
        if (!key_is_non_extractable(*key)) return fail("keychain", "the keychain key is unexpectedly extractable");
        rec.key_id = key->key_id;
        rec.pem = license::spki_pem(key->point);
        return std::pair{std::move(*key), std::move(rec)};
    }
    auto path = a.get("key-file");
    if (!path) return fail("usage", "--key-file PATH (or --keychain) is required");
    if (path->empty() || path->front() != '/') return fail("invalid", "--key-file must be an absolute path");
    if (auto st = check_secret_location(*path); !st) return std::unexpected(st.error());
    if (auto st = ensure_private_dir(parent_dir(*path)); !st) return std::unexpected(st.error());
    if (file_exists(*path)) return fail("io", std::format("{} already exists; refusing to overwrite a key", *path));
    auto pass = read_passphrase("New passphrase for the signing key: ", passphrase_fd(a), true, true);
    if (!pass) return std::unexpected(pass.error());
    auto key = generate_memory_key();
    if (!key) return std::unexpected(key.error());
    auto text = seal_key_file(*key, pass->view(), now, KdfParams{});
    if (!text) return std::unexpected(text.error());
    // Prove the file opens before relying on it.
    auto check = open_key_file(*text, pass->view());
    if (!check || check->key_id != key->key_id) return fail("crypto", "the new key file does not open again");
    if (auto st = write_new_file(*path, *text); !st) return std::unexpected(st.error());
    rec.storage = "file";
    rec.location = *path;
    rec.key_id = key->key_id;
    rec.pem = license::spki_pem(key->point);
    return std::pair{std::move(*key), std::move(rec)};
}

// Rebuilds the revocation list from the ledger and signs it with `key`.
Status publish_revocations(const Home& h, const SigningKey& key, const std::vector<PublicKey>& pubs, std::int64_t now) {
    auto ledger = ledger_read(h.ledger());
    if (!ledger) return std::unexpected(ledger.error());
    license::RevocationList list;
    list.key_id = key.key_id;
    list.issued = now;
    for (const auto& e : ledger->entries) {
        if (e.find("event")->string != "revoke") continue;
        const cj::Value* id = e.find("id");
        const cj::Value* reason = e.find("reason");
        const cj::Value* at = e.find("at");
        if (id == nullptr || reason == nullptr || at == nullptr) return fail("tamper", "revoke entry incomplete");
        if (!list.contains(id->string)) list.revoked.push_back({id->string, reason->string, at->integer});
    }
    auto payload = license::revocation_payload_json(list);
    if (!payload) return std::unexpected(payload.error());
    const std::string si = license::signing_input(license::kRevokedPrefix, *payload);
    auto sig = sign(key, si);
    if (!sig) return std::unexpected(sig.error());
    const std::string text = license::assemble(si, *sig);
    if (!license::parse_and_verify_revocations(text, pubs)) return fail("crypto", "the new revocation list does not verify");
    return replace_file(h.revoked(), text + "\n");
}

std::string lic_summary(const License& l) {
    return std::format(
        "  id:            {}\n  customer:      {}{}{}\n  edition:       {}\n  seats:         {}\n  features:      {}\n"
        "  issued:        {}\n  valid from:    {}\n  expires:       {}\n  updates until: {}\n  machine-bound: {}\n"
        "  trial:         {}\n  key_id:        {}\n{}",
        l.id, l.customer.name, l.customer.email ? " <" + *l.customer.email + ">" : "",
        l.customer.company ? ", " + *l.customer.company : "", license::edition_name(l.edition), l.seats,
        l.features.empty() ? std::string("(none)") : [&] {
            std::string s;
            for (const auto& f : l.features) s += (s.empty() ? "" : ", ") + f;
            return s;
        }(),
        format_time(l.issued), format_time(l.not_before), l.expires ? format_time(*l.expires) : "never (perpetual)",
        l.updates_until ? format_time(*l.updates_until) : "all versions", l.machine ? "yes" : "no",
        l.trial ? "yes" : "no", l.key_id, l.note ? "  note:          " + *l.note + "\n" : "");
}

// ---------------------------------------------------------------------------------------------- commands
Status cmd_init(const Args& a, const Out& out) {
    auto h = open_home(a, true);
    if (!h) return std::unexpected(h.error());
    if (file_exists(h->keys())) return fail("io", "already initialised here; use `rotate` to make a new key");
    const std::int64_t now = unix_now();
    auto made = create_key(a, now);
    if (!made) return std::unexpected(made.error());
    auto& [key, rec] = *made;
    if (auto st = write_new_file(h->keys(), records_text({rec}, false)); !st) return st;
    if (auto st = ensure_private_dir(h->licenses()); !st) return st;
    auto head = ledger_append(h->ledger(), {{"event", cj::string("init")}, {"key_id", cj::string(rec.key_id)},
                                            {"storage", cj::string(rec.storage)}},
                              now, current_user());
    if (!head) return std::unexpected(head.error());
    out.text(std::format("Created signing key {} ({}).\nEmbed this public key in the app (also in {}):\n\n{}\n",
                         rec.key_id, rec.storage == "file" ? "encrypted key file " + rec.location : "keychain",
                         h->keys(), rec.pem));
    out.text("Back up the key file and remember the passphrase: without them no new licences can be issued.\n");
    out.emit(cj::object({{"ok", cj::boolean(true)}, {"key_id", cj::string(rec.key_id)},
                         {"public_key_pem", cj::string(rec.pem)}, {"storage", cj::string(rec.storage)}}));
    return {};
}

Status cmd_issue(const Args& a, const Out& out) {
    auto h = open_home(a, false);
    if (!h) return std::unexpected(h.error());
    auto recs = load_records(*h);
    if (!recs) return std::unexpected(recs.error());
    const KeyRecord* active = active_record(*recs);
    if (active == nullptr) return fail("crypto", "no active signing key (all are retired)");

    const std::int64_t now = unix_now();
    License lic;
    lic.key_id = active->key_id;
    lic.issued = now;
    auto customer = text_flag(a, "customer", license::kMaxNameChars, true);
    if (!customer) return std::unexpected(customer.error());
    lic.customer.name = *customer;
    if (auto e = a.get("email")) {
        if (!valid_email(*e)) return fail("invalid", "--email is not a valid address");
        lic.customer.email = *e;
    }
    if (a.get("company")) {
        auto c = text_flag(a, "company", license::kMaxCompanyChars, true);
        if (!c) return std::unexpected(c.error());
        lic.customer.company = *c;
    }
    auto edition = license::parse_edition(a.get("edition").value_or("personal"));
    if (!edition) return fail("invalid", "--edition must be personal, team or enterprise");
    lic.edition = *edition;
    if (auto s = a.get("seats")) {
        auto n = int_flag(*s, 1, license::kMaxSeats, "seats");
        if (!n) return std::unexpected(n.error());
        lic.seats = *n;
    }
    // Default validity starts 10 minutes before issuing, so a customer Mac whose clock is a little behind the
    // vendor's does not see not_yet_valid on a brand-new licence. An explicit --not-before is used as given.
    lic.not_before = now - kNotBeforeSkew;
    if (auto nb = a.get("not-before")) {
        auto t = parse_date(*nb);
        if (!t) return std::unexpected(t.error());
        lic.not_before = *t;
    }
    const int term_flags = (a.get("days") ? 1 : 0) + (a.get("expires") ? 1 : 0) + (a.has("perpetual") ? 1 : 0);
    if (term_flags != 1) return fail("invalid", "give exactly one of --days N, --expires YYYY-MM-DD, --perpetual");
    if (auto d = a.get("days")) {
        auto n = int_flag(*d, 1, kMaxDays, "days");
        if (!n) return std::unexpected(n.error());
        lic.expires = lic.issued + *n * 86'400;   // counts from issuing, not from not_before
    } else if (auto e = a.get("expires")) {
        auto t = parse_date(*e);
        if (!t) return std::unexpected(t.error());
        lic.expires = *t + 86'400;   // valid through the whole given day (UTC)
    }
    if (a.has("trial") && !lic.expires) return fail("invalid", "a trial licence must expire (--days or --expires)");
    if (lic.expires && *lic.expires <= std::max(lic.not_before, now)) return fail("invalid", "the licence would already be expired");
    if (auto u = a.get("updates-until")) {
        auto t = parse_date(*u);
        if (!t) return std::unexpected(t.error());
        lic.updates_until = *t + 86'400;
        if (*lic.updates_until <= now) return fail("invalid", "--updates-until is in the past");
    }
    std::string machine_uuid;
    if (auto m = a.get("machine")) {
        auto fp = license::machine_fingerprint(*m);
        if (!fp) return fail("invalid", "--machine must be the Mac's hardware UUID (8-4-4-4-12 hex)");
        lic.machine = *fp;
        machine_uuid = *m;
    }
    std::set<std::string> features;
    if (const auto it = a.options.find("feature"); it != a.options.end()) {
        for (const auto& f : it->second) {
            if (!valid_feature(f)) return fail("invalid", std::format("--feature '{}': use a-z 0-9 _ - . (max 64)", f));
            features.insert(f);
        }
    }
    if (features.size() > license::kMaxFeatures) return fail("invalid", "too many features");
    lic.features.assign(features.begin(), features.end());
    lic.trial = a.has("trial");
    if (a.get("note")) {
        auto n = text_flag(a, "note", license::kMaxNoteChars, true);
        if (!n) return std::unexpected(n.error());
        lic.note = *n;
    }
    auto id = random_uuid_v4();
    if (!id) return std::unexpected(id.error());
    lic.id = *id;
    auto payload = license::license_payload_json(lic);
    if (!payload) return fail("invalid", payload.error().message);

    std::string out_dir = a.get("out").value_or(h->licenses());
    if (auto st = ensure_private_dir(out_dir); !st) return st;
    const std::string file = join(out_dir, lic.id + ".lic");

    auto key = load_signing_key(*active, a);
    if (!key) return std::unexpected(key.error());
    const std::string si = license::signing_input(license::kLicensePrefix, *payload);
    auto sig = sign(*key, si);
    if (!sig) return std::unexpected(sig.error());
    const std::string text = license::assemble(si, *sig);
    // Verify the output exactly as the app will, with the recorded public keys.
    const auto pubs = to_public(*recs);
    const auto check = license::verify_license(
        license::VerifyInput{text, pubs, std::max(now, lic.not_before), machine_uuid, now, nullptr});
    if (check.code != license::Code::ok) {
        return fail("crypto", std::format("self-verification failed ({})", license::code_name(check.code)));
    }
    if (auto st = write_new_file(file, text + "\n"); !st) return st;
    const std::string digest = license::sha256_hex(text);
    std::vector<cj::Value> feats;
    for (const auto& f : lic.features) feats.push_back(cj::string(f));
    const auto opt = [](const std::optional<std::int64_t>& v) { return v ? cj::integer(*v) : cj::null(); };
    auto head = ledger_append(
        h->ledger(),
        {{"event", cj::string("issue")}, {"id", cj::string(lic.id)}, {"customer", cj::string(lic.customer.name)},
         {"email", cj::string(lic.customer.email.value_or(""))},
         {"company", cj::string(lic.customer.company.value_or(""))},
         {"edition", cj::string(std::string(license::edition_name(lic.edition)))}, {"seats", cj::integer(lic.seats)},
         {"features", cj::array(std::move(feats))}, {"issued", cj::integer(lic.issued)},
         {"not_before", cj::integer(lic.not_before)}, {"expires", opt(lic.expires)},
         {"updates_until", opt(lic.updates_until)}, {"machine_bound", cj::boolean(lic.machine.has_value())},
         {"trial", cj::boolean(lic.trial)}, {"key_id", cj::string(lic.key_id)},
         {"license_sha256", cj::string(digest)}, {"file", cj::string(lic.id + ".lic")}},
        now, current_user());
    if (!head) {
        (void)::unlink(file.c_str());
        return std::unexpected(head.error());
    }
    out.text(std::format("Issued licence {}\n{}\nFile: {}\n\n{}\n", lic.id, lic_summary(lic), file, text));
    out.emit(cj::object({{"ok", cj::boolean(true)}, {"id", cj::string(lic.id)}, {"file", cj::string(file)},
                         {"license", cj::string(text)}, {"sha256", cj::string(digest)}}));
    return {};
}

Result<std::vector<PublicKey>> keys_for_verify(const Args& a) {
    if (auto p = a.get("public-keys")) {
        auto text = read_file(*p, kMaxPublicKeysFile);
        if (!text) return std::unexpected(text.error());
        auto recs = parse_records(*text);
        if (!recs) return std::unexpected(recs.error());
        return to_public(*recs);
    }
    auto h = open_home(a, false);
    if (!h) return std::unexpected(h.error());
    auto recs = load_records(*h);
    if (!recs) return std::unexpected(recs.error());
    return to_public(*recs);
}

Result<license::Outcome> run_verify(const Args& a, const std::string& file_text) {
    auto keys = keys_for_verify(a);
    if (!keys) return std::unexpected(keys.error());
    std::int64_t at = unix_now();
    if (auto d = a.get("at")) {
        auto t = parse_date(*d);
        if (!t) return std::unexpected(t.error());
        at = *t;
    }
    std::int64_t release = unix_now();
    if (auto d = a.get("release-date")) {
        auto t = parse_date(*d);
        if (!t) return std::unexpected(t.error());
        release = *t;
    }
    std::optional<license::RevocationList> rev;
    std::string rev_path = a.get("revoked").value_or("");
    if (rev_path.empty() && !a.get("public-keys")) {
        if (auto h = open_home(a, false); h && file_exists(h->revoked())) rev_path = h->revoked();
    }
    if (!rev_path.empty()) {
        auto text = read_file(rev_path, license::kMaxRevocationBytes + 16);
        if (!text) return std::unexpected(text.error());
        auto list = license::parse_and_verify_revocations(*text, *keys);
        if (!list) return fail("invalid", std::format("revocation list: {}", list.error().message));
        rev = std::move(*list);
    }
    return license::verify_license(license::VerifyInput{file_text, *keys, at, a.get("machine").value_or(""), release,
                                                        rev ? &*rev : nullptr});
}

int cmd_verify(const Args& a, const Out& out, bool show) {
    if (a.positional.size() != 1) {
        std::fputs("usage: astrala-license verify|show <file.lic> [options]\n", stderr);
        return 2;
    }
    auto text = read_file(a.positional[0], license::kMaxLicenseBytes + 1024);
    if (!text) {
        std::fputs(std::format("error: {}\n", text.error().message).c_str(), stderr);
        return exit_code_for(text.error());
    }
    if (show) {
        auto lic = license::decode_unverified(*text);
        if (!lic) {
            out.text(std::format("Not a readable licence: {} ({})\n", lic.error().message, lic.error().code));
            out.emit(cj::object({{"ok", cj::boolean(false)}, {"error", cj::string(lic.error().code)}}));
            return 1;
        }
        out.text(std::format("Licence contents (shown before checking the signature):\n{}", lic_summary(*lic)));
    }
    auto o = run_verify(a, *text);
    if (!o) {
        std::fputs(std::format("error: {}\n", o.error().message).c_str(), stderr);
        return exit_code_for(o.error());
    }
    const bool good = o->code == license::Code::ok || o->code == license::Code::updates_ended;
    out.text(std::format("{}: {}{}\n", good ? "VALID" : "NOT VALID", license::code_name(o->code),
                         o->detail.empty() ? "" : " - " + o->detail));
    std::vector<cj::Member> m = {{"ok", cj::boolean(good)},
                                 {"code", cj::string(std::string(license::code_name(o->code)))},
                                 {"updates_covered", cj::boolean(o->updates_covered)}};
    if (o->license) {
        m.push_back({"id", cj::string(o->license->id)});
        m.push_back({"customer", cj::string(o->license->customer.name)});
    }
    out.emit(cj::object(std::move(m)));
    return good ? 0 : 1;
}

Status cmd_list(const Args& a, const Out& out) {
    auto h = open_home(a, false);
    if (!h) return std::unexpected(h.error());
    auto ledger = ledger_read(h->ledger());
    if (!ledger) return std::unexpected(ledger.error());
    std::set<std::string> revoked;
    for (const auto& e : ledger->entries) {
        if (e.find("event")->string == "revoke") revoked.insert(e.find("id")->string);
    }
    std::vector<cj::Value> rows;
    out.text(std::format("{:<36}  {:<10}  {:>5}  {:<10}  {:<10}  {}\n", "id", "edition", "seats", "issued", "expires",
                         "customer"));
    for (const auto& e : ledger->entries) {
        if (e.find("event")->string != "issue") continue;
        const auto day = [](const cj::Value* v) {
            return (v == nullptr || v->is_null()) ? std::string("never") : format_time(v->integer).substr(0, 10);
        };
        const std::string& id = e.find("id")->string;
        const bool is_revoked = revoked.contains(id);
        out.text(std::format("{:<36}  {:<10}  {:>5}  {:<10}  {:<10}  {}{}\n", id, e.find("edition")->string,
                             e.find("seats")->integer, day(e.find("issued")), day(e.find("expires")),
                             e.find("customer")->string, is_revoked ? "  [REVOKED]" : ""));
        rows.push_back(cj::object({{"id", cj::string(id)},
                                   {"customer", cj::string(e.find("customer")->string)},
                                   {"edition", cj::string(e.find("edition")->string)},
                                   {"seats", cj::integer(e.find("seats")->integer)},
                                   {"revoked", cj::boolean(is_revoked)}}));
    }
    out.emit(cj::object({{"ok", cj::boolean(true)}, {"licenses", cj::array(std::move(rows))}}));
    return {};
}

Status cmd_revoke(const Args& a, const Out& out) {
    if (a.positional.size() != 1 || !license::is_uuid_v4(a.positional[0])) {
        return fail("usage", "usage: astrala-license revoke <licence id> --reason TEXT");
    }
    const std::string id = a.positional[0];
    auto reason = text_flag(a, "reason", license::kMaxReasonChars, true);
    if (!reason) return std::unexpected(reason.error());
    auto h = open_home(a, false);
    if (!h) return std::unexpected(h.error());
    auto recs = load_records(*h);
    if (!recs) return std::unexpected(recs.error());
    auto ledger = ledger_read(h->ledger());
    if (!ledger) return std::unexpected(ledger.error());
    bool issued = false, already = false;
    for (const auto& e : ledger->entries) {
        const auto& ev = e.find("event")->string;
        if (ev == "issue" && e.find("id")->string == id) issued = true;
        if (ev == "revoke" && e.find("id")->string == id) already = true;
    }
    if (!issued) return fail("invalid", "no licence with this id in the ledger");
    const KeyRecord* active = active_record(*recs);
    if (active == nullptr) return fail("crypto", "no active signing key");
    auto key = load_signing_key(*active, a);
    if (!key) return std::unexpected(key.error());
    const std::int64_t now = unix_now();
    if (!already) {
        auto head = ledger_append(h->ledger(), {{"event", cj::string("revoke")}, {"id", cj::string(id)},
                                                {"reason", cj::string(*reason)}},
                                  now, current_user());
        if (!head) return std::unexpected(head.error());
    }
    if (auto st = publish_revocations(*h, *key, to_public(*recs), now); !st) return st;
    out.text(std::format("{} {}. Signed revocation list: {}\nShip it with the next update feed.\n",
                         already ? "Already revoked; list re-signed for" : "Revoked", id, h->revoked()));
    out.emit(cj::object({{"ok", cj::boolean(true)}, {"id", cj::string(id)}, {"already", cj::boolean(already)},
                         {"revocation_list", cj::string(h->revoked())}}));
    return {};
}

Status cmd_export(const Args& a, const Out& out) {
    auto h = open_home(a, false);
    if (!h) return std::unexpected(h.error());
    auto recs = load_records(*h);
    if (!recs) return std::unexpected(recs.error());
    const std::string format = a.get("format").value_or("json");
    if (format == "json") {
        std::fputs(records_text(*recs, true).c_str(), stdout);
    } else if (format == "pem") {
        for (const auto& r : *recs) {
            std::fputs(std::format("# key_id {}{}\n{}", r.key_id,
                                   r.retired_after ? " retired after " + format_time(*r.retired_after) : "", r.pem)
                           .c_str(),
                       stdout);
        }
    } else if (format == "cpp") {
        std::string s =
            "// Generated by `astrala-license export-public --format cpp`. Public keys only (safe to commit).\n"
            "#pragma once\n#include <array>\n#include <cstdint>\n#include <string_view>\n\n"
            "namespace astrala::license::embedded {\n\n"
            "struct EmbeddedKey {\n    std::string_view key_id;\n    std::string_view pem;\n"
            "    std::int64_t retired_after;   // -1 = active\n};\n\n";
        s += std::format("inline constexpr std::array<EmbeddedKey, {}> kKeys = {{{{\n", recs->size());
        for (const auto& r : *recs) {
            s += std::format("    {{\"{}\", R\"PEM({})PEM\", {}}},\n", r.key_id, r.pem, r.retired_after.value_or(-1));
        }
        s += "}};\n\n}   // namespace astrala::license::embedded\n";
        std::fputs(s.c_str(), stdout);
    } else {
        return fail("usage", "--format must be json, pem or cpp");
    }
    (void)out;
    return {};
}

Status cmd_rotate(const Args& a, const Out& out) {
    auto h = open_home(a, false);
    if (!h) return std::unexpected(h.error());
    auto recs = load_records(*h);
    if (!recs) return std::unexpected(recs.error());
    const std::int64_t now = unix_now();
    std::int64_t retire_at = now;
    if (auto r = a.get("retire-after"); r && *r != "now") {
        auto t = parse_date(*r);
        if (!t) return std::unexpected(t.error());
        retire_at = *t;
    }
    auto made = create_key(a, now);
    if (!made) return std::unexpected(made.error());
    auto& [key, rec] = *made;
    std::string old_ids;
    for (auto& r : *recs) {
        if (!r.retired_after) {
            r.retired_after = retire_at;
            old_ids += (old_ids.empty() ? "" : ",") + r.key_id;
        }
    }
    recs->push_back(rec);
    if (auto st = replace_file(h->keys(), records_text(*recs, false)); !st) return st;
    auto head = ledger_append(h->ledger(), {{"event", cj::string("rotate")}, {"key_id", cj::string(rec.key_id)},
                                            {"retired", cj::string(old_ids)}, {"retired_after", cj::integer(retire_at)},
                                            {"storage", cj::string(rec.storage)}},
                              now, current_user());
    if (!head) return std::unexpected(head.error());
    if (file_exists(h->revoked())) {
        if (auto st = publish_revocations(*h, key, to_public(*recs), now); !st) return st;
    }
    out.text(std::format("New signing key {}. Retired: {} (licences they issue after {} are refused).\n"
                         "Embed ALL keys in the next app build (export-public):\n\n{}\n",
                         rec.key_id, old_ids.empty() ? "none" : old_ids, format_time(retire_at), rec.pem));
    out.emit(cj::object({{"ok", cj::boolean(true)}, {"key_id", cj::string(rec.key_id)},
                         {"retired", cj::string(old_ids)}, {"retired_after", cj::integer(retire_at)}}));
    return {};
}

Status cmd_ledger_verify(const Args& a, const Out& out) {
    auto h = open_home(a, false);
    if (!h) return std::unexpected(h.error());
    auto ledger = ledger_read(h->ledger());
    if (!ledger) return std::unexpected(ledger.error());
    std::size_t checked = 0, missing = 0;
    for (const auto& e : ledger->entries) {
        if (e.find("event")->string != "issue") continue;
        const cj::Value* file = e.find("file");
        const cj::Value* digest = e.find("license_sha256");
        if (file == nullptr || digest == nullptr) return fail("tamper", "issue entry without file / digest");
        const std::string path = join(h->licenses(), file->string);
        if (!file_exists(path)) {
            ++missing;
            continue;
        }
        auto text = read_file(path, license::kMaxLicenseBytes + 16);
        if (!text) return std::unexpected(text.error());
        std::string_view t = *text;
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.remove_suffix(1);
        if (license::sha256_hex(t) != digest->string) {
            return fail("tamper", std::format("licence file {} does not match its ledger entry", file->string));
        }
        ++checked;
    }
    out.text(std::format("Ledger OK: {} entries, chain intact. Head: {}\nLicence files matching the ledger: {} "
                         "(not present here: {}).\nRecord the head hash somewhere else to detect lines cut off the end.\n",
                         ledger->entries.size(), ledger->head, checked, missing));
    out.emit(cj::object({{"ok", cj::boolean(true)}, {"entries", cj::integer(static_cast<std::int64_t>(ledger->entries.size()))},
                         {"head", cj::string(ledger->head)}, {"files_checked", cj::integer(static_cast<std::int64_t>(checked))}}));
    return {};
}

constexpr std::string_view kHelp = R"(astrala-license - Astrala licence generator (company use only; never ship it)

  init --key-file PATH                                         create the signing key and the licensing home
       [--keychain [--keychain-path P]]                       EXPERIMENTAL, UNTESTED: key in a macOS keychain instead
  issue --customer NAME (--days N | --expires YYYY-MM-DD | --perpetual)
        [--email E] [--company C] [--edition personal|team|enterprise] [--seats N]
        [--updates-until YYYY-MM-DD] [--not-before YYYY-MM-DD (default: issue time - 10 min)] [--machine HARDWARE-UUID]
        [--feature F]... [--trial] [--note TEXT] [--out DIR]
  verify FILE [--public-keys FILE] [--machine UUID] [--at DATE] [--revoked FILE] [--release-date DATE]
  show FILE                                                    contents + verification
  list                                                         licences from the ledger
  revoke ID --reason TEXT                                      add to the signed revocation list
  export-public [--format json|pem|cpp]                        public keys to embed in the app
  rotate --key-file NEW [--retire-after DATE|now]              new key; old keys retired (--keychain: EXPERIMENTAL, UNTESTED)
  ledger verify                                                check the hash chain and licence files
  selftest                                                     crypto test vectors and a sign/verify round trip

Common: --home DIR (default $ASTRALA_LICENSING_HOME or ~/AstralaLicensing), --json, --passphrase-fd N
Exit codes: 0 ok, 1 licence not valid, 2 usage, 3 invalid input, 4 file/permission refusal,
            5 key/crypto error (wrong passphrase), 6 ledger tampering detected, 7 internal/selftest failure
)";

}   // namespace

int run(int argc, char** argv) {
    auto args = parse_args(argc, argv);
    if (!args) {
        std::fputs(std::format("error: {}\n", args.error().message).c_str(), stderr);
        return 2;
    }
    const Out out{args->has("json")};
    const std::string& c = args->command;
    if (c == "help" || c == "--help" || args->has("help")) {
        std::fputs(std::string(kHelp).c_str(), stdout);
        return 0;
    }
    if (c == "verify" || c == "show") return cmd_verify(*args, out, c == "show");
    if (c == "selftest") return run_selftest(out.json);
    Status st;
    if (c == "init") st = cmd_init(*args, out);
    else if (c == "issue") st = cmd_issue(*args, out);
    else if (c == "list") st = cmd_list(*args, out);
    else if (c == "revoke") st = cmd_revoke(*args, out);
    else if (c == "export-public") st = cmd_export(*args, out);
    else if (c == "rotate") st = cmd_rotate(*args, out);
    else if (c == "ledger" && args->positional.size() == 1 && args->positional[0] == "verify") st = cmd_ledger_verify(*args, out);
    else st = fail("usage", std::format("unknown command '{}' (try: astrala-license help)", c));
    if (!st) {
        std::fputs(std::format("error: {}\n", st.error().message).c_str(), stderr);
        out.emit(cj::object({{"ok", cj::boolean(false)}, {"error", cj::string(st.error().code)},
                             {"message", cj::string(st.error().message)}}));
        return exit_code_for(st.error());
    }
    return 0;
}

}   // namespace astrala::licensing
