// astrala-dev-license: developer and test tool for Astrala licences (format version 1). Port of tools/dev_license.py.
//
// THIS IS NOT THE PRODUCT'S LICENCE GENERATOR (that is licensing/astrala-license). It makes a THROWAWAY key pair
// for tests and trial runs. Its keys must never be embedded in a release build (astrala-pack refuses them, and a
// bundled app refuses a license_keys.json marked THROWAWAY).
//
//   astrala-dev-license keygen --dir ~/astrala-dev-keys [--not-required]   private.pem (0600), public.pem, license_keys.json
//   astrala-dev-license issue  --dir DIR --name "Test Customer" [--email E] [--company C] [--edition personal|team|enterprise]
//                              [--seats N] [--features a,b] [--days N] [--updates-days N] [--machine-code CODE | --this-machine]
//                              [--trial] [--note TEXT] [--out astrala.lic]
//   astrala-dev-license revoke --dir DIR --id <licence id> [--id ...] [--reason "refund"]
//   astrala-dev-license machine-code
//
// The key directory must be outside the repository. The private key is read only from <dir>/private.pem.
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/crypto/bytes.hpp"
#include "astrala/license/keys.hpp"
#include "astrala/license/license.hpp"
#include "astrala/license/state.hpp"
#include "astrala/proc/sysinfo.hpp"
#include "keyfile.hpp"

namespace {

namespace stdfs = std::filesystem;
using namespace astrala;

constexpr std::string_view kThrowawayComment = "THROWAWAY developer keys from tools/dev_license.py. Never ship these.";
constexpr std::size_t kMaxReason = 200;

constexpr std::string_view kUsage =
    "usage: astrala-dev-license {keygen,issue,revoke,machine-code} ...\n"
    "  keygen --dir DIR [--not-required]\n"
    "  issue  --dir DIR --name NAME [--email E] [--company C] [--edition personal|team|enterprise] [--seats N]\n"
    "         [--features a,b] [--days N] [--updates-days N] [--machine-code CODE | --this-machine] [--trial]\n"
    "         [--note TEXT] [--out FILE]\n"
    "  revoke --dir DIR --id ID [--id ID]... [--reason TEXT]\n"
    "  machine-code\n";

struct Args {
    std::string cmd;
    std::optional<std::string> dir, name, email, company, edition, seats, features, days, updates_days, machine_code,
        note, out, reason, now;
    std::vector<std::string> ids;
    bool not_required = false, this_machine = false, trial = false;
};

[[noreturn]] void die(std::string_view message, int code = 1) {
    std::fputs(std::format("{}\n", message).c_str(), stderr);
    std::exit(code);
}

std::optional<Args> parse(int argc, char** argv) {
    if (argc < 2) return std::nullopt;
    Args a;
    a.cmd = argv[1];
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto value = [&](std::optional<std::string>& slot) -> bool {
            if (i + 1 >= argc) return false;
            slot = argv[++i];
            return true;
        };
        bool ok = true;
        if (arg == "--dir") ok = value(a.dir);
        else if (arg == "--name") ok = value(a.name);
        else if (arg == "--email") ok = value(a.email);
        else if (arg == "--company") ok = value(a.company);
        else if (arg == "--edition") ok = value(a.edition);
        else if (arg == "--seats") ok = value(a.seats);
        else if (arg == "--features") ok = value(a.features);
        else if (arg == "--days") ok = value(a.days);
        else if (arg == "--updates-days") ok = value(a.updates_days);
        else if (arg == "--machine-code") ok = value(a.machine_code);
        else if (arg == "--note") ok = value(a.note);
        else if (arg == "--out") ok = value(a.out);
        else if (arg == "--reason") ok = value(a.reason);
        else if (arg == "--now") ok = value(a.now);   // tests: fixed issue time
        else if (arg == "--id") {
            std::optional<std::string> id;
            ok = value(id);
            if (ok) a.ids.push_back(*id);
        } else if (arg == "--not-required" && a.cmd == "keygen") a.not_required = true;
        else if (arg == "--this-machine" && a.cmd == "issue") a.this_machine = true;
        else if (arg == "--trial" && a.cmd == "issue") a.trial = true;
        else ok = false;
        if (!ok) return std::nullopt;
    }
    if (a.cmd == "machine-code") return a;
    if ((a.cmd == "keygen" && a.dir) || (a.cmd == "issue" && a.dir && a.name) || (a.cmd == "revoke" && a.dir && !a.ids.empty())) {
        return a;
    }
    return std::nullopt;
}

