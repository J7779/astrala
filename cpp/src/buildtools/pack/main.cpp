// astrala-pack: builds Astrala.app and Astrala-<version>.dmg for the C++ product, with no Python inside.
// Port of tools/build_macapp.py; see pack.hpp for the layout. Ad-hoc signing only: no identity, no keychain, no
// notarisation (the owner signs and notarises a release separately).
//
//   astrala-pack --out DIR [--server PATH] [--version X] [--helpers DIR] [--tool PATH]...
//                [--engine FILE] [--static DIR] [--templates DIR] [--agent-templates DIR] [--macapp DIR]
//                [--icon PNG] [--license-keys FILE] [--license-required] [--license-released UNIX]
//                [--update-url URL --update-public-key BASE64 [--update-download-host HOST]...] [--skip-dmg]
//                [--allow-dist]
//   astrala-pack --check APP        only the check step on an existing app (exit 1 on any finding)
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <format>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"
#include "pack.hpp"
#include "run.hpp"

namespace {

using namespace astrala;
namespace stdfs = std::filesystem;

constexpr std::string_view kUsage =
    "usage: astrala-pack --out DIR [--server PATH] [--version X] [--helpers DIR] [--tool PATH]...\n"
    "                    [--engine FILE] [--static DIR] [--templates DIR] [--agent-templates DIR]\n"
    "                    [--macapp DIR] [--icon PNG] [--license-keys FILE] [--license-required]\n"
    "                    [--license-released UNIX] [--update-url URL --update-public-key BASE64\n"
    "                    [--update-download-host HOST]...] [--skip-dmg] [--allow-dist]\n"
    "       astrala-pack --check APP\n";

int usage() {
    std::fputs(kUsage.data(), stderr);
    return 2;
}

int check_only(const stdfs::path& app) {
    auto rep = buildtools::pack::check_app(app);
    if (!rep) {
        std::fputs(std::format("check: {}\n", rep.error().message).c_str(), stderr);
        return 2;
    }
    for (const auto& f : rep->python) std::fputs(std::format("python: {}: {}\n", f.path, f.problem).c_str(), stdout);
    for (const auto& f : rep->hardening) std::fputs(std::format("hardening: {}: {}\n", f.path, f.problem).c_str(), stdout);
    std::fputs(std::format("{} files, {} Mach-O files, {} Python findings, {} hardening findings\n", rep->files,
                           rep->machos, rep->python.size(), rep->hardening.size())
                   .c_str(),
               stdout);
    // The signature seals every file: a changed, added or removed file anywhere in the app fails here.
    auto sig = buildtools::run_tool({"/usr/bin/codesign", "--verify", "--deep", "--strict", app.string()}, std::chrono::minutes(5));
    const bool sealed = sig && sig->code == 0;
    std::fputs(sealed ? "codesign --verify --deep --strict: ok\n"
                      : std::format("codesign --verify --deep --strict: FAILED\n{}\n", sig ? sig->output : sig.error().message).c_str(),
               stdout);
    return rep->ok() && sealed ? 0 : 1;
}

}   // namespace

int main(int argc, char** argv) {
    buildtools::pack::Options o = buildtools::pack::defaults(stdfs::weakly_canonical(stdfs::path(ASTRALA_REPO_ROOT)));
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> std::optional<std::string> {
            if (i + 1 >= argc) return std::nullopt;
            return std::string(argv[++i]);
        };
        auto path_arg = [&](stdfs::path& slot) {
            auto v = next();
            if (!v) return false;
            slot = *v;
            return true;
        };
        auto opt_path = [&](std::optional<stdfs::path>& slot) {
            auto v = next();
            if (!v) return false;
            slot = stdfs::path(*v);
            return true;
        };
        bool ok = true;
        if (a == "--check") {
            auto v = next();
            return v ? check_only(*v) : usage();
        } else if (a == "--out") ok = path_arg(o.out);
        else if (a == "--server") ok = path_arg(o.server);
        else if (a == "--version") {
            o.version = next();
            ok = o.version.has_value();
        } else if (a == "--helpers") ok = opt_path(o.helpers_dir);
        else if (a == "--tool") {
            auto v = next();
            ok = v.has_value();
            if (ok) o.tools.emplace_back(*v);
        }
        else if (a == "--engine") ok = opt_path(o.engine);
        else if (a == "--static") ok = path_arg(o.static_dir);
        else if (a == "--templates") ok = path_arg(o.templates_dir);
        else if (a == "--agent-templates") ok = path_arg(o.agent_templates_dir);
        else if (a == "--macapp") ok = path_arg(o.macapp_dir);
        else if (a == "--icon") ok = path_arg(o.icon);
        else if (a == "--license-keys") ok = opt_path(o.license_keys);
        else if (a == "--license-required") o.license_required = true;
        else if (a == "--license-released") {
            auto v = next();
            char* end = nullptr;
            const long long n = v ? std::strtoll(v->c_str(), &end, 10) : -1;
            ok = v && end != v->c_str() && *end == '\0' && n >= 0;
            if (ok) o.license_released = n;
        } else if (a == "--update-url") {
            o.update_url = next();
            ok = o.update_url.has_value();
        } else if (a == "--update-public-key") {
            o.update_public_key = next();
            ok = o.update_public_key.has_value();
        } else if (a == "--update-download-host") {
            auto v = next();
            ok = v.has_value();
            if (ok) o.update_hosts.push_back(*v);
        } else if (a == "--skip-dmg") o.skip_dmg = true;
        else if (a == "--allow-dist") o.allow_dist = true;
        else if (a == "-h" || a == "--help") {
            std::fputs(kUsage.data(), stdout);
            return 0;
        } else ok = false;
        if (!ok) return usage();
    }
    if (o.out.empty()) return usage();
    o.log = [](std::string_view line) {
        std::fputs(std::string(line).append("\n").c_str(), stdout);
        std::fflush(stdout);
    };
    auto r = buildtools::pack::pack(o);
    if (!r) {
        std::fputs(std::format("\nBUILD FAILED: {}\n", r.error().message).c_str(), stderr);
        return 1;
    }
    Json shown = *r;
    for (std::string_view k : {"app_size", "dmg_size"}) {
        if (shown.contains(k)) shown.set(k, buildtools::human_size(static_cast<std::uint64_t>(shown[k].int_or(0))));
    }
    std::fputs((python_json_dumps(shown, PythonDumpOptions{.indent = 2}) + "\n").c_str(), stdout);
    return 0;
}
