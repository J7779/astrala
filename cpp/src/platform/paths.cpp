// Python matched: astrala/paths.py (DATA, HF_HUB) for the environment variables it honours; the rest (the app's
// data-folder defaults, the audited engine lookup and the one-time cache import) is new with the no-Python
// conversion (.scratch/NOPY.md point 5) and has no Python reference.
#include "astrala/platform/paths.hpp"

#if ASTRALA_MACOS
#include <mach-o/dyld.h>
#endif
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <system_error>

#include "astrala/base/fs.hpp"
#include "astrala/base/json.hpp"

namespace astrala::platform {
namespace stdfs = std::filesystem;

namespace {

constexpr std::size_t kProgramNameMax = 64;
constexpr std::size_t kRepoAncestorsMax = 8;            // how far up from the executable the dev repo is looked for
constexpr std::size_t kCompareChunk = 1024 * 1024;      // bytes compared at a time by the import's verification
constexpr std::size_t kPwBufferMax = 64 * 1024;

std::optional<std::string> env(const char* name) {
    const char* v = std::getenv(name);   // NOLINT(concurrency-mt-unsafe): read-only
    if (v == nullptr || *v == '\0') return std::nullopt;
    return std::string(v);
}

stdfs::path home_dir() {
    if (auto h = env("HOME"); h && h->starts_with('/')) return stdfs::path(*h);
    std::vector<char> buf(4096);
    while (buf.size() <= kPwBufferMax) {
        passwd pw{};
        passwd* out = nullptr;
        const int rc = ::getpwuid_r(::getuid(), &pw, buf.data(), buf.size(), &out);
        if (rc == ERANGE) {
            buf.resize(buf.size() * 2);
            continue;
        }
        if (rc == 0 && out != nullptr && out->pw_dir != nullptr) return stdfs::path(std::string(out->pw_dir));
        break;
    }
    return stdfs::path("/var/empty");   // no home: nothing useful will be found there
}

stdfs::path expand_and_absolute(std::string_view raw) {
    stdfs::path p;
    if (raw == "~") p = home_dir();
    else if (raw.starts_with("~/")) p = home_dir() / std::string(raw.substr(2));
    else p = stdfs::path(std::string(raw));
    std::error_code ec;
    if (p.is_relative()) {
        const auto abs = stdfs::absolute(p, ec);
        if (!ec) p = abs;
    }
    return p.lexically_normal();
}

bool owner_ok(const struct stat& st) noexcept { return st.st_uid == ::geteuid() || st.st_uid == 0; }

std::string mode_problem(const struct stat& st, const stdfs::path& p) {
    if (!owner_ok(st)) return "not owned by this user or root: " + p.string();
    if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) return "writable by group or others: " + p.string();
    return {};
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

}   // namespace

// ------------------------------------------------------------------ folders

stdfs::path data_dir() {
    if (auto d = env("ASTRALA_DATA")) return expand_and_absolute(*d);
    if (auto d = env("ORRERY_DATA")) return expand_and_absolute(*d);   // the name before the rename (paths.py _env)
#if ASTRALA_MACOS
    return home_dir() / "Library" / "Application Support" / "Astrala";
#else
    // XDG base directories: $XDG_DATA_HOME/Astrala (an absolute path only, as the specification asks), else
    // ~/.local/share/Astrala.
    if (auto x = env("XDG_DATA_HOME"); x && x->starts_with('/')) return (stdfs::path(*x) / "Astrala").lexically_normal();
    return home_dir() / ".local" / "share" / "Astrala";
#endif
}

stdfs::path models_dir() { return data_dir() / "models"; }
stdfs::path hf_hub_dir() { return models_dir() / "hub"; }

std::string child_hf_home() { return models_dir().string(); }
std::string child_hf_hub_cache() { return hf_hub_dir().string(); }
std::string child_llama_cache() { return (models_dir() / "llama.cpp").string(); }

stdfs::path legacy_hf_hub_dir() {
    if (auto c = env("HF_HUB_CACHE")) return expand_and_absolute(*c);
    if (auto h = env("HF_HOME")) return expand_and_absolute(*h) / "hub";
#if !ASTRALA_MACOS
    // huggingface_hub's own default off macOS honours $XDG_CACHE_HOME (an absolute path only).
    if (auto x = env("XDG_CACHE_HOME"); x && x->starts_with('/')) return (stdfs::path(*x) / "huggingface" / "hub").lexically_normal();
#endif
    return home_dir() / ".cache" / "huggingface" / "hub";
}

// ------------------------------------------------------------------ engines

std::optional<stdfs::path> current_executable() {
#if ASTRALA_MACOS
    std::uint32_t size = 0;
    (void)::_NSGetExecutablePath(nullptr, &size);   // sets the size needed
    if (size == 0 || size > 64 * 1024) return std::nullopt;
    std::vector<char> buf(size + 1, '\0');
    if (::_NSGetExecutablePath(buf.data(), &size) != 0) return std::nullopt;
#else
    // The kernel's link to the running program (Linux). Read with a growing buffer: readlink does not terminate.
    std::vector<char> buf(256, '\0');
    while (true) {
        const ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size());
        if (n < 0) return std::nullopt;
        if (static_cast<std::size_t>(n) < buf.size()) {
            buf[static_cast<std::size_t>(n)] = '\0';
            break;
        }
        if (buf.size() >= 64 * 1024) return std::nullopt;
        buf.resize(buf.size() * 2);
    }
#endif
    std::error_code ec;
    const auto real = stdfs::canonical(stdfs::path(std::string(buf.data())), ec);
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
    const std::string name(kEngineProgram);
    if (exe) {
        const stdfs::path macos = exe->parent_path();
        // A signed app runs only its own bundled engine: nothing from the environment, the data folder or a repo.
#if ASTRALA_MACOS
        const stdfs::path contents = macos.parent_path();
        if (macos.filename() == "MacOS" && contents.filename() == "Contents" && contents.parent_path().extension() == ".app") {
            out.push_back({macos, macos / name});
            return out;
        }
#else
        // The unpacked Linux package (bin/ holds astrala-server, astrala-engine and the .astrala-package marker, a
        // regular file, not a symlink): like a signed app bundle it runs only its own engine.
        struct stat marker {};
        if (::lstat((macos / std::string(kPackageMarker)).c_str(), &marker) == 0 && S_ISREG(marker.st_mode)) {
            out.push_back({macos, macos / name});
            return out;
        }
#endif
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
                // the build folder (<repo>/cpp/build*) the running executable lies in
                const stdfs::path rel = exe->lexically_relative(dir / "cpp");
                if (!rel.empty() && rel.begin() != rel.end()) {
                    const std::string first = rel.begin()->string();
                    if (first.starts_with("build")) {
                        const auto root = dir / "cpp" / first / "bin";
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
    if (rel.empty() || rel.is_absolute() || rel == ".") return "not below its search folder: " + file.string();
    for (const auto& part : rel)
        if (part == ".." || part == ".") return "not below its search folder: " + file.string();
    std::error_code ec;
    const stdfs::path real_root = stdfs::canonical(root, ec);
    if (ec) return "missing: " + root.string();
    struct stat st {};
    if (::lstat(real_root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return "not a folder: " + root.string();
    if (auto p = mode_problem(st, root); !p.empty()) return p;
    stdfs::path cur = real_root;
    std::size_t parts = 0;
    for ([[maybe_unused]] const auto& part : rel) ++parts;
    std::size_t index = 0;
    for (auto it = rel.begin(); it != rel.end(); ++it) {
        cur /= *it;
        const bool is_last = ++index == parts;
        if (::lstat(cur.c_str(), &st) != 0) return "missing: " + cur.string();
        if (S_ISLNK(st.st_mode)) return "a symlink: " + cur.string();
        if (!is_last) {
            if (!S_ISDIR(st.st_mode)) return "not a folder: " + cur.string();
        } else {
            if (!S_ISREG(st.st_mode)) return "not a regular file: " + cur.string();
            if ((st.st_mode & S_IXUSR) == 0 || ::access(cur.c_str(), X_OK) != 0) return "not executable: " + cur.string();
        }
        if (auto p = mode_problem(st, cur); !p.empty()) return p;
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
    return std::vector<std::string>{exe->string(), std::string(tool)};
}

// ------------------------------------------------------------------ import

namespace {

struct RepoFacts {
    bool gguf = false, ggml_bin = false, safetensors = false, model_index = false, mlx_config = false, too_many = false;
};

bool config_says_mlx(const stdfs::path& repo, const stdfs::path& config) {
    std::error_code ec;
    const auto real = stdfs::canonical(config, ec);   // snapshot files are symlinks into blobs/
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
        if (++n > kImportMaxFilesPerRepo) {
            f.too_many = true;
            break;
        }
        const std::string name = lower(it->path().filename().string());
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
        struct stat st {};
        if (::lstat(it->path().c_str(), &st) == 0 && S_ISREG(st.st_mode)) total += static_cast<std::uintmax_t>(st.st_size);
    }
    return total;
}

bool exists_nofollow(const stdfs::path& p) {
    struct stat st {};
    return ::lstat(p.c_str(), &st) == 0;
}

Status copy_tree(const stdfs::path& src, const stdfs::path& dst) {
    if (::mkdir(dst.c_str(), 0700) != 0) return fail("io", "could not create " + dst.string());
    std::error_code ec;
    for (auto it = stdfs::recursive_directory_iterator(src, stdfs::directory_options::none, ec);
         it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) return fail("io", "could not read " + src.string());
        const auto rel = it->path().lexically_relative(src);
        const auto out = dst / rel;
        struct stat st {};
        if (::lstat(it->path().c_str(), &st) != 0) return fail("io", "could not read " + it->path().string());
        if (S_ISLNK(st.st_mode)) {
            const auto target = stdfs::read_symlink(it->path(), ec);
            if (ec) return fail("io", "could not read the link " + it->path().string());
            stdfs::create_symlink(target, out, ec);
            if (ec) return fail("io", "could not create the link " + out.string());
        } else if (S_ISDIR(st.st_mode)) {
            if (::mkdir(out.c_str(), 0755) != 0) return fail("io", "could not create " + out.string());
        } else if (S_ISREG(st.st_mode)) {
            if (!stdfs::copy_file(it->path(), out, stdfs::copy_options::none, ec) || ec)
                return fail("io", "could not copy " + it->path().string());
        } else {
            return fail("invalid", "not a file, folder or link: " + it->path().string());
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
        if (ec) return fail("io", "could not read " + src.string());
        ++count_src;
        const auto out = dst / it->path().lexically_relative(src);
        struct stat a {}, b {};
        if (::lstat(it->path().c_str(), &a) != 0 || ::lstat(out.c_str(), &b) != 0) return fail("verify", "missing " + out.string());
        if ((a.st_mode & S_IFMT) != (b.st_mode & S_IFMT)) return fail("verify", "type differs: " + out.string());
        if (S_ISLNK(a.st_mode)) {
            std::error_code e1, e2;
            if (stdfs::read_symlink(it->path(), e1) != stdfs::read_symlink(out, e2) || e1 || e2)
                return fail("verify", "link differs: " + out.string());
        } else if (S_ISREG(a.st_mode)) {
            if (a.st_size != b.st_size || !same_bytes(it->path(), out)) return fail("verify", "content differs: " + out.string());
        }
    }
    for (auto it = stdfs::recursive_directory_iterator(dst, ec); it != stdfs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) return fail("io", "could not read " + dst.string());
        ++count_dst;
    }
    if (count_src != count_dst) return fail("verify", "the copy has a different number of entries");
    return {};
}

}   // namespace

Result<std::vector<ImportCandidate>> list_importable(const stdfs::path& source_hub, const stdfs::path& dest_hub) {
    std::vector<ImportCandidate> out;
    struct stat st {};
    if (::lstat(source_hub.c_str(), &st) != 0) return out;   // nothing to import
    std::error_code ec;
    const auto src = stdfs::canonical(source_hub, ec);
    if (ec || ::stat(src.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return fail("invalid", "The source is not a folder.");
    for (auto it = stdfs::directory_iterator(src, ec); !ec && it != stdfs::directory_iterator(); it.increment(ec)) {
        const std::string folder = it->path().filename().string();
        if (!folder.starts_with("models--") || folder.size() <= 8) continue;
        if (::lstat(it->path().c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;   // symlinked repos are skipped
        std::string repo_id = folder.substr(8);
        if (const auto sep = repo_id.find("--"); sep != std::string::npos) repo_id.replace(sep, 2, "/");
        const std::string repo_lower = lower(repo_id);
        if (repo_lower.find("mlx") != std::string::npos) continue;
        const RepoFacts facts = repo_facts(it->path());
        if (facts.mlx_config || facts.too_many) continue;
        std::string kind = kind_of(repo_lower, facts);
        if (kind.empty()) continue;
        out.push_back(ImportCandidate{folder, std::move(repo_id), std::move(kind), blob_bytes(it->path()),
                                      exists_nofollow(dest_hub / folder)});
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
        const auto from = src_root / c.folder;
        const auto to = dest_hub / c.folder;
        if (exists_nofollow(to)) {
            o.error = "already present in Astrala's model folder; left in place";
            out.push_back(std::move(o));
            continue;
        }
        int err = 0;
        if (!options.force_copy) {
            if (::rename(from.c_str(), to.c_str()) == 0) {
                o.moved = true;
                o.method = "rename";
                out.push_back(std::move(o));
                continue;
            }
            err = errno;
        }
        if (!options.force_copy && err != EXDEV) {
            o.error = std::error_code(err, std::generic_category()).message();
            out.push_back(std::move(o));
            continue;
        }
        o.method = "copy";
        const auto tmp = dest_hub / (".import-" + c.folder + ".partial");
        stdfs::remove_all(tmp, ec);
        Status st = copy_tree(from, tmp);
        if (st) st = verify_tree(from, tmp);
        if (st && ::rename(tmp.c_str(), to.c_str()) != 0) st = fail("io", "could not move the copy into place");
        if (!st) {
            stdfs::remove_all(tmp, ec);
            o.error = st.error().message;
            out.push_back(std::move(o));
            continue;
        }
        stdfs::remove_all(from, ec);
        if (ec) o.error = "copied and verified, but the original could not be deleted: " + ec.message();
        o.moved = true;
        out.push_back(std::move(o));
    }
    return out;
}

}   // namespace astrala::platform
