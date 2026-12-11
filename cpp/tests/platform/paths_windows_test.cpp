// Tests of astrala/platform/paths.hpp on Windows (paths_windows.cpp); paths_test.cpp holds the macOS / Linux rules.
// Every file the tests make lives under ASTRALA_PLATFORM_SCRATCH; USERPROFILE, ASTRALA_DATA and HF_* are pointed at
// scratch, the real data folder and Hugging Face cache are never touched.
#include <windows.h>
// windows.h first.
#include <knownfolders.h>
#include <shlobj.h>
#include <winioctl.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>

#include "astrala/base/fs.hpp"
#include "astrala/platform/paths.hpp"
#include "test.hpp"

namespace stdfs = std::filesystem;
using namespace astrala;
using namespace astrala::platform;

namespace {

std::wstring wide(const char* s) {
    std::wstring out;
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n > 0) {
        out.resize(static_cast<std::size_t>(n));
        (void)::MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), n);
        out.resize(static_cast<std::size_t>(n - 1));
    }
    return out;
}

// Sets (or, with nullptr, removes) an environment variable for the scope, restoring the old value afterwards.
class EnvVar {
public:
    EnvVar(const char* name, const wchar_t* value) : name_(wide(name)) {
        std::wstring buf(32768, L'\0');
        const DWORD n = ::GetEnvironmentVariableW(name_.c_str(), buf.data(), static_cast<DWORD>(buf.size()));
        if (n > 0 && n < buf.size()) old_ = buf.substr(0, n);
        (void)::SetEnvironmentVariableW(name_.c_str(), value);
    }
    EnvVar(const char* name, const stdfs::path& value) : EnvVar(name, value.c_str()) {}
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    ~EnvVar() { (void)::SetEnvironmentVariableW(name_.c_str(), old_ ? old_->c_str() : nullptr); }

private:
    std::wstring name_;
    std::optional<std::wstring> old_;
};

stdfs::path scratch(std::string_view name) {
    const stdfs::path p = (stdfs::absolute(stdfs::path(ASTRALA_PLATFORM_SCRATCH)) / std::string(name)).lexically_normal();
    (void)fs::remove_tree(p);
    std::error_code ec;
    stdfs::create_directories(p, ec);
    return p;
}

void write(const stdfs::path& p, std::string_view text) {
    std::error_code ec;
    stdfs::create_directories(p.parent_path(), ec);
    std::ofstream(p, std::ios::binary) << text;
}

void program(const stdfs::path& p) { write(p, "MZ"); }

bool under_wine() {
    HMODULE nt = ::GetModuleHandleW(L"ntdll.dll");
    return nt != nullptr && ::GetProcAddress(nt, "wine_get_version") != nullptr;
}

// Makes `link` (a new empty folder) a junction to the absolute folder `target`. False if the file system refuses.
bool make_junction(const stdfs::path& link, const stdfs::path& target) {
    if (::CreateDirectoryW(link.c_str(), nullptr) == FALSE) return false;
    HANDLE h = ::CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const std::wstring print = stdfs::absolute(target).native();
    const std::wstring subst = L"\\??\\" + print;
    std::vector<std::byte> buf(16 + (subst.size() + 1 + print.size() + 1) * sizeof(wchar_t));
    const auto put16 = [&](std::size_t at, std::size_t v) {
        const auto x = static_cast<std::uint16_t>(v);
        std::memcpy(buf.data() + at, &x, 2);
    };
    const std::uint32_t tag = IO_REPARSE_TAG_MOUNT_POINT;
    std::memcpy(buf.data(), &tag, 4);
    put16(4, buf.size() - 8);
    put16(8, 0);
    put16(10, subst.size() * sizeof(wchar_t));
    put16(12, (subst.size() + 1) * sizeof(wchar_t));
    put16(14, print.size() * sizeof(wchar_t));
    std::memcpy(buf.data() + 16, subst.c_str(), (subst.size() + 1) * sizeof(wchar_t));
    std::memcpy(buf.data() + 16 + (subst.size() + 1) * sizeof(wchar_t), print.c_str(), (print.size() + 1) * sizeof(wchar_t));
    DWORD got = 0;
    const BOOL ok = ::DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buf.data(), static_cast<DWORD>(buf.size()), nullptr, 0,
                                      &got, nullptr);
    (void)::CloseHandle(h);
    if (ok == FALSE) (void)::RemoveDirectoryW(link.c_str());
    return ok != FALSE;
}