stdfs::path expand_user(const std::string& p) {
    if (p == "~" || p.starts_with("~/")) {
        const char* home = std::getenv("HOME");
        if (home != nullptr) return stdfs::path(home) / p.substr(p == "~" ? 1 : 2);
    }
    return p;
}

stdfs::path outside_repo(const stdfs::path& d) {
    std::error_code ec;
    const stdfs::path abs = stdfs::weakly_canonical(stdfs::absolute(expand_user(d.string()), ec), ec);
    if (buildtools::inside_tree(stdfs::path(ASTRALA_REPO_ROOT), abs)) {
        die(std::format("refusing: {} is inside the repository. Keep throwaway keys outside it.", abs.string()));
    }
    return abs;
}

std::int64_t int_arg(const std::optional<std::string>& v, std::string_view what) {
    char* end = nullptr;
    const long long n = std::strtoll(v->c_str(), &end, 10);
    if (end == v->c_str() || *end != '\0') die(std::format("argument {}: invalid int value: '{}'", what, *v), 2);
    return n;
}

std::string this_machine_code() {
    auto uuid = proc::hardware_uuid();
    if (!uuid) return {};
    auto fp = license::machine_fingerprint(*uuid);
    return fp ? *fp : std::string();
}

std::string sign_envelope(std::string_view prefix, const std::string& payload, const buildtools::P256Key& key) {
    const std::string input = license::signing_input(prefix, payload);
    auto sig = buildtools::p256_sign(key, license::as_bytes(input));
    if (!sig) die(sig.error().message);
    return license::assemble(input, *sig);
}

int keygen(const Args& a) {
    const stdfs::path d = outside_repo(*a.dir);
    std::error_code ec;
    stdfs::create_directories(d, ec);
    if (stdfs::exists(d / "private.pem")) die(std::format("refusing: {} exists", (d / "private.pem").string()));
    auto key = buildtools::generate_p256();
    if (!key) die(key.error().message);
    const auto pem = buildtools::p256_pkcs8_pem(*key);
    const auto pv = pem.view();
    if (auto st = buildtools::write_new_file(d / "private.pem", {reinterpret_cast<const std::byte*>(pv.data()), pv.size()}, 0600); !st) {
        die(st.error().message);
    }
    const std::string pub = license::spki_pem(key->point);
    if (auto st = buildtools::write_file_mode(d / "public.pem", pub, 0644); !st) die(st.error().message);
    Json keys = Json::object({{"_comment", std::string(kThrowawayComment)},
                              {"required", !a.not_required},
                              {"released", nullptr},
                              {"keys", Json(Json::Array{Json::object({{"key_id", license::key_id_of(key->point)},
                                                                       {"public_key_pem", pub},
                                                                       {"retired_after", nullptr}})})}});
    const std::string text = python_json_dumps(keys, PythonDumpOptions{.indent = 2}) + "\n";
    if (auto st = buildtools::write_file_mode(d / "license_keys.json", text, 0644); !st) die(st.error().message);
    std::fputs(std::format("throwaway key {} written to {}\n", license::key_id_of(key->point), d.string()).c_str(), stdout);
    return 0;
}

