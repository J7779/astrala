// Python reference: astrala/knowledge.py extract_doc() and extract_text(), astrala/extract.py ocr_image() (which
// already runs Vision in a child process). The parsing runs only in the child program astrala-kb-extract
// (extract_main.cpp, docs library + Vision) under a Seatbelt profile without network or file writes, with a
// wall-clock limit and an output cap; the input file is removed when the call returns.
#include <fcntl.h>
#if !ASTRALA_WINDOWS
#include <poll.h>
#include <unistd.h>
#endif

#include <array>
#include <chrono>
#include <cstdlib>
#include <format>

#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_knowledge/text.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "kb_internal.hpp"

namespace astrala::feat_knowledge::detail {

namespace {

namespace stdfs = std::filesystem;
#if ASTRALA_WINDOWS
constexpr std::string_view kProgram = "astrala-kb-extract.exe";
#else
constexpr std::string_view kProgram = "astrala-kb-extract";
#endif
constexpr std::size_t kMaxOutput = 64u * 1024 * 1024;   // JSON of at most KB_MAX_CHARS characters, escaped

#if ASTRALA_MACOS   // Seatbelt (the Linux sandbox is described by a SandboxPolicy in run_child)
std::string quote(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

// Documents: system libraries, the program and the one input file; no writes, no network, no other programs.
// OCR additionally needs the Vision / CoreML services and their caches.
std::string sandbox_profile(const stdfs::path& program, const stdfs::path& input, bool ocr, const stdfs::path& ocr_home) {
    std::string p = std::format(
        "(version 1)\n"
        "(deny default)\n"
        "(allow process-exec (literal {0}))\n"
        "(allow file-read* (literal {0}) (literal {1})\n"
        "  (subpath \"/System\") (subpath \"/usr/lib\") (subpath \"/usr/share\") (subpath \"/Library/Fonts\")\n"
        "  (subpath \"/Library/Apple/System\") (subpath \"/private/var/db/timezone\") (subpath \"/dev\")\n"
        "  (literal \"/\") (literal \"/private\") (literal \"/private/var\") (literal \"/private/etc/localtime\"))\n"
        "(allow file-read-metadata)\n"
#ifdef ASTRALA_KB_SANITIZER_RUNTIME
        "(allow file-read* (subpath \"" ASTRALA_KB_SANITIZER_RUNTIME "\"))\n"   // sanitizer builds only
#endif
        "(allow sysctl-read)\n"
        "(allow mach-lookup (global-name \"com.apple.FontObjectsServer\") (global-name \"com.apple.fonts\")\n"
        "  (global-name \"com.apple.system.opendirectoryd.libinfo\") (global-name \"com.apple.CoreServices.coreservicesd\"))\n"
        "(allow ipc-posix-shm-read-data)\n"
        "(deny network*)\n",
        quote(program.string()), quote(input.string()));
    if (ocr) {
        // Vision (measured 2026-12-10, macOS 27): CFBundle lists the program's own folder, and the text recogniser
        // reads and writes its compiled-model cache in <home>/Library/Caches/<program>/com.apple.e5rt.e5bundlecache,
        // issuing sandbox extensions for it. The child's home is a private folder of the extraction scratch
        // (CFFIXED_USER_HOME), so the user's real home folder stays closed.
        p += std::format("(allow file-read* (literal {}))\n", quote(program.parent_path().string()));
        p += std::format("(allow file-read* file-write* file-issue-extension (subpath {}))\n", quote(ocr_home.string()));
        p += "(allow mach-lookup)\n"
             "(allow iokit-open)\n"
             "(allow ipc-posix-shm)\n"
             "(allow file-read* (subpath \"/private/var/folders\") (subpath \"/Library/Preferences\"))\n"
             "(allow file-write* (subpath \"/private/var/folders\"))\n";
    } else {
        p += "(deny file-write*)\n";
    }
    return p;
}
#endif

Result<std::string> read_output(int fd, std::chrono::steady_clock::time_point deadline, std::stop_token stop) {
    std::string out;
    std::array<char, 65536> buf{};
    for (;;) {
        if (stop.stop_requested()) return fail("cancelled", "cancelled", 499);
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) return fail("timeout", "extraction took too long", 422);
#if ASTRALA_WINDOWS
        // the child's pipe handle (proc::read_some / wait_readable, see line_reader.hpp)
        auto ready = proc::wait_readable(fd, std::min(left, std::chrono::milliseconds(200)), stop);
        if (!ready) return ready.error().code == "cancelled" ? fail("cancelled", "cancelled", 499) : fail("io", "poll failed", 500);
        if (!*ready) continue;
        auto got = proc::read_some(fd, std::span<char>(buf.data(), buf.size()));
        if (!got) return fail("io", "read failed", 500);
        if (!got->has_value()) continue;
        const std::size_t n = **got;
        if (n == 0) return out;
        if (out.size() + n > kMaxOutput) return fail("limit", "extractor output too large", 422);
        out.append(buf.data(), n);
#else
        pollfd p{fd, POLLIN, 0};
        const int r = ::poll(&p, 1, static_cast<int>(std::min<long long>(left.count(), 200)));
        if (r < 0 && errno != EINTR) return fail("io", "poll failed", 500);
        if (r <= 0) continue;
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return fail("io", "read failed", 500);
        }
        if (n == 0) return out;
        if (out.size() + static_cast<std::size_t>(n) > kMaxOutput) return fail("limit", "extractor output too large", 422);
        out.append(buf.data(), static_cast<std::size_t>(n));
#endif
    }
}

std::string ext_lower(std::string_view name) {
    const std::u32string u = to_u32(name);
    const std::size_t slash = u.rfind(U'/');
    const std::u32string base = slash == std::u32string::npos ? u : u.substr(slash + 1);
    const std::size_t dot = base.rfind(U'.');
    if (dot == std::u32string::npos || dot == 0 || dot + 1 >= base.size()) return {};
    return to_utf8(py_lower(std::u32string_view(base).substr(dot)));
}

// Runs the child on `data`; returns its JSON answer.
Result<Json> run_child(const KnowledgeOptions& opt, std::string_view hint, std::string_view data, bool ocr, std::stop_token stop,
                       std::string_view pictures = {}) {   // pictures: "see" or "read" (--pictures mode, Vision sandbox)
    if (!pictures.empty()) ocr = true;
    auto program_raw = extractor_path(opt);
    if (!program_raw) return std::unexpected(program_raw.error());
    std::error_code pec;
    const auto program = std::optional<stdfs::path>(stdfs::canonical(*program_raw, pec));
    if (pec) return fail("unavailable", "the document extractor program (astrala-kb-extract) is missing", 503);
    const stdfs::path work_raw = opt.work_dir.empty() ? stdfs::temp_directory_path() / "astrala-kb" : opt.work_dir;
    if (auto st = fs::create_directories(work_raw, 0700); !st) return std::unexpected(st.error());
    // Seatbelt matches literal real paths: no "..", no symlinks (/var -> /private/var)
    std::error_code cec;
    const stdfs::path work = stdfs::canonical(work_raw, cec);
    if (cec) return fail("io", "the extraction folder cannot be resolved", 500);
    const std::string tag = ids::token_hex(12);
    const stdfs::path input = work / ("in-" + tag);
    const stdfs::path profile = work / ("sb-" + tag + ".sb");
    struct Cleanup {
        stdfs::path a, b;
        ~Cleanup() {
            std::error_code ec;
            stdfs::remove(a, ec);
            stdfs::remove(b, ec);
        }
    } cleanup{input, profile};
    {
        auto fd = fs::open_beneath(work, input.filename().string(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (!fd) return std::unexpected(fd.error());
        if (auto st = fd->write_all(data); !st) return std::unexpected(st.error());
    }
    std::string name_arg(hint);
    if (!proc::is_safe_argument(name_arg, {.allow_leading_dash = true})) name_arg = "file" + ext_lower(hint);
    if (!proc::is_safe_argument(name_arg, {.allow_leading_dash = true})) name_arg = "file";
    proc::SpawnOptions so;
    so.argv = !pictures.empty() ? std::vector<std::string>{program->string(), "--pictures", input.string(), std::string(pictures)}
              : ocr             ? std::vector<std::string>{program->string(), "--ocr", input.string()}
                                : std::vector<std::string>{program->string(), input.string(), name_arg};
    so.out = proc::Stdio::pipe();
    so.err = proc::Stdio::null();
    proc::SandboxPolicy policy;
#if ASTRALA_MACOS
    const stdfs::path ocr_home = work / "ocr-home";   // Vision's model cache, kept between runs
    if (ocr) {
        if (auto st = fs::create_directories(ocr_home, 0700); !st) return std::unexpected(st.error());
        so.env.set("CFFIXED_USER_HOME", ocr_home.string()).set("HOME", ocr_home.string());
    }
    policy.seatbelt = sandbox_profile(*program, input, ocr, ocr_home);
#elif ASTRALA_WINDOWS
    // AppContainer (sandbox_windows.cpp): the program, the DLLs beside it and its `<program>.d` folder, and the one input
    // file, read-only; no network, no other processes, nothing writable. Tesseract's language data is looked for in
    // <program>.d/tessdata (fonts for PDF pages come from the Windows folder, which the sandbox can read).
    policy.files = proc::SandboxPolicy::Files::listed;
    policy.read = {input};
    if (ocr) {
        const stdfs::path tessdata = program->parent_path() / (program->stem().native() + L".d") / "tessdata";
        std::error_code tec;
        if (stdfs::is_directory(tessdata, tec)) so.env.set("TESSDATA_PREFIX", tessdata.string());
    }
    policy.network = proc::SandboxPolicy::Network::none;
    policy.fork = false;
#else
    // bubblewrap: the system libraries and data (Tesseract's language data and fonts are under /usr/share), the
    // program and the one input file, all read-only; no network, no other processes, nothing writable.
    policy.files = proc::SandboxPolicy::Files::listed;
    policy.read = {input};
    if (ocr) {
        std::error_code fec;
        if (stdfs::is_directory("/etc/fonts", fec)) policy.read.emplace_back("/etc/fonts");   // fontconfig, for PDF pages
    }
    policy.network = proc::SandboxPolicy::Network::none;
    policy.fork = false;
#endif
    auto wrapped = proc::wrap_in_sandbox(std::move(so), policy, profile);
    if (!wrapped) return std::unexpected(wrapped.error());
    auto child = proc::Process::spawn(*wrapped);
    if (!child) return std::unexpected(child.error());
    proc::UniqueFd out = child->take_stdout();
    const auto limit = opt.extract_timeout > std::chrono::milliseconds(0) ? opt.extract_timeout : std::chrono::milliseconds(kExtractTimeout);
    const auto deadline = std::chrono::steady_clock::now() + limit;
    auto text_out = read_output(out.get(), deadline, stop);
    if (!text_out) {
        child->kill_tree();
        (void)child->stop(std::chrono::milliseconds(0));
        if (text_out.error().code == "cancelled") return std::unexpected(text_out.error());
        if (ocr && text_out.error().code == "timeout") return std::unexpected(py_error("Damaged", "Text recognition took too long."));
        return std::unexpected(py_error("Damaged", "The file could not be read (" +
                                                       std::string(text_out.error().code == "timeout" ? "Timeout" : "Limit") + ")."));
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    auto status = child->wait_for(std::max(left, std::chrono::milliseconds(1)));
    if (!status) {
        (void)child->stop(std::chrono::milliseconds(0));
        return std::unexpected(py_error("Damaged", "The file could not be read (Timeout)."));
    }
    auto parsed = Json::parse(*text_out, Json::ParseOptions{.max_depth = 8, .max_bytes = kMaxOutput});
    if (!status->success() || !parsed || !parsed->is_object())
        return std::unexpected(py_error("Damaged", ocr ? "The image could not be read." : "The file could not be read (Crash)."));
    return std::move(*parsed);
}

}   // namespace

namespace {
// access(X_OK); on Windows (no execute bit) a regular file whose name ends in .exe.
bool runnable(const stdfs::path& p) {
#if ASTRALA_WINDOWS
    std::error_code ec;
    std::wstring ext = p.extension().native();
    for (wchar_t& c : ext) c = (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    return stdfs::is_regular_file(p, ec) && ext == L".exe";
#else
    return ::access(p.c_str(), X_OK) == 0;
#endif
}
}   // namespace

Result<stdfs::path> extractor_path(const KnowledgeOptions& opt) {
    if (!opt.extractor.empty()) {
        if (runnable(opt.extractor)) return opt.extractor;
        return fail("unavailable", "the document extractor program (astrala-kb-extract) is missing", 503);
    }
    if (const char* env = std::getenv("ASTRALA_KB_EXTRACT"); env != nullptr && stdfs::path(env).is_absolute()) {
        if (runnable(stdfs::path(env))) return stdfs::path(env);
        return fail("unavailable", "ASTRALA_KB_EXTRACT is not an executable", 503);
    }
    auto exe = proc::current_executable();
    if (!exe) return std::unexpected(exe.error());
    const stdfs::path dir = exe->parent_path();
    for (const stdfs::path& c : {dir / kProgram, dir.parent_path() / "feat_knowledge" / kProgram,
                                 dir.parent_path() / "src" / "feat_knowledge" / kProgram}) {
        if (runnable(c)) return c.lexically_normal();
    }
    return fail("unavailable", "the document extractor program (astrala-kb-extract) is missing", 503);
}

Result<Json> extract_doc(const KnowledgeOptions& opt, std::string_view name, std::string_view data, std::stop_token stop) {
    static constexpr std::string_view kImages[] = {".png", ".jpg", ".jpeg", ".tif", ".tiff", ".heic", ".bmp", ".gif", ".webp"};
    const std::string ext = ext_lower(name);
    const bool image = std::find(std::begin(kImages), std::end(kImages), ext) != std::end(kImages);
    auto r = run_child(opt, name, data, image, stop);
    if (!r) return std::unexpected(r.error());
    const Json& j = *r;
    if (!j["ok"].bool_or(false)) {
        const std::string& code = j["code"].str();
        const std::string& msg = j["message"].str();
        if (code == "unsupported") {
            if (image) return std::unexpected(py_error("Unsupported", msg));
            return std::unexpected(py_error("ValueError", msg.starts_with("NOT IMPLEMENTED") ? msg : std::string("binary file")));
        }
        if (code == "locked") return std::unexpected(py_error("Damaged", msg));
        return std::unexpected(py_error("Damaged", msg.empty() ? std::string("The file could not be read.") : msg));
    }
    Json meta = Json::object();
    if (image) {
        meta.set("type", "image");
        meta.set("text", j["text"]);
        return meta;
    }
    meta.set("type", j["kind"]);
    meta.set("text", j["text"]);
    for (const std::string_view k : {"date", "tags", "title"})
        if (const Json* v = j.find(k); v != nullptr && v->truthy()) meta.set(k, *v);
    return meta;
}

}   // namespace astrala::feat_knowledge::detail

namespace astrala::feat_knowledge {

Result<std::string> image_text(const std::filesystem::path& work_dir, std::string_view data, std::stop_token stop) {
    KnowledgeOptions opt;
    opt.work_dir = work_dir;
    auto r = detail::run_child(opt, "image", data, true, stop);
    if (!r) return std::unexpected(r.error());
    const Json& j = *r;
    if (!j["ok"].bool_or(false)) {
        const std::string& code = j["code"].str();
        const std::string& msg = j["message"].str();
        return fail(code.empty() ? std::string("damaged") : code, msg.empty() ? std::string("The image could not be read.") : msg,
                    code == "unsupported" ? 415 : 422);
    }
    return j["text"].str();
}

}   // namespace astrala::feat_knowledge

namespace astrala::feat_knowledge {

Result<PictureBatch> pictures(const std::filesystem::path& work_dir, std::string_view input, bool see, std::stop_token stop) {
    KnowledgeOptions opt;
    opt.work_dir = work_dir;
    opt.extract_timeout = std::chrono::milliseconds(120'000);   // up to 30 pictures read twice by Vision
    auto r = detail::run_child(opt, "pictures", input, true, stop, see ? "see" : "read");
    if (!r) return std::unexpected(r.error());
    const Json& j = *r;
    if (!j["ok"].bool_or(false)) {
        const std::string& msg = j["message"].str();
        return fail("damaged", msg.empty() ? std::string("The pictures could not be read.") : msg, 422);
    }
    PictureBatch out;
    out.found = static_cast<std::size_t>(j["found"].int_or(0));
    out.small = static_cast<std::size_t>(j["small"].int_or(0));
    out.unreadable = static_cast<std::size_t>(j["unreadable"].int_or(0));
    for (const Json& it : j["items"].items()) {
        Picture p;
        p.name = it["name"].str();
        p.width = static_cast<std::size_t>(it["width"].int_or(0));
        p.height = static_cast<std::size_t>(it["height"].int_or(0));
        p.jpeg_base64 = it["jpeg"].str();
        p.text = it["text"].str();
        out.items.push_back(std::move(p));
    }
    return out;
}

}   // namespace astrala::feat_knowledge