// One repository of a fake hub cache with plain files in snapshots/ (Windows caches hold copies when symlinks are
// not available, which is the usual case).
void repo(const stdfs::path& hub, std::string_view folder, const std::map<std::string, std::string>& files) {
    const stdfs::path r = hub / std::string(folder);
    write(r / "refs" / "main", "abc123");
    int n = 0;
    for (const auto& [name, content] : files) {
        write(r / "blobs" / ("etag" + std::to_string(n++)), content);
        write(r / "snapshots" / "abc123" / name, content);
    }
}

}   // namespace

TEST(windows_data_dir) {
    const auto base = scratch("datadir");
    {
        EnvVar d("ASTRALA_DATA", base / "x" / ".." / "data");
        CHECK_EQ(data_dir(), base / "data");
        CHECK_EQ(models_dir(), base / "data" / "models");
        CHECK_EQ(hf_hub_dir(), base / "data" / "models" / "hub");
        CHECK_EQ(child_hf_hub_cache(), (base / "data" / "models" / "hub").string());
    }
    {
        EnvVar h("USERPROFILE", base);
        EnvVar d("ASTRALA_DATA", L"~/elsewhere");
        CHECK_EQ(data_dir(), base / "elsewhere");
        EnvVar d2("ASTRALA_DATA", L"~\\other");
        CHECK_EQ(data_dir(), base / "other");
    }
    {
        EnvVar d("ASTRALA_DATA", L"relative\\data");
        CHECK(data_dir().is_absolute());
        CHECK_EQ(data_dir(), (stdfs::current_path() / "relative" / "data").lexically_normal());
    }
    {
        EnvVar d("ASTRALA_DATA", nullptr);
        EnvVar o("ORRERY_DATA", base / "old");
        CHECK_EQ(data_dir(), base / "old");
    }
    {
        // The default: %LOCALAPPDATA%\Astrala (the known folder; the environment variable is not what decides).
        EnvVar d("ASTRALA_DATA", nullptr);
        EnvVar o("ORRERY_DATA", nullptr);
        PWSTR p = nullptr;
        REQUIRE(::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &p) == S_OK);
        const stdfs::path local(p);
        ::CoTaskMemFree(p);
        CHECK_EQ(data_dir(), local / "Astrala");
        CHECK_EQ(hf_hub_dir(), local / "Astrala" / "models" / "hub");
    }
    // Non-ASCII folder names survive the environment round trip (UTF-16 in, UTF-8 out of child_*).
    {
        EnvVar d("ASTRALA_DATA", (base / L"déjà").c_str());
        CHECK_EQ(data_dir(), base / L"déjà");
        CHECK(child_hf_home().ends_with("d\xC3\xA9j\xC3\xA0\\models"));
    }
}

TEST(windows_legacy_hub_precedence) {
    const auto base = scratch("legacy");
    EnvVar h("USERPROFILE", base);
    {
        EnvVar a("HF_HUB_CACHE", nullptr), b("HF_HOME", nullptr);
        CHECK_EQ(legacy_hf_hub_dir(), base / ".cache" / "huggingface" / "hub");
    }
    {
        EnvVar a("HF_HUB_CACHE", nullptr), b("HF_HOME", base / "hfh");
        CHECK_EQ(legacy_hf_hub_dir(), base / "hfh" / "hub");
    }
    {
        EnvVar a("HF_HUB_CACHE", base / "c"), b("HF_HOME", base / "hfh");
        CHECK_EQ(legacy_hf_hub_dir(), base / "c");
    }
}

TEST(windows_program_names_and_executable) {
    CHECK(valid_program_name("astrala-engine"));
    CHECK(!valid_program_name("..\\x"));
    CHECK(!valid_program_name("a\\b"));
    CHECK(engine_tool_known("llama-server"));
    CHECK(!engine_tool_known("cmd"));
    const auto self = current_executable();
    REQUIRE(self.has_value());
    CHECK(self->is_absolute());
    CHECK_EQ(self->filename(), stdfs::path(L"test_platform.exe"));
}

