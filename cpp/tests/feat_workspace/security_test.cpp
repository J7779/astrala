// Ports of tests/security/test_round6_agents.py AG-1 / AG-2 / AG-6 for the workspace side, hostile input to the
// front-matter, skill and command parsers, and a fixed-seed mutation loop over them (run under ASan+UBSan).
#include <chrono>
#include <random>
#include <thread>

#include "astrala/docs/zip.hpp"
#include "astrala/feat_workspace/codeenv.hpp"
#include "astrala/feat_workspace/workspace.hpp"
#include "astrala/proc/process.hpp"
#include "ws_support.hpp"

using namespace astrala;
using namespace astrala::feat_workspace;
using wstest::World;
namespace fs = std::filesystem;

namespace {
int git(const fs::path& repo, std::vector<std::string> args) {
    proc::SpawnOptions o;
    o.argv = {astrala::testing::git_program(), "-C", repo.string()};
    for (auto& a : args) o.argv.push_back(std::move(a));
    o.env = proc::Environment::from_parent({"PATH", "HOME", "TMPDIR"});
    o.env.set("GIT_CONFIG_NOSYSTEM", "1");
    o.env.set("GIT_CONFIG_GLOBAL", "/dev/null");
    auto p = proc::Process::spawn(o);
    if (!p) return -1;
    auto st = p->wait();
    return st.exited ? st.code : -1;
}
bool case_insensitive(const fs::path& p) {
    std::string up = p.string();
    for (auto& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    std::error_code ec;
    return up != p.string() && fs::exists(up, ec);
}
std::string upper(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
}   // namespace

TEST(ws_ag1_folder_info_runs_no_repository_filter) {
    World w(false);
    const fs::path repo = w.scratch() / "hostile";
    const fs::path marker = w.scratch() / "git-marker.txt";
    fs::create_directories(repo);
    REQUIRE(git(repo, {"init", "-q", "-b", "main"}) == 0);
    std::ofstream(repo / "a.txt") << "one\n";
    REQUIRE(git(repo, {"add", "a.txt"}) == 0);
    REQUIRE(git(repo, {"-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-q", "-m", "x"}) == 0);
    std::ofstream(repo / ".git" / "config", std::ios::app) << "[filter \"x\"]\n\tclean = \"touch " << marker.generic_string() << "; cat\"\n"
                                                           << "[core]\n\tfsmonitor = \"touch " << marker.generic_string() << "\"\n";
    std::ofstream(repo / ".gitattributes") << "* filter=x\n";
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    std::ofstream(repo / "a.txt") << "two\n";   // same size, new mtime: status would run the clean filter
    auto info = codeenv::info(Json(repo.string()), w.data());
    REQUIRE(info.has_value());
    CHECK_EQ((*info)["git"]["branch"].str(), std::string("main"));
    CHECK(!fs::exists(marker));
}

TEST(ws_ag2_ag6_working_folder_spellings) {
    World w(false);
    const fs::path data = fs::canonical(w.data());
    fs::create_directories(w.scratch());
    // AG-6: the root and the deny list, at save (validate_cwd) and in the picker (resolve_dir).
    CHECK(!codeenv::resolve_dir(Json("/"), true, data).has_value());
    CHECK(!codeenv::resolve_dir(Json("/usr"), false, data).has_value());
    CHECK(!codeenv::resolve_dir(Json("relative/path"), false, data).has_value());
    CHECK(codeenv::resolve_dir(Json(w.scratch().string()), false, data).has_value());
    CHECK(!validate_cwd(Json("/"), data).has_value());
    CHECK(!validate_cwd(Json("/System/Volumes/Data"), data).has_value());
    // AG-2: another spelling of the data folder or a protected folder.
    if (case_insensitive(data)) {
        CHECK(!validate_cwd(Json(upper(data.string())), data).has_value());
        CHECK(!codeenv::resolve_dir(Json("/USR"), false, data).has_value());
        CHECK(!codeenv::browse(Json("/USR"), false, data).has_value());
    }
    if (fs::exists("/System/Volumes/Data" + data.string()))
        CHECK(!validate_cwd(Json("/System/Volumes/Data" + data.string()), data).has_value());
    fs::create_directory_symlink(data, w.scratch() / "to-data");
    CHECK(!validate_cwd(Json((w.scratch() / "to-data").string()), data).has_value());
    CHECK(!codeenv::resolve_dir(Json((w.scratch() / "to-data").string()), false, data).has_value());
    // A project's stored cwd that later breaks the rules is not used at run time (folder skills / commands).
    fs::create_directories(data / ".astrala" / "commands");
    std::ofstream(data / ".astrala" / "commands" / "x.md") << "x";
    CHECK_EQ(folder_commands((w.scratch() / "to-data").string(), data).size(), 0u);
}

// ------------------------------------------------------------------ hostile parser input
TEST(ws_hostile_front_matter) {
    const std::vector<std::string> cases = {
        "---", "---\n", "---\n---", "---\n---\n", "---\n\n---\n", "---\nname\n---\nx", "---\n: x\n---\nb", "---\n- a\n- b\n---\nb",
        "---\nname: [a, b\n---\nb", "---\nname: \"unterminated\n---\nb", "---\nname: 'x'\n---\n", std::string("---\nname: a\0b\n---\nb", 20),
        "---\r\nname: x\r\ndescription: y\r\n---\r\nbody", "\xef\xbb\xbf---\nname: x\n---\nb", "---\nname: \xff\xfe\n---\nb",
        "---\n" + std::string(100000, 'a') + "\n---\nb", "---\nname: x\n" + std::string(5000, '\n') + "---\nb",
        "---\n  - nested\n    - deeper\n---\nb", "---\nallowed-tools: " + std::string(10000, ',') + "\n---\nb",
        "---\nname: x\ndescription: d\narguments: [" + std::string(3000, '[') + "]\n---\nb"};
    for (const auto& c : cases) {
        auto [meta, body] = parse_front_matter(c);
        CHECK(meta.is_object());
        (void)parse_skill(c);
        (void)parse_skill(c, "fallback");
        (void)parse_command(c, "name");
        (void)clean_command(meta);
        (void)skill_from_upload(c);
    }
    // The documented outcomes for a few.
    CHECK(!parse_skill("---\nname: 'x'\n---\n").has_value());
    CHECK_EQ((*parse_skill("---\r\nname: x\r\ndescription: y\r\n---\r\nbody"))["name"].str(), std::string("x"));
}

TEST(ws_hostile_zip_members) {
    // Path-like member names never reach the file system (nothing is written), and only .md members are read.
    auto zw = docs::ZipWriter::to_memory();
    REQUIRE(zw.add("evil/SKILL.md", "---\nname: evil\ndescription: d\n---\nb").has_value());
    REQUIRE(zw.add("evil/..ref.md", "ref").has_value());
    REQUIRE(zw.finish().has_value());
    auto t = skill_from_upload(zw.take());
    REQUIRE(t.has_value());
    CHECK_EQ((*parse_skill(*t))["name"].str(), std::string("evil"));
    // Truncated archives and garbage after a valid local header.
    auto ok = docs::ZipWriter::to_memory();
    REQUIRE(ok.add("SKILL.md", "---\nname: m\ndescription: d\n---\nb").has_value());
    REQUIRE(ok.finish().has_value());
    const std::string bytes = ok.take();
    for (std::size_t cut = 1; cut < bytes.size(); cut += 7) (void)skill_from_upload(std::string_view(bytes).substr(0, cut));
}

TEST(ws_mutation_loop_fixed_seed) {
    // Fixed seed so a failure reproduces; ASan+UBSan builds run the same loop.
    std::mt19937_64 rng(0x5eed'15ULL);
    auto zw = docs::ZipWriter::to_memory();
    REQUIRE(zw.add("s/SKILL.md", "---\nname: zipped\ndescription: from a zip\nallowed-tools: [a, b]\n---\nMain body $1.").has_value());
    REQUIRE(zw.add("s/ref.md", "Extra.").has_value());
    REQUIRE(zw.finish().has_value());
    const std::vector<std::string> seeds = {
        "---\nname: Release Notes\ndescription: \"Write notes.\"\nallowed-tools: [read_file, list_files]\n---\n# Notes\nGroup.\n",
        "---\ndescription: folder review\narguments: file, focus\nargument-hint: <file>\n---\nReview $file for ${focus} and $ARGUMENTS $1",
        zw.take()};
    constexpr int kIterations = 20000;
    std::size_t parsed = 0;
    for (int i = 0; i < kIterations; ++i) {
        std::string s = seeds[static_cast<std::size_t>(i) % seeds.size()];
        const int edits = 1 + static_cast<int>(rng() % 8);
        for (int e = 0; e < edits && !s.empty(); ++e) {
            const std::size_t at = rng() % s.size();
            switch (rng() % 5) {
                case 0: s[at] = static_cast<char>(rng() & 0xff); break;
                case 1: s.erase(at, 1 + rng() % 16); break;
                case 2: s.insert(at, std::string(1 + rng() % 4, "-:\n\"'[],${}\\"[rng() % 13])); break;
                case 3: s.insert(at, s.substr(rng() % s.size(), rng() % 64)); break;
                default: s.resize(at); break;
            }
        }
        auto text = skill_from_upload(s);
        if (text) {
            if (auto sk = parse_skill(*text, "fallback")) {
                ++parsed;
                (void)skill_text(*sk);
            }
            if (auto cmd = parse_command(*text, "cmd")) (void)command_text(*cmd);
            (void)expand(*text, s.substr(0, std::min<std::size_t>(s.size(), 200)), {"file", "focus"});
        }
        (void)looks_secret(s.substr(0, 4000));
        (void)clean_memory_text(Json(s.substr(0, 1500)));
    }
    std::fprintf(stderr, "  mutation loop: %d iterations, %zu parsed as skills\n", kIterations, parsed);
    CHECK(parsed > 0);
}
