// astrala-shell-template: regenerates resources/templates/app.html from static/index.html (the markup the UI is
// designed against). Port of tools/make_shell_template.py; the server renders app.html with the signed-in user's
// bootstrap state and a CSP nonce.
//
//   astrala-shell-template [--root DIR] [--in FILE] [--out FILE] [--check]
//
// Defaults: --root is the repository, --in <root>/static/index.html, --out <root>/resources/templates/app.html.
// --check writes nothing and exits 1 when the output differs from what --out holds.
#include <cstdio>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>

#include "astrala/base/fs.hpp"
#include "text_tools.hpp"

int main(int argc, char** argv) {
    namespace stdfs = std::filesystem;
    using namespace astrala;
    stdfs::path root(ASTRALA_REPO_ROOT);
    std::optional<stdfs::path> in, out;
    bool check = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--root" && i + 1 < argc) root = argv[++i];
        else if (a == "--in" && i + 1 < argc) in = argv[++i];
        else if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a == "--check") check = true;
        else {
            std::fputs("usage: astrala-shell-template [--root DIR] [--in FILE] [--out FILE] [--check]\n", stderr);
            return 2;
        }
    }
    const stdfs::path src = in.value_or(root / "static" / "index.html");
    const stdfs::path dst = out.value_or(root / "resources" / "templates" / "app.html");
    auto text = fs::read_file(src, 4 * 1024 * 1024);
    if (!text) {
        std::fputs(std::format("{}\n", text.error().message).c_str(), stderr);
        return 1;
    }
    auto shell = buildtools::make_shell_template(*text);
    if (!shell) {
        std::fputs(std::format("{}\n", shell.error().message).c_str(), stderr);
        return 1;
    }
    if (check) {
        auto current = fs::read_file(dst, 4 * 1024 * 1024);
        const bool same = current && *current == *shell;
        std::fputs(std::format("{} {}\n", dst.string(), same ? "is up to date" : "is out of date").c_str(), stdout);
        return same ? 0 : 1;
    }
    if (auto st = fs::write_file_atomic(dst, *shell, 0644); !st) {
        std::fputs(std::format("{}\n", st.error().message).c_str(), stderr);
        return 1;
    }
    std::fputs(std::format("wrote {} {} bytes\n", dst.string(), buildtools::code_points(*shell)).c_str(), stdout);
    return 0;
}
