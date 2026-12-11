// astrala-route-table: the route / authorization table of docs/SECURITY.md, generated from the C++ server.
// Port of tools/route_table.py. Instead of importing the Python app, it runs `astrala-server --routes` in server mode
// against a scratch data folder under <repo>/.test-data (never data/) and renders the same Markdown.
//
//   astrala-route-table [--server PATH] [--doc PATH]            print the table
//   astrala-route-table [--server PATH] [--doc PATH] --write    replace the appendix in docs/SECURITY.md
//   astrala-route-table [--server PATH] [--doc PATH] --check    exit 1 if docs/SECURITY.md is out of date
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>

#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"
#include "astrala/proc/process.hpp"
#include "text_tools.hpp"

namespace {

namespace stdfs = std::filesystem;
using namespace astrala;

constexpr std::size_t kMaxRoutesOutput = 16 * 1024 * 1024;
constexpr std::size_t kMaxDoc = 8 * 1024 * 1024;

int usage() {
    std::fputs("usage: astrala-route-table [--server PATH] [--doc PATH] [--write | --check]\n", stderr);
    return 2;
}

}   // namespace

#ifndef ASTRALA_DEFAULT_SERVER
#define ASTRALA_DEFAULT_SERVER ""   // astrala-server was not part of this configure: pass --server or ASTRALA_SERVER_BIN
#endif

int main(int argc, char** argv) {
    const stdfs::path root(ASTRALA_REPO_ROOT);
    stdfs::path server = ASTRALA_DEFAULT_SERVER;
    if (const char* env = std::getenv("ASTRALA_SERVER_BIN"); env != nullptr && env[0] == '/') server = env;
    stdfs::path doc = root / "docs" / "SECURITY.md";
    bool write = false, check = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--write") write = true;
        else if (a == "--check") check = true;
        else if (a == "--server" && i + 1 < argc) server = argv[++i];
        else if (a == "--doc" && i + 1 < argc) doc = argv[++i];
        else return usage();
    }
    if (write && check) return usage();
    if (server.empty() || !stdfs::is_regular_file(server)) {
        std::fputs(std::format("astrala-server not found ({}); give --server PATH\n", server.string()).c_str(), stderr);
        return 2;
    }
    std::error_code ec;
    server = stdfs::absolute(server, ec);

    // Scratch data folder (two levels deep under .test-data), server mode as route_table.py _scratch_env().
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const stdfs::path scratch = root / ".test-data" / "np07-route-table" / std::format("run-{}-{}", ::getpid(), stamp);
    const stdfs::path data = scratch / "data";
    stdfs::create_directories(data, ec);
    if (ec) {
        std::fputs(std::format("cannot create {}: {}\n", data.string(), ec.message()).c_str(), stderr);
        return 2;
    }
    const stdfs::path cfg = data / "astrala.toml";
    (void)fs::write_file_atomic(cfg, "mode = \"server\"\n[server]\nhost = \"127.0.0.1\"\npublic_url = \"http://127.0.0.1:1\"\n");
    (void)fs::write_file_atomic(data / "config.json", "{\"llama_app_imported\": true}\n");

    proc::SpawnOptions o;
    o.argv = {server.string(), "--config", cfg.string(), "--routes"};
    o.env = proc::Environment::from_parent({"HOME", "PATH", "LANG", "TMPDIR", "USER"});
    o.env.set("ASTRALA_DATA", data.string()).set("ASTRALA_CONFIG", cfg.string()).set("ASTRALA_ROOT", root.string());
    o.cwd = scratch;
    proc::CaptureLimits lim;
    lim.head_bytes = kMaxRoutesOutput;
    lim.tail_bytes = 0;
    lim.timeout = std::chrono::milliseconds(120'000);
    // stdout and stderr are merged by run_capture; the server prints feature errors on stderr after the JSON.
    o.err = proc::Stdio::null();
    auto run = proc::run_capture(std::move(o), lim);
    stdfs::remove_all(scratch, ec);
    if (!run || !run->status.exited || run->status.code != 0) {
        std::fputs(std::format("astrala-server --routes failed{}\n", run ? std::format(": {}", run->head.substr(0, 2000)) : "").c_str(), stderr);
        return 2;
    }
    // The JSON array is the first value of the output; anything after it (feature error lines) is reported.
    Json::ParseOptions po;
    po.allow_trailing_whitespace_only = false;
    po.max_bytes = kMaxRoutesOutput;
    auto parsed = Json::parse(run->head, po);
    if (!parsed) {
        std::fputs(std::format("astrala-server --routes did not print JSON: {}\n", parsed.error().message).c_str(), stderr);
        return 2;
    }
    auto rows = buildtools::route_rows(*parsed);
    if (!rows) {
        std::fputs(std::format("{}\n", rows.error().message).c_str(), stderr);
        return 2;
    }
    if (!rows->explicit_known) {
        std::fputs("note: astrala-server --routes gives no \"explicit\" field; every row is shown as classified\n", stderr);
    }
    const std::string table = buildtools::render_route_table(rows->rows);
    if (write || check) {
        auto text = fs::read_file(doc, kMaxDoc);
        if (!text) {
            std::fputs(std::format("{}\n", text.error().message).c_str(), stderr);
            return 2;
        }
        auto updated = buildtools::replace_route_table(*text, table);
        if (!updated) {
            std::fputs(std::format("{}\n", updated.error().message).c_str(), stderr);
            return 2;
        }
        if (check) {
            const bool same = *updated == *text;
            std::fputs(std::format("{} {}\n", doc.string(), same ? "route table is up to date" : "route table is out of date (run astrala-route-table --write)").c_str(), stdout);
            return same ? 0 : 1;
        }
        if (auto st = fs::write_file_atomic(doc, *updated, 0644); !st) {
            std::fputs(std::format("{}\n", st.error().message).c_str(), stderr);
            return 2;
        }
        std::fputs(std::format("wrote {}\n", doc.string()).c_str(), stdout);
        return 0;
    }
    std::fputs((table + "\n").c_str(), stdout);
    return 0;
}
