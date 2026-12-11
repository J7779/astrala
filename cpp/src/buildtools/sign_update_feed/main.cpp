#define __STDC_WANT_LIB_EXT1__ 1
// astrala-sign-update-feed: the owner's tool for Astrala's update feed (docs/UPDATES.md). Port of
// tools/sign_update_feed.py with the same subcommands, inputs, outputs and messages:
//
//   astrala-sign-update-feed keygen --out ~/Keys/astrala-update.key
//   astrala-sign-update-feed pubkey --key ~/Keys/astrala-update.key
//   astrala-sign-update-feed sign feed.json --key KEYFILE --feed-url https://.../feed.json [--download-host H]...
//                                 [--expires-days N] [--out signed.json]
//   astrala-sign-update-feed verify signed.json --public-key <base64> --feed-url https://.../feed.json [--download-host H]...
//
// The private key is read only from the file --key names (PEM PKCS#8 Ed25519, as the Python tool wrote it), never
// printed, and wiped after use. `sign` checks the feed with the app's own parse_feed and verifies the result with
// the app's own verifier (crypto::verify_update_feed) before writing it.
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/fs.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/json.hpp"
#include "astrala/crypto/update_feed.hpp"
#include "astrala/feat_helpers/appupdate.hpp"
#include "ed25519_sign.hpp"
#include "keyfile.hpp"

namespace {

namespace stdfs = std::filesystem;
using namespace astrala;

constexpr std::size_t kMaxFeedInput = 256 * 1024;   // appupdate MAX_FEED
constexpr double kMaxExpiresDays = 3650;

constexpr std::string_view kUsage =
    "usage: astrala-sign-update-feed {keygen,pubkey,sign,verify} ...\n"
    "  keygen --out KEYFILE\n"
    "  pubkey --key KEYFILE\n"
    "  sign FEED --key KEYFILE --feed-url URL [--download-host HOST]... [--expires-days N] [--out FILE]\n"
    "  verify FEED --public-key BASE64 --feed-url URL [--download-host HOST]...\n";

struct Args {
    std::string cmd;
    std::optional<std::string> feed, key, out, feed_url, public_key, expires_days, now;
    std::vector<std::string> hosts;
};

struct ToolError {
    std::string message;
};

void say(std::string_view s) { std::fwrite(s.data(), 1, s.size(), stdout); }

int error(std::string_view message) {
    std::fputs(std::format("error: {}\n", message).c_str(), stderr);
    return 1;
}

std::optional<Args> parse(int argc, char** argv) {
    if (argc < 2) return std::nullopt;
    Args a;
    a.cmd = argv[1];
    if (a.cmd != "keygen" && a.cmd != "pubkey" && a.cmd != "sign" && a.cmd != "verify") return std::nullopt;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto value = [&](std::optional<std::string>& slot) -> bool {
            if (i + 1 >= argc) return false;
            slot = argv[++i];
            return true;
        };
        bool ok = true;
        if (arg == "--out") ok = value(a.out);
        else if (arg == "--key") ok = value(a.key);
        else if (arg == "--feed-url") ok = value(a.feed_url);
        else if (arg == "--public-key") ok = value(a.public_key);
        else if (arg == "--expires-days") ok = value(a.expires_days);
        else if (arg == "--now") ok = value(a.now);   // tests: fixed signing time (unix seconds)
        else if (arg == "--download-host") {
            std::optional<std::string> h;
            ok = value(h);
            if (ok) a.hosts.push_back(*h);
        } else if (!arg.starts_with("-") && !a.feed && (a.cmd == "sign" || a.cmd == "verify")) a.feed = std::string(arg);
        else ok = false;
        if (!ok) return std::nullopt;
    }
    const bool complete = (a.cmd == "keygen" && a.out) || (a.cmd == "pubkey" && a.key) ||
                          (a.cmd == "sign" && a.feed && a.key && a.feed_url) ||
                          (a.cmd == "verify" && a.feed && a.public_key && a.feed_url);
    if (!complete) return std::nullopt;
    return a;
}

stdfs::path expand_user(const std::string& p) {
    if (p == "~" || p.starts_with("~/")) {
        const char* home = std::getenv("HOME");
        if (home != nullptr) return stdfs::path(home) / p.substr(p == "~" ? 1 : 2);
    }
    return p;
}

std::string stamp(std::int64_t t) {
    const std::time_t tt = static_cast<std::time_t>(t);
    std::tm tm{};
#if ASTRALA_WINDOWS
    gmtime_s(&tm, &tt);
#else
    gmtime_r(&tt, &tm);
#endif
    return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                       tm.tm_min, tm.tm_sec);
}

std::string summary(const Json& feed) {
    std::string platforms;
    for (const auto& [name, _] : feed["downloads"].members()) platforms += (platforms.empty() ? "" : ", ") + name;
    return std::format("version {}, released {}, issued {}{}, platforms {}{}", feed["version"].str(), feed["released"].str(),
                       feed["issued"].str(), feed["expires"].is_string() ? ", expires " + feed["expires"].str() : "",
                       platforms, feed["critical"].bool_or(false) ? ", critical" : "");
}