int issue(const Args& a) {
    const stdfs::path d = outside_repo(*a.dir);
    auto key = buildtools::load_p256(d / "private.pem");
    if (!key) die(key.error().message);
    const std::int64_t now = a.now ? int_arg(a.now, "--now") : static_cast<std::int64_t>(std::time(nullptr));
    license::License lic;
    auto id = crypto::random_bytes(16);
    if (!id) die(id.error().message);
    auto& b = *id;
    b[6] = (b[6] & std::byte{0x0F}) | std::byte{0x40};
    b[8] = (b[8] & std::byte{0x3F}) | std::byte{0x80};
    std::string hex;
    for (std::size_t i = 0; i < b.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) hex += '-';
        hex += std::format("{:02x}", std::to_integer<unsigned>(b[i]));
    }
    lic.id = hex;
    lic.key_id = license::key_id_of(key->point);
    lic.customer.name = *a.name;
    if (a.email && !a.email->empty()) lic.customer.email = *a.email;
    if (a.company && !a.company->empty()) lic.customer.company = *a.company;
    if (a.edition) {
        auto e = license::parse_edition(*a.edition);
        if (!e) die(std::format("argument --edition: invalid choice: '{}' (choose from 'personal', 'team', 'enterprise')", *a.edition), 2);
        lic.edition = *e;
    }
    lic.seats = a.seats ? int_arg(a.seats, "--seats") : 1;
    if (a.features) {
        std::string_view rest = *a.features;
        while (!rest.empty()) {
            const auto comma = rest.find(',');
            const std::string_view f = rest.substr(0, comma);
            if (!f.empty()) lic.features.emplace_back(f);
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    lic.issued = now;
    lic.not_before = now;
    if (a.days) {
        const auto n = int_arg(a.days, "--days");
        if (n != 0) lic.expires = now + n * license::kDay;
    }
    if (a.updates_days) {
        const auto n = int_arg(a.updates_days, "--updates-days");
        if (n != 0) lic.updates_until = now + n * license::kDay;
    }
    std::optional<std::string> machine = a.machine_code;
    if (a.this_machine) {
        machine = this_machine_code();
        if (machine->empty()) die("could not read this Mac's hardware UUID");
    }
    if (machine) {
        std::string m = *machine;
        for (auto& c : m) c = static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
        lic.machine = m;
    }
    lic.trial = a.trial;
    if (a.note && !a.note->empty()) lic.note = *a.note;
    auto payload = license::license_payload_json(lic);
    if (!payload) die(payload.error().message);
    const std::string text = sign_envelope(license::kLicensePrefix, *payload, *key);
    if (a.out) {
        const stdfs::path out = expand_user(*a.out);
        const stdfs::path parent = outside_repo(out.has_parent_path() ? out.parent_path().string() : std::string("."));
        if (auto st = buildtools::write_file_mode(parent / out.filename(), text + "\n", 0600); !st) die(st.error().message);
    }
    std::fputs((text + "\n").c_str(), stdout);
    return 0;
}

int revoke(const Args& a) {
    const stdfs::path d = outside_repo(*a.dir);
    auto key = buildtools::load_p256(d / "private.pem");
    if (!key) die(key.error().message);
    const std::int64_t now = a.now ? int_arg(a.now, "--now") : static_cast<std::int64_t>(std::time(nullptr));
    license::RevocationList list;
    list.key_id = license::key_id_of(key->point);
    list.issued = now;
    std::string reason = a.reason && !a.reason->empty() ? *a.reason : std::string("revoked");
    // Python slices 200 code points; cut on a UTF-8 boundary at most kMaxReason code points long.
    std::size_t cps = 0, cut = 0;
    while (cut < reason.size() && cps < kMaxReason) {
        ++cut;
        while (cut < reason.size() && (static_cast<unsigned char>(reason[cut]) & 0xC0u) == 0x80u) ++cut;
        ++cps;
    }
    reason.resize(cut);
    for (const auto& id : a.ids) list.revoked.push_back({id, reason, now});
    auto payload = license::revocation_payload_json(list);
    if (!payload) die(payload.error().message);
    std::fputs((sign_envelope(license::kRevokedPrefix, *payload, *key) + "\n").c_str(), stdout);
    return 0;
}

}   // namespace

int main(int argc, char** argv) {
    const auto a = parse(argc, argv);
    if (!a) {
        std::fputs(kUsage.data(), stderr);
        return 2;
    }
    if (a->cmd == "machine-code") {
        const std::string code = this_machine_code();
        const std::string line = (code.empty() ? std::string("could not read this Mac's hardware UUID") : code) + "\n";
        std::fputs(line.c_str(), stdout);
        return code.empty() ? 1 : 0;
    }
    if (a->cmd == "keygen") return keygen(*a);
    if (a->cmd == "issue") return issue(*a);
    if (a->cmd == "revoke") return revoke(*a);
    std::fputs(kUsage.data(), stderr);
    return 2;
}