TEST(windows_engine_file_checks) {
    const auto root = scratch("checks");
    program(root / "good.exe");
    CHECK_EQ(engine_file_problem(root, root / "good.exe"), "");
    CHECK(engine_file_problem(root, root / "missing.exe").starts_with("missing"));
    CHECK(engine_file_problem(root, root / ".." / "x.exe").starts_with("not below"));
    std::error_code ec;
    stdfs::create_directories(root / "adir", ec);
    CHECK(engine_file_problem(root, root / "adir").starts_with("not a regular file"));
    program(root / "adir" / "prog.exe");
    CHECK_EQ(engine_file_problem(root, root / "adir" / "prog.exe"), "");
    if (make_junction(root / "via", root / "adir")) {
        CHECK(engine_file_problem(root, root / "via" / "prog.exe").starts_with("a symlink"));
        // the search root itself may be a junction (it is resolved): only what lies below it must be real
        CHECK_EQ(engine_file_problem(root / "via", root / "via" / "prog.exe"), "");
    } else {
        std::fprintf(stderr, "  skipped junction checks: this file system cannot make junctions (Wine)\n");
    }
    if (under_wine()) {
        std::fprintf(stderr, "  skipped ACL checks: Wine does not keep the DACLs a program sets\n");
        return;
    }
    // Other users may change it: write for BUILTIN\Users (group bits) or Everyone (other bits) is refused.
    program(root / "gw.exe");
    REQUIRE(fs::set_mode(root / "gw.exe", 0775).has_value());
    CHECK(engine_file_problem(root, root / "gw.exe").starts_with("writable by other users"));
    program(root / "ww.exe");
    REQUIRE(fs::set_mode(root / "ww.exe", 0757).has_value());
    CHECK(engine_file_problem(root, root / "ww.exe").starts_with("writable by other users"));
    REQUIRE(fs::set_mode(root / "ww.exe", 0755).has_value());
    CHECK_EQ(engine_file_problem(root, root / "ww.exe"), "");
    // the same for a folder on the way, and for the root
    REQUIRE(fs::set_mode(root / "adir", 0777).has_value());
    CHECK(engine_file_problem(root, root / "adir" / "prog.exe").starts_with("writable by other users"));
    REQUIRE(fs::set_mode(root / "adir", 0755).has_value());
    CHECK_EQ(engine_file_problem(root, root / "adir" / "prog.exe"), "");
    const auto wroot = scratch("checks-wroot");
    program(wroot / "p.exe");
    REQUIRE(fs::set_mode(wroot, 0777).has_value());
    CHECK(engine_file_problem(wroot, wroot / "p.exe").starts_with("writable by other users"));
    // not executable for this user: execute right removed
    program(root / "noexec.exe");
    REQUIRE(fs::set_mode(root / "noexec.exe", 0644).has_value());
    CHECK(engine_file_problem(root, root / "noexec.exe").starts_with("not executable"));
}

// The unpacked Windows package: .astrala-package next to the executable makes <that folder>\astrala-engine.exe the
// only engine.
TEST(windows_package_runs_only_its_own_engine) {
    const auto base = scratch("package");
    const auto bin = base / "Astrala-4.0.0-windows-x64";
    program(bin / "astrala-server.exe");
    program(bin / "astrala-engine.exe");
    write(bin / ".astrala-package", "");
    const auto envdir = base / "envdir";
    program(envdir / "astrala-engine.exe");
    EnvVar e("ASTRALA_ENGINES_DIR", envdir);
    EnvVar data("ASTRALA_DATA", base / "data");
    const auto c = engine_candidates_for(bin / "astrala-server.exe");
    REQUIRE(c.size() == 1u);
    CHECK_EQ(c[0].root, bin);
    CHECK_EQ(c[0].file, bin / "astrala-engine.exe");
    CHECK(first_acceptable(c) == std::optional<stdfs::path>(bin / "astrala-engine.exe"));
    std::error_code ec;
    stdfs::remove(bin / "astrala-engine.exe", ec);
    CHECK(!first_acceptable(engine_candidates_for(bin / "astrala-server.exe")));   // no fallback
    // a folder of that name is no package marker (dev rules apply: ASTRALA_ENGINES_DIR)
    const auto bin3 = base / "dir";
    stdfs::create_directories(bin3 / ".astrala-package", ec);
    const auto c3 = engine_candidates_for(bin3 / "astrala-server.exe");
    REQUIRE(c3.size() == 1u);
    CHECK_EQ(c3[0].file, envdir / "astrala-engine.exe");
    // nor is a junction of that name
    const auto bin4 = base / "junction";
    stdfs::create_directories(bin4, ec);
    if (make_junction(bin4 / ".astrala-package", bin3)) {
        const auto c4 = engine_candidates_for(bin4 / "astrala-server.exe");
        REQUIRE(c4.size() == 1u);
        CHECK_EQ(c4[0].file, envdir / "astrala-engine.exe");
    }
}

