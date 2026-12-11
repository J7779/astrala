// Windows form of paths.cpp (same contract, paths.hpp). Differences from macOS and Linux:
//   - data_dir(): $ASTRALA_DATA (or $ORRERY_DATA) as elsewhere, else %LOCALAPPDATA%\Astrala (the known folder
//     FOLDERID_LocalAppData, not the roaming profile: models are large and machine-specific).
//   - legacy_hf_hub_dir(): $HF_HUB_CACHE, $HF_HOME\hub, else %USERPROFILE%\.cache\huggingface\hub (huggingface_hub's
//     own default on Windows).
//   - The engine program is astrala-engine.exe. The packaged-install rule is the Linux one: a regular file
//     .astrala-package (not a reparse point) next to the running executable makes <that folder>\astrala-engine.exe the
//     only engine.
//   - engine_file_problem(): no reparse point (symlink, junction, mount point) below the search root; every folder and
//     the program are owned by this user, Administrators, SYSTEM or TrustedInstaller (the Windows "this user or
//     root"); no ACE gives anyone else a right that could change them (write data, append/add, delete, delete child,
//     change ACL or owner, generic write/all); a NULL DACL (everyone, everything) is refused. Executable = this user can
//     open it with FILE_EXECUTE.
//   - Environment variables are read as UTF-16 (GetEnvironmentVariableW) and converted to UTF-8.
#include <windows.h>
// windows.h first: the headers below need its types.
#include <aclapi.h>
#include <knownfolders.h>
#include <sddl.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <system_error>

#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"
#include "astrala/platform/paths.hpp"