int keygen(const Args& a) {
    const stdfs::path out = expand_user(*a.out);
    const stdfs::path root(ASTRALA_REPO_ROOT);
    if (buildtools::inside_tree(root, out)) {
        return error(std::format("Refusing to write a private key inside the repository ({}). Choose a folder outside it.",
                                 stdfs::weakly_canonical(root).string()));
    }
    std::error_code ec;
    if (stdfs::exists(stdfs::symlink_status(out, ec))) return error(std::format("{} exists; not overwritten.", out.string()));
    auto seed = crypto::random_secure(buildtools::kEd25519SeedSize);
    if (!seed) return error(seed.error().message);
    const auto pem = buildtools::ed25519_pkcs8_pem(seed->view());
    if (auto st = buildtools::write_new_file(out, pem.view(), 0600); !st) return error(st.error().message);
    const std::string pub = buildtools::ed25519_public_base64(seed->view());
    say(std::format("Private key written to {} (mode 0600). Keep it offline; never commit it.\n", out.string()));
    say(std::format("Public key (put it in resources/update_feed.json \"public_key\"):\n{}\n", pub));
    return 0;
}

int pubkey(const Args& a) {
    auto seed = buildtools::load_ed25519_seed(expand_user(*a.key));
    if (!seed) return error(seed.error().message);
    say(buildtools::ed25519_public_base64(seed->view()) + "\n");
    return 0;
}

int sign(const Args& a) {
    auto text = fs::read_file(*a.feed, kMaxFeedInput);
    if (!text) return error(text.error().message);
    auto feed = Json::parse(*text);
    if (!feed) return error("The feed is not valid JSON.");
    if (!feed->is_object()) return error("The feed must be a JSON object.");
    std::int64_t now = std::time(nullptr);
    if (a.now) {
        char* end = nullptr;
        now = std::strtoll(a.now->c_str(), &end, 10);
        if (end == a.now->c_str() || *end != '\0' || now < 0) return error("--now must be unix seconds");
    }
    std::optional<double> days;
    if (a.expires_days) {
        char* end = nullptr;
        const double d = std::strtod(a.expires_days->c_str(), &end);
        if (end == a.expires_days->c_str() || *end != '\0' || !std::isfinite(d)) return error("--expires-days must be a number");
        days = d;
    }
    // body = feed without signature/issued/expires (insertion order kept), then issued, then expires.
    Json body = Json::object();
    for (const auto& [k, v] : feed->members()) {
        if (k != "signature" && k != "issued" && k != "expires") body.set(k, v);
    }
    body.set("issued", stamp(now));
    if (days) {
        if (!(*days > 0 && *days <= kMaxExpiresDays)) return error("--expires-days must be between 0 and 3650.");
        body.set("expires", stamp(now + static_cast<std::int64_t>(std::floor(*days * 86400.0))));
    }
    if (auto parsed = feat_helpers::appupdate::parse_feed(body, *a.feed_url, a.hosts); !parsed) {
        return error(std::format("The app would refuse this feed: {}", parsed.error().message));
    }
    auto seed = buildtools::load_ed25519_seed(expand_user(*a.key));
    if (!seed) return error(seed.error().message);
    const std::string canonical = crypto::update_feed_canonical(body);
    std::array<std::byte, buildtools::kEd25519SeedSize> s{};
    std::copy_n(seed->view().begin(), s.size(), s.begin());
    const auto sig = buildtools::ed25519_sign(s, crypto::as_bytes(canonical));
    crypto::secure_wipe(s);
    const std::string sig_text(reinterpret_cast<const char*>(sig.data()), sig.size());   // C boundary: bytes as chars
    Json signed_feed = body;
    signed_feed.set("signature", encoding::base64_encode(sig_text));
    const std::string out_text = python_json_dumps(signed_feed, PythonDumpOptions{.ensure_ascii = false, .indent = 2}) + "\n";
    // The app's own verifier must accept what we are about to publish.
    auto check = crypto::verify_update_feed(out_text, buildtools::ed25519_public_base64(seed->view()));
    if (!check) return error(std::format("internal: the signed feed does not verify: {}", check.error().message));
    const stdfs::path out = a.out ? stdfs::path(*a.out) : stdfs::path(*a.feed);
    if (auto st = buildtools::write_file_mode(out, out_text, 0644); !st) return error(st.error().message);
    say(std::format("Signed {}, issued {}{} -> {}\n", signed_feed["version"].str(), signed_feed["issued"].str(),
                    signed_feed["expires"].is_string() ? ", expires " + signed_feed["expires"].str() : "", out.string()));
    return 0;
}

int verify(const Args& a) {
    auto raw = fs::read_file(*a.feed, kMaxFeedInput + 1);
    if (!raw) return error(raw.error().message);
    auto data = crypto::verify_update_feed(*raw, *a.public_key);
    if (!data) return error(data.error().message);
    auto feed = feat_helpers::appupdate::parse_feed(*data, *a.feed_url, a.hosts);
    if (!feed) return error(feed.error().message);
    say(std::format("OK: signature valid; {}\n", summary(*feed)));
    return 0;
}

}   // namespace

int main(int argc, char** argv) {
    const auto a = parse(argc, argv);
    if (!a) {
        std::fputs(kUsage.data(), stderr);
        return 2;
    }
    if (a->cmd == "keygen") return keygen(*a);
    if (a->cmd == "pubkey") return pubkey(*a);
    if (a->cmd == "sign") return sign(*a);
    return verify(*a);
}