TEST(windows_engines_dir_and_repo_layout) {
    const auto base = scratch("envonly");
    const auto envdir = base / "empty";
    std::error_code ec;
    stdfs::create_directories(envdir, ec);
    const auto repo_root = base / "repo";
    write(repo_root / "cpp" / "CMakeLists.txt", "# repo\n");
    program(repo_root / "cpp" / "build-x" / "bin" / "astrala-engine.exe");
    program(repo_root / "engines" / "build" / "bin" / "astrala-engine.exe");
    const auto exe = repo_root / "cpp" / "build-x" / "bin" / "astrala-server.exe";
    {
        EnvVar e("ASTRALA_ENGINES_DIR", envdir);
        const auto c = engine_candidates_for(exe);
        REQUIRE(c.size() == 1u);
        CHECK_EQ(c[0].file, envdir / "astrala-engine.exe");
        CHECK(!first_acceptable(c));
    }
    {
        EnvVar e("ASTRALA_ENGINES_DIR", nullptr);
        const auto c = engine_candidates_for(exe);
        REQUIRE(c.size() == 2u);
        CHECK_EQ(c[0].file, repo_root / "cpp" / "build-x" / "bin" / "astrala-engine.exe");
        CHECK_EQ(c[1].file, repo_root / "engines" / "build" / "bin" / "astrala-engine.exe");
        CHECK(first_acceptable(c) == std::optional<stdfs::path>(c[0].file));
    }
}

TEST(windows_import_lists_moves_and_copies) {
    const auto base = scratch("import");
    const auto hub = base / "src";
    const auto dest = base / "data" / "models" / "hub";
    repo(hub, "models--org--Llama-3-GGUF", {{"model-Q4_K_M.gguf", "gguf-bytes"}, {"sub/dir/extra.gguf", "e"}});
    repo(hub, "models--mlx-community--Qwen3-4B-4bit", {{"model.safetensors", "w"}});
    repo(hub, "models--org--quantized", {{"model.gguf", "g"}, {"config.json", R"({"quantization": {"bits": 4}})"}});
    repo(hub, "models--ggerganov--whisper.cpp", {{"ggml-base.en.bin", "w"}});
    repo(hub, "models--bert--plain", {{"model.safetensors", "b"}, {"config.json", "{}"}});
    const bool junction = make_junction(hub / "models--org--linked-GGUF", hub / "models--org--Llama-3-GGUF");
    auto l = list_importable(hub, dest);
    REQUIRE(l.has_value());
    std::map<std::string, ImportCandidate> by;
    for (const auto& c : *l) by[c.folder] = c;
    CHECK_EQ(by.size(), std::size_t{2});   // the junctioned repo is skipped like a symlinked one
    CHECK_EQ(by["models--org--Llama-3-GGUF"].kind, "gguf");
    CHECK_EQ(by["models--org--Llama-3-GGUF"].bytes, std::uintmax_t{11});
    CHECK_EQ(by["models--ggerganov--whisper.cpp"].kind, "whisper");
    if (junction) (void)::RemoveDirectoryW((hub / "models--org--linked-GGUF").c_str());
    ImportOptions only;
    only.only = {"ggerganov/whisper.cpp"};
    auto r1 = import_hf_cache(hub, dest, only);
    REQUIRE(r1.has_value());
    REQUIRE(r1->size() == 1);
    CHECK((*r1)[0].moved);
    CHECK_EQ((*r1)[0].method, "rename");
    CHECK(stdfs::exists(dest / "models--ggerganov--whisper.cpp" / "snapshots" / "abc123" / "ggml-base.en.bin"));
    ImportOptions copy;
    copy.force_copy = true;
    auto r2 = import_hf_cache(hub, dest, copy);
    REQUIRE(r2.has_value());
    REQUIRE(r2->size() == 1);
    CHECK((*r2)[0].moved);
    CHECK_EQ((*r2)[0].method, "copy");
    CHECK_EQ((*r2)[0].error, "");
    CHECK(stdfs::exists(dest / "models--org--Llama-3-GGUF" / "snapshots" / "abc123" / "sub" / "dir" / "extra.gguf"));
    CHECK(!stdfs::exists(hub / "models--org--Llama-3-GGUF"));
    CHECK(!stdfs::exists(dest / ".import-models--org--Llama-3-GGUF.partial"));
    CHECK(stdfs::exists(hub / "models--mlx-community--Qwen3-4B-4bit"));
    auto r3 = import_hf_cache(base / "missing", base / "dest2");
    REQUIRE(r3.has_value());
    CHECK(r3->empty());
    CHECK(!stdfs::exists(base / "dest2"));
}