namespace astrala::platform {
namespace stdfs = std::filesystem;

namespace {

constexpr std::size_t kProgramNameMax = 64;
constexpr std::size_t kRepoAncestorsMax = 8;         // how far up from the executable the dev repo is looked for
constexpr std::size_t kCompareChunk = 1024 * 1024;   // bytes compared at a time by the import's verification

std::string utf8(std::wstring_view s) {
    if (s.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    (void)::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

stdfs::path from_utf8(std::string_view s) {
    return stdfs::path(std::u8string_view(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string shown(const stdfs::path& p) { return utf8(p.native()); }

std::optional<std::string> env(const char* name) {
    std::wstring wname;
    for (const char* c = name; *c != '\0'; ++c) wname.push_back(static_cast<wchar_t>(*c));   // ASCII names only
    std::wstring buf(256, L'\0');
    for (int attempt = 0; attempt < 4; ++attempt) {
        const DWORD n = ::GetEnvironmentVariableW(wname.c_str(), buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return std::nullopt;   // unset or empty
        if (n < buf.size()) {
            buf.resize(n);
            return utf8(buf);
        }
        buf.resize(n);
    }
    return std::nullopt;
}

stdfs::path known_folder(const KNOWNFOLDERID& id) {
    PWSTR p = nullptr;
    stdfs::path out;
    if (::SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p) == S_OK && p != nullptr) out = stdfs::path(p);
    ::CoTaskMemFree(p);
    return out;
}

stdfs::path home_dir() {
    if (auto h = env("USERPROFILE")) {
        const stdfs::path p = from_utf8(*h);
        if (p.is_absolute()) return p;
    }
    if (auto p = known_folder(FOLDERID_Profile); !p.empty()) return p;
    return stdfs::path(L"C:\\nonexistent-home");   // no profile: nothing useful will be found there
}

stdfs::path expand_and_absolute(std::string_view raw) {
    stdfs::path p;
    if (raw == "~") p = home_dir();
    else if (raw.starts_with("~/") || raw.starts_with("~\\")) p = home_dir() / from_utf8(raw.substr(2));
    else p = from_utf8(raw);
    std::error_code ec;
    if (!p.is_absolute()) {
        const auto abs = stdfs::absolute(p, ec);
        if (!ec) p = abs;
    }
    return p.lexically_normal();
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

// ---- file facts without following a reparse point at the last component

enum class Kind { missing, reparse, directory, file };

Kind kind_nofollow(const stdfs::path& p) {
    const DWORD a = ::GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return Kind::missing;
    if ((a & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return Kind::reparse;
    if ((a & FILE_ATTRIBUTE_DIRECTORY) != 0) return Kind::directory;
    return Kind::file;
}

bool exists_nofollow(const stdfs::path& p) { return kind_nofollow(p) != Kind::missing; }

// ---- ownership and write access (the Windows form of "owned by this user or root, not group/world writable")

struct Sid {
    std::vector<std::byte> b;
    [[nodiscard]] PSID get() noexcept { return b.empty() ? nullptr : b.data(); }
};

Sid sid_from_string(const wchar_t* s) {
    PSID p = nullptr;
    Sid out;
    if (::ConvertStringSidToSidW(s, &p) != FALSE && p != nullptr) {
        const DWORD n = ::GetLengthSid(p);
        out.b.resize(n);
        (void)::CopySid(n, out.b.data(), p);
        ::LocalFree(p);
    }
    return out;
}

Sid current_user_sid() {
    Sid out;
    HANDLE tok = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &tok) == FALSE) return out;
    DWORD n = 0;
    (void)::GetTokenInformation(tok, TokenUser, nullptr, 0, &n);
    std::vector<std::byte> buf(n);
    if (n > 0 && ::GetTokenInformation(tok, TokenUser, buf.data(), n, &n) != FALSE) {
        const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
        const DWORD len = ::GetLengthSid(tu->User.Sid);
        out.b.resize(len);
        (void)::CopySid(len, out.b.data(), tu->User.Sid);
    }
    (void)::CloseHandle(tok);
    return out;
}

// The principals trusted like root: this user, BUILTIN\Administrators, SYSTEM, NT SERVICE\TrustedInstaller.
struct Trusted {
    Sid user = current_user_sid();
    Sid admins = sid_from_string(L"S-1-5-32-544");
    Sid system = sid_from_string(L"S-1-5-18");
    Sid installer = sid_from_string(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464");
    Sid owner_rights = sid_from_string(L"S-1-3-4");   // OWNER RIGHTS: the owner, checked separately
    [[nodiscard]] bool contains(PSID s) noexcept {
        for (Sid* t : {&user, &admins, &system, &installer}) {
            if (t->get() != nullptr && ::EqualSid(s, t->get()) != FALSE) return true;
        }
        return false;
    }
};

Trusted& trusted() {
    static Trusted t;
    return t;
}

// Rights that let a principal change a file or folder (or what a folder holds).
constexpr ACCESS_MASK kChangeRights = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES |
                                      FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;

// "" when `p` (opened without following a reparse point) is owned by a trusted principal and nobody else may change
// it; else the reason.
std::string security_problem(const stdfs::path& p) {
    HANDLE h = ::CreateFileW(p.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "missing: " + shown(p);
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD r = ::GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
                                      &dacl, nullptr, &sd);
    (void)::CloseHandle(h);
    if (r != ERROR_SUCCESS) return "permissions unreadable: " + shown(p);
    std::string problem;
    Trusted& t = trusted();
    const bool owner_trusted = owner != nullptr && t.contains(owner);
    if (!owner_trusted) {
        problem = "not owned by this user or an administrator: " + shown(p);
    } else if (dacl == nullptr) {
        problem = "writable by other users: " + shown(p);
    } else {
        for (DWORD i = 0; i < dacl->AceCount && problem.empty(); ++i) {
            void* ace = nullptr;
            if (::GetAce(dacl, i, &ace) == FALSE) {
                problem = "permissions unreadable: " + shown(p);
                break;
            }
            const auto* hdr = static_cast<const ACE_HEADER*>(ace);
            if ((hdr->AceFlags & INHERIT_ONLY_ACE) != 0) continue;   // applies to children, which are checked themselves
            if (hdr->AceType == ACCESS_DENIED_ACE_TYPE || hdr->AceType == ACCESS_DENIED_OBJECT_ACE_TYPE ||
                hdr->AceType == SYSTEM_AUDIT_ACE_TYPE || hdr->AceType == SYSTEM_MANDATORY_LABEL_ACE_TYPE) {
                continue;
            }
            if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE) {
                // Object, callback or compound ACEs: not expected on files; refuse rather than guess what they grant.
                problem = "unusual permissions: " + shown(p);
                break;
            }
            auto* a = static_cast<ACCESS_ALLOWED_ACE*>(ace);
            if ((a->Mask & kChangeRights) == 0) continue;
            PSID sid = &a->SidStart;
            if (t.contains(sid)) continue;
            if (t.owner_rights.get() != nullptr && ::EqualSid(sid, t.owner_rights.get()) != FALSE) continue;   // owner is trusted
            problem = "writable by other users: " + shown(p);
        }
    }
    ::LocalFree(sd);
    return problem;
}

bool executable_by_me(const stdfs::path& p) {
    HANDLE h = ::CreateFileW(p.c_str(), FILE_EXECUTE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    (void)::CloseHandle(h);
    return true;
}

std::string engine_file_name() { return std::string(kEngineProgram) + ".exe"; }

}   // namespace

// ------------------------------------------------------------------ folders

stdfs::path data_dir() {
    if (auto d = env("ASTRALA_DATA")) return expand_and_absolute(*d);
    if (auto d = env("ORRERY_DATA")) return expand_and_absolute(*d);   // the name before the rename (paths.py _env)
    if (auto p = known_folder(FOLDERID_LocalAppData); !p.empty() && p.is_absolute()) return (p / L"Astrala").lexically_normal();
    if (auto l = env("LOCALAPPDATA")) {
        const stdfs::path p = from_utf8(*l);
        if (p.is_absolute()) return (p / L"Astrala").lexically_normal();
    }
    return home_dir() / L"AppData" / L"Local" / L"Astrala";
}

stdfs::path models_dir() { return data_dir() / "models"; }
stdfs::path hf_hub_dir() { return models_dir() / "hub"; }

std::string child_hf_home() { return shown(models_dir()); }
std::string child_hf_hub_cache() { return shown(hf_hub_dir()); }
std::string child_llama_cache() { return shown(models_dir() / "llama.cpp"); }

stdfs::path legacy_hf_hub_dir() {
    if (auto c = env("HF_HUB_CACHE")) return expand_and_absolute(*c);
    if (auto h = env("HF_HOME")) return expand_and_absolute(*h) / "hub";
    return home_dir() / ".cache" / "huggingface" / "hub";
}

// ------------------------------------------------------------------ engines

std::optional<stdfs::path> current_executable() {
    std::wstring buf(MAX_PATH, L'\0');
    while (true) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return std::nullopt;
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        if (buf.size() >= 32 * 1024) return std::nullopt;
        buf.resize(buf.size() * 2);
    }
    std::error_code ec;
    const auto real = stdfs::canonical(stdfs::path(buf), ec);
    if (ec) return std::nullopt;
    return real;
}

bool valid_program_name(std::string_view program) noexcept {
    if (program.empty() || program.size() > kProgramNameMax || program.front() == '.' || program.front() == '-') return false;
    return std::ranges::all_of(program, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
               c == '+' || c == '-';
    });
}

bool engine_tool_known(std::string_view tool) noexcept {
    return std::ranges::find(kEngineTools, tool) != std::ranges::end(kEngineTools);
}

std::vector<EngineCandidate> engine_candidates_for(const std::optional<stdfs::path>& exe) {
    std::vector<EngineCandidate> out;
    const std::string name = engine_file_name();
    if (exe) {
        // The unpacked Windows package (the folder holds astrala-server.exe, astrala-engine.exe and the
        // .astrala-package marker, a regular file, not a reparse point): it runs only its own engine.
        const stdfs::path bin = exe->parent_path();
        if (kind_nofollow(bin / std::string(kPackageMarker)) == Kind::file) {
            out.push_back({bin, bin / name});
            return out;
        }
    }
    if (auto d = env("ASTRALA_ENGINES_DIR")) {   // set: the only place (tests never fall back to a real engine)
        const auto root = expand_and_absolute(*d);
        out.push_back({root, root / name});
        return out;
    }
    if (exe) {
        stdfs::path dir = exe->parent_path();
        for (std::size_t i = 0; i < kRepoAncestorsMax && !dir.empty(); ++i) {
            std::error_code ec;
            if (stdfs::is_regular_file(dir / "cpp" / "CMakeLists.txt", ec)) {
                const stdfs::path rel = exe->lexically_relative(dir / "cpp");
                if (!rel.empty() && rel.begin() != rel.end()) {
                    const std::string first = utf8(rel.begin()->native());
                    if (first.starts_with("build")) {
                        const auto root = dir / "cpp" / *rel.begin() / "bin";
                        out.push_back({root, root / name});
                    }
                }
                const auto root = dir / "engines" / "build" / "bin";
                out.push_back({root, root / name});
                break;
            }
            if (dir == dir.root_path()) break;
            dir = dir.parent_path();
        }
    }
    return out;
}

std::vector<EngineCandidate> engine_candidates() { return engine_candidates_for(current_executable()); }

std::string engine_file_problem(const stdfs::path& root, const stdfs::path& file) {
    const stdfs::path rel = file.lexically_normal().lexically_relative(root.lexically_normal());
    if (rel.empty() || rel.is_absolute() || rel == ".") return "not below its search folder: " + shown(file);
    for (const auto& part : rel)
        if (part == ".." || part == ".") return "not below its search folder: " + shown(file);
    std::error_code ec;
    const stdfs::path real_root = stdfs::canonical(root, ec);
    if (ec) return "missing: " + shown(root);
    if (kind_nofollow(real_root) != Kind::directory) return "not a folder: " + shown(root);
    if (auto p = security_problem(real_root); !p.empty()) return p;
    stdfs::path cur = real_root;
    std::size_t parts = 0;
    for ([[maybe_unused]] const auto& part : rel) ++parts;
    std::size_t index = 0;
    for (auto it = rel.begin(); it != rel.end(); ++it) {
        cur /= *it;
        const bool is_last = ++index == parts;
        const Kind k = kind_nofollow(cur);
        if (k == Kind::missing) return "missing: " + shown(cur);
        if (k == Kind::reparse) return "a symlink: " + shown(cur);   // symlink, junction or mount point
        if (!is_last) {
            if (k != Kind::directory) return "not a folder: " + shown(cur);
        } else {
            if (k != Kind::file) return "not a regular file: " + shown(cur);
            if (!executable_by_me(cur)) return "not executable: " + shown(cur);
        }
        if (auto p = security_problem(cur); !p.empty()) return p;
    }
    return {};
}

std::optional<stdfs::path> first_acceptable(std::span<const EngineCandidate> candidates) {
    for (const auto& c : candidates)
        if (engine_file_problem(c.root, c.file).empty()) return c.file;
    return std::nullopt;
}

std::optional<stdfs::path> engine_program() {
    const auto c = engine_candidates();
    return first_acceptable(c);
}

std::optional<std::vector<std::string>> engine_command(std::string_view tool) {
    if (!engine_tool_known(tool)) return std::nullopt;
    auto exe = engine_program();
    if (!exe) return std::nullopt;
    return std::vector<std::string>{shown(*exe), std::string(tool)};
}

// ------------------------------------------------------------------ import

namespace {

struct RepoFacts {
    bool gguf = false, ggml_bin = false, safetensors = false, model_index = false, mlx_config = false, too_many = false;
};

// recursive_directory_iterator descends into junctions on Windows (only symlinks count as links there): stop it at
// every reparse point.
void no_descent_into_reparse(stdfs::recursive_directory_iterator& it) {
    if (kind_nofollow(it->path()) == Kind::reparse) it.disable_recursion_pending();
}

bool config_says_mlx(const stdfs::path& repo, const stdfs::path& config) {
    std::error_code ec;
    const auto real = stdfs::canonical(config, ec);   // snapshot files may be links into blobs/
    const auto real_repo = stdfs::canonical(repo, ec);
    if (ec) return false;
    const auto rel = real.lexically_relative(real_repo);
    if (rel.empty() || *rel.begin() == "..") return false;   // never read outside the repository folder
    auto text = fs::read_file(real, kImportConfigMax);
    if (!text) return false;
    auto j = Json::parse(*text);
    if (!j || !j->is_object()) return lower(*text).find("mlx") != std::string::npos;
    if (j->find("quantization") != nullptr) return true;
    const Json& lib = (*j)["library_name"];
    if (lib.is_string() && lower(lib.str()).find("mlx") != std::string::npos) return true;
    const Json& tags = (*j)["tags"];
    for (std::size_t i = 0; i < tags.size(); ++i)
        if (tags[i].is_string() && lower(tags[i].str()).find("mlx") != std::string::npos) return true;
    return false;
}

RepoFacts repo_facts(const stdfs::path& repo) {
    RepoFacts f;
    std::error_code ec;
    std::size_t n = 0;
    const auto snaps = repo / "snapshots";
    for (auto it = stdfs::recursive_directory_iterator(snaps, stdfs::directory_options::none, ec);
         !ec && it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        no_descent_into_reparse(it);
        if (++n > kImportMaxFilesPerRepo) {
            f.too_many = true;
            break;
        }
        const std::string name = lower(utf8(it->path().filename().native()));
        if (name.ends_with(".gguf")) f.gguf = true;
        if (name.starts_with("ggml-") && name.ends_with(".bin")) f.ggml_bin = true;
        if (name.ends_with(".safetensors")) f.safetensors = true;
        if (name == "model_index.json") f.model_index = true;
        if (name == "mlx_config.json" || name.ends_with(".npz")) f.mlx_config = true;
        if (name == "config.json" && !f.mlx_config && config_says_mlx(repo, it->path())) f.mlx_config = true;
    }
    return f;
}

bool any_of_words(std::string_view s, std::initializer_list<std::string_view> words) {
    return std::ranges::any_of(words, [&](std::string_view w) { return s.find(w) != std::string_view::npos; });
}

std::string kind_of(std::string_view repo_lower, const RepoFacts& f) {
    if (any_of_words(repo_lower, {"ace-step", "acestep", "ace_step"})) return f.gguf ? "acestep" : "";
    if (f.ggml_bin || (repo_lower.find("whisper") != std::string_view::npos && f.gguf)) return "whisper";
    const bool image = any_of_words(repo_lower, {"stable-diffusion", "sdxl", "sd3", "sd-", "sd_", "flux", "qwen-image",
                                                 "wan2", "wan-", "z-image", "chroma", "comfyui"});
    if (image && (f.gguf || (f.safetensors && !f.model_index))) return "sdcpp";
    if (f.gguf) return "gguf";
    return "";
}

std::uintmax_t blob_bytes(const stdfs::path& repo) {
    std::uintmax_t total = 0;
    std::error_code ec;
    for (auto it = stdfs::recursive_directory_iterator(repo / "blobs", ec); !ec && it != stdfs::recursive_directory_iterator();
         it.increment(ec)) {
        no_descent_into_reparse(it);
        if (kind_nofollow(it->path()) != Kind::file) continue;
        std::error_code se;
        const auto size = stdfs::file_size(it->path(), se);
        if (!se) total += size;
    }
    return total;
}

Status copy_tree(const stdfs::path& src, const stdfs::path& dst) {
    std::error_code ec;
    if (!stdfs::create_directory(dst, ec) || ec) return fail("io", "could not create " + shown(dst));
    for (auto it = stdfs::recursive_directory_iterator(src, stdfs::directory_options::none, ec);
         it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) return fail("io", "could not read " + shown(src));
        const auto rel = it->path().lexically_relative(src);
        const auto out = dst / rel;
        const Kind k = kind_nofollow(it->path());
        if (k == Kind::missing) return fail("io", "could not read " + shown(it->path()));
        if (k == Kind::reparse) {
            // Symlinks are recreated as symlinks; junctions and other reparse points are not copied.
            if (!stdfs::is_symlink(stdfs::symlink_status(it->path(), ec)) || ec) {
                return fail("invalid", "not a file, folder or link: " + shown(it->path()));
            }
            it.disable_recursion_pending();
            const auto target = stdfs::read_symlink(it->path(), ec);
            if (ec) return fail("io", "could not read the link " + shown(it->path()));
            stdfs::create_symlink(target, out, ec);
            if (ec) return fail("io", "could not create the link " + shown(out));
        } else if (k == Kind::directory) {
            if (!stdfs::create_directory(out, ec) || ec) return fail("io", "could not create " + shown(out));
        } else {
            if (!stdfs::copy_file(it->path(), out, stdfs::copy_options::none, ec) || ec)
                return fail("io", "could not copy " + shown(it->path()));
        }
    }
    return {};
}

bool same_bytes(const stdfs::path& a, const stdfs::path& b) {
    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    if (!fa || !fb) return false;
    std::vector<char> ba(kCompareChunk), bb(kCompareChunk);
    while (true) {
        fa.read(ba.data(), static_cast<std::streamsize>(ba.size()));
        fb.read(bb.data(), static_cast<std::streamsize>(bb.size()));
        const auto na = fa.gcount(), nb = fb.gcount();
        if (na != nb) return false;
        if (!std::equal(ba.begin(), ba.begin() + na, bb.begin())) return false;
        if (na == 0 || fa.eof() || fb.eof()) return fa.eof() == fb.eof();
    }
}

// Every entry of src exists in dst with the same type, link target, size and bytes, and dst has nothing more.
Status verify_tree(const stdfs::path& src, const stdfs::path& dst) {
    std::error_code ec;
    std::size_t count_src = 0, count_dst = 0;
    for (auto it = stdfs::recursive_directory_iterator(src, ec); it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) return fail("io", "could not read " + shown(src));
        no_descent_into_reparse(it);
        ++count_src;
        const auto out = dst / it->path().lexically_relative(src);
        const Kind a = kind_nofollow(it->path());
        const Kind b = kind_nofollow(out);
        if (a == Kind::missing || b == Kind::missing) return fail("verify", "missing " + shown(out));
        if (a != b) return fail("verify", "type differs: " + shown(out));
        if (a == Kind::reparse) {
            std::error_code e1, e2;
            if (stdfs::read_symlink(it->path(), e1) != stdfs::read_symlink(out, e2) || e1 || e2)
                return fail("verify", "link differs: " + shown(out));
        } else if (a == Kind::file) {
            std::error_code e1, e2;
            if (stdfs::file_size(it->path(), e1) != stdfs::file_size(out, e2) || e1 || e2 || !same_bytes(it->path(), out))
                return fail("verify", "content differs: " + shown(out));
        }
    }
    for (auto it = stdfs::recursive_directory_iterator(dst, ec); it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) return fail("io", "could not read " + shown(dst));
        no_descent_into_reparse(it);
        ++count_dst;
    }
    if (count_src != count_dst) return fail("verify", "the copy has a different number of entries");
    return {};
}

}   // namespace

Result<std::vector<ImportCandidate>> list_importable(const stdfs::path& source_hub, const stdfs::path& dest_hub) {
    std::vector<ImportCandidate> out;
    if (!exists_nofollow(source_hub)) return out;   // nothing to import
    std::error_code ec;
    const auto src = stdfs::canonical(source_hub, ec);
    if (ec || !stdfs::is_directory(src, ec)) return fail("invalid", "The source is not a folder.");
    for (auto it = stdfs::directory_iterator(src, ec); !ec && it != stdfs::directory_iterator(); it.increment(ec)) {
        const std::string folder = utf8(it->path().filename().native());
        if (!folder.starts_with("models--") || folder.size() <= 8) continue;
        if (kind_nofollow(it->path()) != Kind::directory) continue;   // linked repos are skipped
        std::string repo_id = folder.substr(8);
        if (const auto sep = repo_id.find("--"); sep != std::string::npos) repo_id.replace(sep, 2, "/");
        const std::string repo_lower = lower(repo_id);
        if (repo_lower.find("mlx") != std::string::npos) continue;
        const RepoFacts facts = repo_facts(it->path());
        if (facts.mlx_config || facts.too_many) continue;
        std::string kind = kind_of(repo_lower, facts);
        if (kind.empty()) continue;
        out.push_back(ImportCandidate{folder, std::move(repo_id), std::move(kind), blob_bytes(it->path()),
                                      exists_nofollow(dest_hub / it->path().filename())});
    }
    if (ec) return fail("io", "The source folder could not be read.");
    std::ranges::sort(out, {}, &ImportCandidate::folder);
    return out;
}

Result<std::vector<ImportOutcome>> import_hf_cache(const stdfs::path& source_hub, const stdfs::path& dest_hub,
                                                   const ImportOptions& options) {
    auto listed = list_importable(source_hub, dest_hub);
    if (!listed) return std::unexpected(listed.error());
    std::error_code ec;
    if (!listed->empty()) {
        if (auto st = fs::create_directories(dest_hub, 0700); !st) return std::unexpected(st.error());
    }
    const auto src_root = stdfs::canonical(source_hub, ec);
    if (ec && !listed->empty()) return fail("io", "The source folder could not be resolved.");
    std::vector<ImportOutcome> out;
    for (const auto& c : *listed) {
        if (!options.only.empty() && std::ranges::find(options.only, c.folder) == options.only.end() &&
            std::ranges::find(options.only, c.repo_id) == options.only.end())
            continue;
        ImportOutcome o{c.folder, false, "", ""};
        const auto from = src_root / from_utf8(c.folder);
        const auto to = dest_hub / from_utf8(c.folder);
        if (exists_nofollow(to)) {
            o.error = "already present in Astrala's model folder; left in place";
            out.push_back(std::move(o));
            continue;
        }
        DWORD err = 0;
        if (!options.force_copy) {
            // No MOVEFILE_COPY_ALLOWED: across volumes this fails (ERROR_NOT_SAME_DEVICE) and the verified copy runs.
            if (::MoveFileExW(from.c_str(), to.c_str(), 0) != FALSE) {
                o.moved = true;
                o.method = "rename";
                out.push_back(std::move(o));
                continue;
            }
            err = ::GetLastError();
        }
        if (!options.force_copy && err != ERROR_NOT_SAME_DEVICE) {
            o.error = std::error_code(static_cast<int>(err), std::system_category()).message();
            out.push_back(std::move(o));
            continue;
        }
        o.method = "copy";
        const auto tmp = dest_hub / from_utf8(".import-" + c.folder + ".partial");
        (void)fs::remove_tree(tmp);
        Status st = copy_tree(from, tmp);
        if (st) st = verify_tree(from, tmp);
        if (st && ::MoveFileExW(tmp.c_str(), to.c_str(), 0) == FALSE) st = fail("io", "could not move the copy into place");
        if (!st) {
            (void)fs::remove_tree(tmp);
            o.error = st.error().message;
            out.push_back(std::move(o));
            continue;
        }
        (void)fs::remove_tree(from);
        if (ec) o.error = "copied and verified, but the original could not be deleted: " + ec.message();
        o.moved = true;
        out.push_back(std::move(o));
    }
    return out;
}

}   // namespace astrala::platform
