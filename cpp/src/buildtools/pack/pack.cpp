// astrala-pack: port of tools/build_macapp.py (build_cpp(), sign, check, dmg) for a bundle with no Python.
#include "pack.hpp"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>

#include "astrala/base/fs.hpp"
#include "astrala/crypto/update_feed.hpp"
#include "astrala/license/keys.hpp"
#include "keyfile.hpp"
#include "macho.hpp"
#include "plist.hpp"
#include "run.hpp"

namespace astrala::buildtools::pack {
namespace stdfs = std::filesystem;

namespace {

constexpr std::size_t kMaxJsonInput = 1024 * 1024;
constexpr std::size_t kSignBatch = 200;
constexpr std::string_view kCodesign = "/usr/bin/codesign";
constexpr std::string_view kEngineEntitlements =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n<dict>\n"
    "\t<!-- ad-hoc signed: no Team ID, so a program that loads a library of this bundle needs library validation off -->\n"
    "\t<key>com.apple.security.cs.disable-library-validation</key>\n\t<true/>\n"
    "</dict>\n</plist>\n";

struct Ctx {
    const Options& o;
    Json report = Json::object();
    Json missing = Json::array();
    Json left_out = Json::array();
    void log(std::string_view s) const {
        if (o.log) o.log(s);
    }
    void step(std::string_view s) const { log(std::format("==> {}", s)); }
    void miss(std::string_view what) {
        missing.push_back(std::string(what));
        log(std::format("    missing: {}", what));
    }
};

Status refuse(std::string message) { return fail("refused", std::move(message)); }

bool skip_common(std::string_view name, bool is_dir) {
    if (name == ".DS_Store" || name == "__pycache__" || name == ".pytest_cache" || name == ".git") return true;
    if (!is_dir) {
        for (std::string_view ext : {".py", ".pyc", ".pyo", ".pyd", ".pyi", ".pth"}) {
            if (name.ends_with(ext)) return true;
        }
    }
    return false;
}

std::string first_line(std::string_view s) {
    const auto nl = s.find('\n');
    std::string l(s.substr(0, nl));
    while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
    return l;
}

// The server's version from `astrala-server --version` ("Astrala 3.0.0").
Result<std::string> server_version(const stdfs::path& server, const stdfs::path& cwd) {
    auto out = run_ok({server.string(), "--version"}, std::chrono::seconds(30), cwd);
    if (!out) return std::unexpected(out.error());
    const std::string line = first_line(*out);
    return line;
}

std::vector<stdfs::path> machos_under(const stdfs::path& dir) {
    std::vector<stdfs::path> out;
    std::error_code ec;
    if (!stdfs::exists(dir, ec)) return out;
    for (stdfs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_symlink(ec) || !it->is_regular_file(ec)) continue;
        if (macho::is_macho_file(it->path())) out.push_back(it->path());
    }
    return out;
}

bool links_bundled_library(const stdfs::path& file) {
    auto f = macho::parse_file(file);
    if (!f || f->arm64() == nullptr) return false;
    const auto* s = f->arm64();
    if (s->filetype != macho::kFileExecute) return false;
    return std::ranges::any_of(s->dylibs, [](const macho::Dylib& d) { return d.path.starts_with("@"); });
}

Status sign(const std::vector<stdfs::path>& files, const std::optional<stdfs::path>& entitlements) {
    for (std::size_t i = 0; i < files.size(); i += kSignBatch) {
        std::vector<std::string> argv{std::string(kCodesign), "--force", "--sign", "-", "--options", "runtime", "--timestamp=none"};
        if (entitlements) {
            argv.emplace_back("--entitlements");
            argv.push_back(entitlements->string());
        }
        for (std::size_t j = i; j < std::min(files.size(), i + kSignBatch); ++j) argv.push_back(files[j].string());
        if (auto r = run_ok(argv); !r) return std::unexpected(r.error());
    }
    return {};
}

// Absolute LC_RPATHs out, @rpath dependencies pointed at `rpath`, `id` set (for a library).
Status relink(const stdfs::path& file, const std::string& add_rpath, const std::optional<std::string>& id,
              const std::vector<std::pair<std::string, std::string>>& changes) {
    auto f = macho::parse_file(file);
    if (!f || f->arm64() == nullptr) return fail("failed", std::format("{} is not an arm64 Mach-O", file.string()));
    std::vector<std::string> argv{"/usr/bin/install_name_tool"};
    bool have = false;
    for (const auto& r : f->arm64()->rpaths) {
        if (r == add_rpath) have = true;
        else if (!r.starts_with("@")) {
            argv.emplace_back("-delete_rpath");
            argv.push_back(r);
        }
    }
    if (!add_rpath.empty() && !have) {
        argv.emplace_back("-add_rpath");
        argv.push_back(add_rpath);
    }
    if (id) {
        argv.emplace_back("-id");
        argv.push_back(*id);
    }
    for (const auto& [from, to] : changes) {
        argv.emplace_back("-change");
        argv.push_back(from);
        argv.push_back(to);
    }
    if (argv.size() == 1) return {};
    argv.push_back(file.string());
    if (auto r = run_ok(argv); !r) return std::unexpected(r.error());
    return {};
}

Status copy_one(const stdfs::path& from, const stdfs::path& to) {
    std::error_code ec;
    stdfs::create_directories(to.parent_path(), ec);
    stdfs::copy_file(from, to, stdfs::copy_options::overwrite_existing, ec);
    if (!ec) stdfs::permissions(to, stdfs::status(from, ec).permissions() & ~stdfs::perms::others_write & ~stdfs::perms::group_write, ec);
    if (ec) return fail("failed", std::format("cannot copy {}: {}", from.string(), ec.message()));
    return {};
}

std::string stamp_date(std::time_t t) {
    std::tm tm{};
#if ASTRALA_WINDOWS
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return std::format("{:04}-{:02}-{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

}   // namespace

Options defaults(const stdfs::path& repo) {
    Options o;
    o.repo = repo;
    o.server = repo / "cpp" / "build-wp01-rel" / "src" / "server" / "astrala-server";
    if (stdfs::is_regular_file(repo / "engines" / "build" / "bin" / "astrala-engine")) o.engine = repo / "engines" / "build" / "bin" / "astrala-engine";
    o.static_dir = repo / "static";
    o.templates_dir = repo / "resources" / "templates";
    o.agent_templates_dir = repo / "resources" / "agent_templates";
    o.macapp_dir = repo / "macapp";
    o.icon = repo / "static" / "brand" / "icon-512.png";
    o.extra_files = {repo / "astrala.example.toml", repo / "README.md"};
    return o;
}

Result<std::string> update_feed_json(const Options& o) {
    const bool any = o.update_url || o.update_public_key || !o.update_hosts.empty();
    if (!any) {
        const stdfs::path src = o.repo / "resources" / "update_feed.json";
        if (auto text = fs::read_file(src, kMaxJsonInput)) return *text;
        return std::string("{\n  \"_comment\": \"No update checks in this build.\",\n  \"url\": \"\",\n  \"public_key\": \"\",\n  \"download_hosts\": []\n}\n");
    }
    if (!o.update_url || !o.update_public_key) return fail("refused", "--update-url and --update-public-key go together");
    const std::string& url = *o.update_url;
    if (!url.starts_with("https://")) return fail("refused", "--update-url must be an https:// address");
    const std::string_view rest = std::string_view(url).substr(8);
    const std::string_view host_port = rest.substr(0, rest.find('/'));
    if (host_port.empty() || host_port.find('@') != std::string_view::npos ||
        (host_port.find(':') != std::string_view::npos && !host_port.ends_with(":443"))) {
        return fail("refused", "--update-url must name a host on the standard port, without credentials");
    }
    if (auto key = crypto::update_feed_public_key(*o.update_public_key); !key) {
        return fail("refused", std::format("--update-public-key: {}", key.error().message));
    }
    Json hosts = Json::array();
    for (const auto& h : o.update_hosts) {
        if (h.empty() || h.find_first_of("/:@ ") != std::string::npos) return fail("refused", std::format("bad --update-download-host {}", h));
        hosts.push_back(h);
    }
    Json j = Json::object({{"_comment", "Written by astrala-pack. See docs/UPDATES.md."},
                           {"url", url},
                           {"public_key", *o.update_public_key},
                           {"download_hosts", hosts}});
    return python_json_dumps(j, PythonDumpOptions{.indent = 2}) + "\n";
}

Result<std::string> license_keys_json(const Options& o, std::int64_t now) {
    Json data;
    if (o.license_keys) {
        auto text = fs::read_file(*o.license_keys, kMaxJsonInput);
        if (!text) return fail("refused", std::format("--license-keys: {}", text.error().message));
        auto parsed = Json::parse(*text);
        if (!parsed || !parsed->is_object()) return fail("refused", "--license-keys: not a JSON object");
        data = std::move(*parsed);
    } else {
        if (o.license_required) return fail("refused", "--license-required needs --license-keys FILE");
        auto text = fs::read_file(o.repo / "resources" / "license_keys.json", kMaxJsonInput);
        if (!text) return std::string("{\n  \"required\": false,\n  \"released\": null,\n  \"keys\": []\n}\n");
        auto parsed = Json::parse(*text);
        if (!parsed || !parsed->is_object()) return fail("refused", "resources/license_keys.json is not a JSON object");
        data = std::move(*parsed);
    }
    if (data["_comment"].is_string() && data["_comment"].str().find("THROWAWAY") != std::string::npos) {
        return fail("refused", "throwaway developer keys (astrala-dev-license) are never put into an app; a bundled app refuses them");
    }
    const Json& keys = data["keys"];
    if (!keys.is_null() && !keys.is_array()) return fail("refused", "license keys: \"keys\" is not a list");
    Json out_keys = Json::array();
    for (const Json& k : keys.items()) {
        if (!k.is_object() || !k["public_key_pem"].is_string()) return fail("refused", "license keys: a key needs public_key_pem");
        std::optional<std::int64_t> retired;
        if (k["retired_after"].is_int() && k["retired_after"].int_or(-1) >= 0) retired = k["retired_after"].int_or(0);
        auto key = license::public_key_from_pem(k["public_key_pem"].str(), retired);
        if (!key) return fail("refused", std::format("license keys: {}", key.error().message));
        out_keys.push_back(k);
    }
    const bool required = o.license_required || (data["required"].is_bool() && data["required"].bool_or(false));
    if (required && out_keys.size() == 0) return fail("refused", "licensing is required but no licence key was given");
    Json released = nullptr;
    if (o.license_released) released = *o.license_released;
    else if (o.license_keys) released = now;
    else if (data["released"].is_int()) released = data["released"];
    Json j = Json::object({{"_comment", o.license_keys ? "Written by astrala-pack: the vendor's licence public keys."
                                                       : data["_comment"].string_or("No licence keys in this build.")},
                           {"required", required},
                           {"released", released},
                           {"keys", out_keys}});
    return python_json_dumps(j, PythonDumpOptions{.indent = 2}) + "\n";
}

Result<BundleReport> check_app(const stdfs::path& app) {
    // An ad-hoc signed program that loads a library of the bundle needs library validation off (no Team ID to match);
    // that one entitlement is allowed for exactly those programs, nothing else anywhere.
    BundleCheckOptions co;
    std::error_code ec;
    const stdfs::path root = stdfs::weakly_canonical(app, ec);
    for (const auto& f : machos_under(root)) {
        if (links_bundled_library(f)) {
            co.entitlements.push_back({f.lexically_relative(root).string(), {std::string(kLibraryValidationKey)}});
        }
    }
    return check_bundle(root, co);
}

namespace {

Status fail_check(Ctx& c, const BundleReport& rep, std::string_view where) {
    Json problems = Json::array();
    std::string text;
    for (const auto& f : rep.python) {
        problems.push_back(std::format("python: {}: {}", f.path, f.problem));
        text += std::format("\n  python: {}: {}", f.path, f.problem);
    }
    for (const auto& f : rep.hardening) {
        problems.push_back(std::format("hardening: {}: {}", f.path, f.problem));
        text += std::format("\n  hardening: {}: {}", f.path, f.problem);
    }
    c.report.set("check_problems", problems);
    return fail("failed", std::format("the check of {} failed:{}", where, text));
}

Status build(Ctx& c, const stdfs::path& work, const stdfs::path& app, std::string& version_out) {
    const Options& o = c.o;
    const stdfs::path contents = app / "Contents";
    const stdfs::path res = contents / "Resources";
    const stdfs::path code = app / kAppRootRel;
    std::error_code ec;
    stdfs::create_directories(contents / "MacOS", ec);
    stdfs::create_directories(code, ec);

    // 1. the C++ server (required)
    c.step("C++ server");
    auto sf = macho::parse_file(o.server);
    if (!sf || sf->arm64() == nullptr) return refuse(std::format("{} is not an arm64 astrala-server (build cpp/ in Release first)", o.server.string()));
    for (const auto& d : sf->arm64()->dylibs) {
        if (!d.path.starts_with("/usr/lib/") && !d.path.starts_with("/System/")) {
            return refuse(std::format("astrala-server links a library outside the system: {}", d.path));
        }
    }
    const stdfs::path server = app / kServerRel;
    if (auto st = copy_one(o.server, server); !st) return st;
    auto sv = server_version(server, work);
    if (!sv) return fail("failed", std::format("astrala-server --version: {}", sv.error().message));
    std::string version = o.version.value_or("");
    if (version.empty()) {
        const auto sp = sv->rfind(' ');
        version = sp == std::string::npos ? *sv : sv->substr(sp + 1);
    }
    auto pv = parse_version(version);
    if (!pv) return refuse(pv.error().message);
    version_out = version;
    c.report.set("server_version", *sv);
    c.log(std::format("    {} -> {} ({}, system libraries only; {})", o.server.string(), kServerRel, human_size(tree_size(server)), *sv));

    // 2. helper executables (C++: interpreter, custom_tool, template, browser), the command-line programs next to the
    //    server, the engine program astrala-engine (llama.cpp, whisper.cpp, stable-diffusion.cpp, acestep.cpp)
    c.step("Helpers, tools and engines");
    Json helpers = Json::array();
    if (o.helpers_dir && stdfs::is_directory(*o.helpers_dir)) {
        for (const auto& e : stdfs::directory_iterator(*o.helpers_dir, ec)) {
            if (e.is_symlink(ec) || !e.is_regular_file(ec) || !macho::is_macho_file(e.path())) continue;
            auto hf = macho::parse_file(e.path());
            if (!hf || hf->arm64() == nullptr || hf->arm64()->filetype != macho::kFileExecute) continue;
            if (auto st = copy_one(e.path(), app / kHelpersRel / e.path().filename()); !st) return st;
            helpers.push_back(e.path().filename().string());
        }
        if (helpers.size() == 0) c.miss(std::format("helper executables: none in {}", o.helpers_dir->string()));
    } else {
        c.miss("helper executables: not given (--helpers DIR)");
    }
    c.report.set("helpers", helpers);
    Json tools = Json::array();
    for (const auto& t : o.tools) {
        const std::string leaf = t.filename().string();
        if (leaf == "astrala-server" || leaf == "Astrala") return refuse(std::format("--tool {}: that name is reserved", t.string()));
        auto tf = macho::parse_file(t);
        if (!tf || tf->arm64() == nullptr || tf->arm64()->filetype != macho::kFileExecute)
            return refuse(std::format("--tool {}: not an arm64 executable", t.string()));
        if (auto st = copy_one(t, app / "Contents" / "MacOS" / leaf); !st) return st;
        tools.push_back(leaf);
    }
    c.report.set("tools", tools);
    if (o.engine) {
        // astrala-engine: one arm64 executable (the four engines, each with its own ggml, cpp/src/engine), next to the
        // server; signed with the rest of the bundle (hardened runtime).
        const stdfs::path e = *o.engine;
        if (e.filename() != "astrala-engine" || stdfs::is_symlink(e, ec) || !stdfs::is_regular_file(e, ec))
            return refuse(std::format("--engine {}: not a regular file named astrala-engine", e.string()));
        auto ef = macho::parse_file(e);
        if (!ef || ef->arm64() == nullptr || ef->arm64()->filetype != macho::kFileExecute)
            return refuse(std::format("--engine {}: not an arm64 executable named astrala-engine", e.string()));
        const stdfs::path dest = app / kEngineRel;
        if (auto st = copy_one(e, dest); !st) return st;
        if (auto st = relink(dest, "", std::nullopt, {}); !st) return st;
        c.report.set("engine", Json("astrala-engine"));
        // Its pins (engines/MANIFEST.md) and the upstream licence texts (engines/build/licenses, written by
        // engines/build.sh) travel with it.
        const stdfs::path engines_root = e.parent_path().parent_path().parent_path();   // engines/build/bin/x -> engines
        if (const stdfs::path manifest = engines_root / "MANIFEST.md"; stdfs::is_regular_file(manifest, ec)) {
            if (auto st = copy_one(manifest, app / kEngineLicensesRel / "MANIFEST.md"); !st) return st;
        } else {
            c.miss("engines/MANIFEST.md (the engine's pins and licences): not found (use engines/build/bin/astrala-engine)");
        }
        Json licences = Json::array();
        if (const stdfs::path lic = e.parent_path().parent_path() / "licenses"; stdfs::is_directory(lic, ec)) {
            for (const auto& f : stdfs::directory_iterator(lic, ec)) {
                if (f.is_symlink(ec) || !f.is_regular_file(ec)) continue;
                if (auto st = copy_one(f.path(), app / kEngineLicensesRel / f.path().filename()); !st) return st;
                licences.push_back(f.path().filename().string());
            }
        }
        if (licences.size() == 0) c.miss("engine licence texts: none next to the engine (engines/build/licenses, run engines/build.sh)");
        c.report.set("engine_licenses", licences);
    } else {
        c.miss("engine program: not given (--engine FILE, normally engines/build/bin/astrala-engine)");
    }

    // 3. program files read at run time (ASTRALA_ROOT = Contents/Resources/app)
    c.step("Program files");
    Json items = Json::array();
    struct Item {
        stdfs::path src;
        stdfs::path dst;
    };
    const std::vector<Item> trees{{o.static_dir, code / "static"},
                                  {o.templates_dir, code / "resources" / "templates"},
                                  {o.agent_templates_dir, code / "resources" / "agent_templates"}};
    for (const auto& t : trees) {
        if (!stdfs::is_directory(t.src)) return refuse(std::format("missing for the app: {}", t.src.string()));
        std::vector<std::string> skipped;
        if (auto st = copy_tree(t.src, t.dst, skip_common, &skipped); !st) return st;
        for (const auto& s : skipped) c.left_out.push_back(t.dst.lexically_relative(code).string() + "/" + s);
        items.push_back(t.dst.lexically_relative(code).string());
    }
    for (const auto& f : o.extra_files) {
        if (!stdfs::is_regular_file(f)) {
            c.miss(std::format("{} (optional file)", f.filename().string()));
            continue;
        }
        if (auto st = copy_one(f, code / f.filename()); !st) return st;
        items.push_back(f.filename().string());
    }
    auto feed = update_feed_json(o);
    if (!feed) return std::unexpected(feed.error());
    auto keys = license_keys_json(o, static_cast<std::int64_t>(std::time(nullptr)));
    if (!keys) return std::unexpected(keys.error());
    if (auto st = fs::write_file_atomic(code / "resources" / "update_feed.json", *feed, 0644); !st) return st;
    if (auto st = fs::write_file_atomic(code / "resources" / "license_keys.json", *keys, 0644); !st) return st;
    items.push_back("resources/update_feed.json");
    items.push_back("resources/license_keys.json");
    c.report.set("items", items);
    auto feed_json = Json::parse(*feed);
    auto keys_json = Json::parse(*keys);
    c.report.set("update_checks", feed_json && !(*feed_json)["url"].str().empty());
    c.report.set("license_required", keys_json && (*keys_json)["required"].bool_or(false));
    c.report.set("license_keys", keys_json ? static_cast<std::int64_t>((*keys_json)["keys"].size()) : 0);

    // 4. minimum macOS: the highest of the Swift floor and every bundled Mach-O's build version
    std::uint32_t minos = (14u << 16);
    for (const auto& f : machos_under(contents)) {
        if (auto mf = macho::parse_file(f); mf && mf->arm64() != nullptr) minos = std::max(minos, mf->arm64()->minos);
    }
    const std::string min_macos = macho::version_text(minos);
    Json info = Json::object({{"version", version}, {"server", "cpp"}, {"server_version", *sv}, {"python", nullptr},
                              {"built", stamp_date(std::time(nullptr))}, {"min_macos", min_macos}});
    if (auto st = fs::write_file_atomic(res / "build-info.json", python_json_dumps(info, PythonDumpOptions{.indent = 2}) + "\n", 0644); !st) return st;

    // 5. the menu bar app
    c.step("Menu bar app");
    std::vector<std::string> swift{"/usr/bin/swiftc", "-O", "-swift-version", "5", "-target", "arm64-apple-macos" + min_macos,
                                   "-framework", "AppKit", "-framework", "ServiceManagement", "-framework", "UserNotifications"};
    std::vector<std::string> sources;
    for (const auto& e : stdfs::directory_iterator(o.macapp_dir / "Sources", ec)) {
        if (e.path().extension() == ".swift") sources.push_back(e.path().string());
    }
    std::ranges::sort(sources);
    if (sources.empty()) return refuse(std::format("no Swift sources in {}", (o.macapp_dir / "Sources").string()));
    swift.insert(swift.end(), sources.begin(), sources.end());
    swift.emplace_back("-o");
    swift.push_back((app / kAppExeRel).string());
    if (auto r = run_ok(swift, std::chrono::minutes(15), work); !r) return std::unexpected(r.error());
    const stdfs::path iconset = work / "icon.iconset";
    stdfs::create_directories(iconset, ec);
    for (int px : {16, 32, 128, 256, 512}) {
        for (int scale : {1, 2}) {
            const int size = px * scale;
            if (size > 512) continue;
            const std::string name = std::format("icon_{}x{}{}.png", px, px, scale == 2 ? "@2x" : "");
            if (auto r = run_ok({"/usr/bin/sips", "-z", std::to_string(size), std::to_string(size), o.icon.string(), "--out",
                                 (iconset / name).string()});
                !r) {
                return std::unexpected(r.error());
            }
        }
    }
    if (auto r = run_ok({"/usr/bin/iconutil", "-c", "icns", iconset.string(), "-o", (res / "Astrala.icns").string()}); !r) {
        return std::unexpected(r.error());
    }
    stdfs::remove_all(iconset, ec);
    auto tpl = fs::read_file(o.macapp_dir / "Info.plist", kMaxJsonInput);
    if (!tpl) return refuse(std::format("Info.plist template: {}", tpl.error().message));
    auto plist = make_info_plist(*tpl, pv->first, pv->second, min_macos);
    if (!plist) return std::unexpected(plist.error());
    if (auto st = fs::write_file_atomic(contents / "Info.plist", *plist, 0644); !st) return st;
    if (auto st = fs::write_file_atomic(contents / "PkgInfo", "APPL????", 0644); !st) return st;
    c.report.set("min_macos", min_macos);

    // 6. signing, inside out; ad hoc only (no identity, no keychain)
    c.step("Signing (ad hoc, hardened runtime)");
    const stdfs::path ent = work / "library-validation.entitlements";
    if (auto st = fs::write_file_atomic(ent, kEngineEntitlements, 0644); !st) return st;
    std::vector<stdfs::path> plain, with_ent;
    for (const auto& f : machos_under(contents)) {
        if (f == app / kAppExeRel) continue;
        (links_bundled_library(f) ? with_ent : plain).push_back(f);
    }
    std::ranges::sort(plain, [](const stdfs::path& a, const stdfs::path& b) {
        return std::distance(a.begin(), a.end()) > std::distance(b.begin(), b.end());
    });
    if (auto st = sign(plain, std::nullopt); !st) return st;
    if (auto st = sign(with_ent, ent); !st) return st;
    if (auto st = sign({app}, o.macapp_dir / "app.entitlements"); !st) return st;
    c.report.set("signed_items", static_cast<std::int64_t>(plain.size() + with_ent.size() + 1));
    Json ent_files = Json::array();
    for (const auto& f : with_ent) ent_files.push_back(f.lexically_relative(app).string());
    c.report.set("library_validation_off", ent_files);
    return {};
}

}   // namespace

Result<Json> pack(const Options& o) {
    Ctx c{o};
    const auto t0 = std::chrono::steady_clock::now();
    std::error_code ec;
    if (o.out.empty()) return fail("refused", "--out is required");
    const stdfs::path out = stdfs::absolute(o.out, ec).lexically_normal();
    if (!o.allow_dist && inside_tree(o.repo / "dist", out)) return fail("refused", "refusing to write into dist/ (pass --allow-dist for a release build)");
    if (inside_tree(out, o.repo)) return fail("refused", "--out must not contain the source tree");
    if (!stdfs::is_regular_file(o.server)) return fail("refused", std::format("{} is not a built astrala-server (build cpp/ in Release first).", o.server.string()));
#if defined(__aarch64__) || defined(__arm64__)
#else
    return fail("refused", "Astrala.app is built for Apple silicon (arm64) only.");
#endif
    const stdfs::path work = out / ".build";
    stdfs::remove_all(work, ec);
    stdfs::create_directories(work, ec);
    if (ec) return fail("failed", std::format("cannot create {}: {}", work.string(), ec.message()));
    const stdfs::path app = work / "Astrala.app";
    const stdfs::path final_app = out / "Astrala.app";
    stdfs::remove_all(final_app, ec);
    for (const auto& e : stdfs::directory_iterator(out, ec)) {
        const std::string n = e.path().filename().string();
        if (n.starts_with("Astrala-") && n.ends_with(".dmg")) stdfs::remove(e.path(), ec);
    }
    c.step(std::format("Astrala (C++, no Python) -> {}  (signing: ad-hoc)", out.string()));
    std::string version;
    if (auto st = build(c, work, app, version); !st) return std::unexpected(st.error());

    c.step("Checks: no Python, hardening of every Mach-O, signatures");
    auto rep = check_app(app);
    if (!rep) return std::unexpected(rep.error());
    if (!rep->ok()) return std::unexpected(fail_check(c, *rep, "the app").error());
    c.log(std::format("    {} files, {} Mach-O files: no Python; PIE, stack protection, no W+X segments, bundle-local "
                      "library paths, hardened runtime: ok", rep->files, rep->machos));
    if (auto r = run_ok({std::string(kCodesign), "--verify", "--deep", "--strict", "--verbose=2", app.string()}); !r) {
        return std::unexpected(r.error());
    }
    auto spctl = run_tool({"/usr/sbin/spctl", "--assess", "--type", "execute", "-vv", app.string()});
    std::string gate = spctl ? spctl->output : std::string("spctl did not run");
    for (std::size_t p; (p = gate.find(app.string())) != std::string::npos;) gate.replace(p, app.string().size(), "Astrala.app");
    while (!gate.empty() && (gate.back() == '\n' || gate.back() == ' ')) gate.pop_back();
    c.log(std::format("    codesign --verify --deep --strict: ok\n    spctl: {}", gate));
    stdfs::rename(app, final_app, ec);
    if (ec) return fail("failed", std::format("cannot move the app to {}: {}", final_app.string(), ec.message()));
    c.report.set("app", final_app.string());
    c.report.set("app_size", static_cast<std::int64_t>(tree_size(final_app)));
    c.report.set("version", version);
    c.report.set("server", "cpp");
    c.report.set("python", nullptr);
    c.report.set("spctl", gate);
    c.report.set("files", static_cast<std::int64_t>(rep->files));
    c.report.set("macho_files", static_cast<std::int64_t>(rep->machos));

    if (!o.skip_dmg) {
        c.step("Disk image");
        const stdfs::path stage = work / "dmg";
        const stdfs::path dmg = out / std::format("Astrala-{}.dmg", version);
        stdfs::create_directories(stage, ec);
        if (auto r = run_ok({"/usr/bin/ditto", final_app.string(), (stage / "Astrala.app").string()}); !r) return std::unexpected(r.error());
        stdfs::create_symlink("/Applications", stage / "Applications", ec);
        if (auto r = run_ok({"/usr/bin/hdiutil", "create", "-volname", "Astrala", "-srcfolder", stage.string(), "-fs", "HFS+",
                             "-format", "ULFO", "-ov", dmg.string()},
                            std::chrono::minutes(30));
            !r) {
            return std::unexpected(r.error());
        }
        stdfs::remove_all(stage, ec);
        const stdfs::path mnt = work / "mnt";
        stdfs::create_directories(mnt, ec);
        if (auto r = run_ok({"/usr/bin/hdiutil", "attach", "-readonly", "-nobrowse", "-noautoopen", "-mountpoint", mnt.string(), dmg.string()});
            !r) {
            return std::unexpected(r.error());
        }
        Status verified = [&]() -> Status {
            std::vector<std::string> names;
            for (const auto& e : stdfs::directory_iterator(mnt, ec)) {
                const std::string n = e.path().filename().string();
                if (!n.starts_with(".")) names.push_back(n);
            }
            std::ranges::sort(names);
            if (names != std::vector<std::string>{"Applications", "Astrala.app"}) return fail("failed", "unexpected disk image contents");
            if (stdfs::read_symlink(mnt / "Applications", ec) != "/Applications") return fail("failed", "the Applications link does not point to /Applications");
            if (auto r = run_ok({std::string(kCodesign), "--verify", "--deep", "--strict", (mnt / "Astrala.app").string()}); !r) {
                return std::unexpected(r.error());
            }
            auto mrep = check_app(mnt / "Astrala.app");
            if (!mrep) return std::unexpected(mrep.error());
            if (!mrep->ok()) return fail_check(c, *mrep, "the app inside the disk image");
            return {};
        }();
        (void)run_tool({"/usr/bin/hdiutil", "detach", mnt.string()});
        if (!verified) return std::unexpected(verified.error());
        c.log("    mounted read-only: [Applications, Astrala.app]; signature and check inside the image: ok");
        c.report.set("dmg", dmg.string());
        c.report.set("dmg_size", static_cast<std::int64_t>(tree_size(dmg)));
    }
    stdfs::remove_all(work, ec);
    c.report.set("missing", c.missing);
    c.report.set("left_out", c.left_out);
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count();
    c.report.set("seconds", static_cast<std::int64_t>(secs));
    (void)fs::write_file_atomic(out / "pack-report.json", python_json_dumps(c.report, PythonDumpOptions{.indent = 2}) + "\n", 0644);
    c.step(std::format("Done in {} s: Astrala.app {}{}", secs, human_size(tree_size(final_app)),
                       c.report.contains("dmg") ? std::format(", {} {}", stdfs::path(c.report["dmg"].str()).filename().string(),
                                                              human_size(tree_size(c.report["dmg"].str())))
                                                : std::string()));
    return c.report;
}

}   // namespace astrala::buildtools::pack
