// Attachment text for the chat composer (POST /api/attachments/extract). Port of astrala/extract.py extract():
// the file name rule, the dispatch order that decides what is refused before any parsing (an archive that is not a
// supported document, binary data offered as CSV), and the result shape {"name","kind","text","chars","truncated",
// **meta}. The parsing itself runs only in the child program astrala-chats-extract (extract_main.cpp, docs library)
// under a Seatbelt profile without network or file writes, reading only system files and the one input file, with
// a wall-clock limit and an output cap. Nothing is stored: the input file is removed when the call returns.
#include <fcntl.h>
#if !ASTRALA_WINDOWS
#include <poll.h>
#include <unistd.h>
#endif

#include <array>
#include <cstdlib>
#include <format>
#include <string>
#include <vector>

#include "astrala/base/clock.hpp"
#include "astrala/base/encoding.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/base/ids.hpp"
#include "astrala/base/text.hpp"
#include "astrala/feat_knowledge/knowledge.hpp"
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#include "astrala/proc/sandbox.hpp"
#include "chats_internal.hpp"

namespace astrala::feat_chats {

namespace {

namespace stdfs = std::filesystem;

#if ASTRALA_WINDOWS
constexpr std::string_view kProgram = "astrala-chats-extract.exe";
#else
constexpr std::string_view kProgram = "astrala-chats-extract";
#endif
constexpr std::size_t kNameMax = 200;
constexpr std::size_t kTextMax = 220'000;   // the document text (200,000) and the text found in its pictures

// The child may read system libraries, frameworks and fonts, its own program file and the one input file; it may
// not write files, use the network or start other programs.
#if ASTRALA_MACOS   // Seatbelt (the Linux sandbox is described by a SandboxPolicy below)
std::string sandbox_profile(const stdfs::path& program, const stdfs::path& input) {
    auto quote = [](const std::string& s) {
        std::string out = "\"";
        for (const char c : s) {
            if (c == '"' || c == '\\') out += '\\';
            out += c;
        }
        return out + "\"";
    };
    return std::format(
        "(version 1)\n"
        "(deny default)\n"
        "(allow process-exec (literal {0}))\n"
        "(allow file-read* (literal {0}) (literal {1})\n"
        "  (subpath \"/System\") (subpath \"/usr/lib\") (subpath \"/usr/share\") (subpath \"/Library/Fonts\")\n"
        "  (subpath \"/Library/Apple/System\") (subpath \"/private/var/db/timezone\") (subpath \"/dev\")\n"
        "  (literal \"/\") (literal \"/private\") (literal \"/private/var\") (literal \"/private/etc/localtime\"))\n"
        "(allow file-read-metadata)\n"
#ifdef ASTRALA_CHATS_SANITIZER_RUNTIME
        "(allow file-read* (subpath \"" ASTRALA_CHATS_SANITIZER_RUNTIME "\"))\n"
#endif
        "(allow sysctl-read)\n"
        "(allow mach-lookup (global-name \"com.apple.FontObjectsServer\") (global-name \"com.apple.fonts\")\n"
        "  (global-name \"com.apple.system.opendirectoryd.libinfo\") (global-name \"com.apple.CoreServices.coreservicesd\"))\n"
        "(allow ipc-posix-shm-read-data)\n"
        "(deny network*)\n"
        "(deny file-write*)\n",
        quote(program.string()), quote(input.string()));
}
#endif

std::string ext_of(std::string_view lower_name) {
    const std::size_t i = lower_name.rfind('.');
    if (i == std::string_view::npos || i == 0 || i + 1 >= lower_name.size()) return {};
    return std::string(lower_name.substr(i));
}

bool in(std::string_view x, std::initializer_list<std::string_view> set) {
    for (const auto s : set) if (s == x) return true;
    return false;
}

app::HttpError refusal(int status, std::string message) { return app::http_error(status, std::move(message)); }

bool has_magic(std::string_view d, std::string_view m, std::size_t at = 0) { return d.size() >= at + m.size() && d.substr(at, m.size()) == m; }

// The picture bundle the picture program reads (ocr_vision.hpp): magic, then length-prefixed names and data.
std::string picture_bundle(const std::vector<std::pair<std::string, std::string>>& pics) {
    std::string out(feat_knowledge::kPictureBundleMagic);
    auto u32 = [&](std::size_t n) {
        for (int k = 0; k < 4; ++k) out.push_back(static_cast<char>((n >> (8 * k)) & 0xFF));
    };
    for (const auto& [n, d] : pics) {
        const std::string name = n.substr(0, std::min<std::size_t>(n.size(), 4096));
        u32(name.size());
        out += name;
        u32(d.size());
        out += d;
    }
    return out;
}

}   // namespace

bool looks_like_image(std::string_view ext, std::string_view d) {
    // Everything ImageIO draws: the usual formats, Photoshop, camera RAW, JPEG 2000, icons, AVIF.
    if (in(ext, {".png", ".jpg", ".jpeg", ".jpe", ".heic", ".heif", ".heics", ".tif", ".tiff", ".gif", ".bmp", ".webp", ".avif",
                 ".psd", ".psb", ".jp2", ".j2k", ".ico", ".icns", ".tga", ".exr", ".pbm", ".pgm", ".ppm", ".dng", ".cr2", ".cr3",
                 ".crw", ".nef", ".nrw", ".arw", ".srf", ".sr2", ".raf", ".orf", ".rw2", ".pef", ".srw", ".erf", ".3fr", ".mrw",
                 ".x3f", ".raw"}))
        return true;
    using namespace std::string_view_literals;
    return has_magic(d, "\x89PNG\r\n\x1a\n"sv) || has_magic(d, "\xff\xd8\xff"sv) || has_magic(d, "GIF8"sv) ||
           (has_magic(d, "RIFF"sv) && has_magic(d, "WEBP"sv, 8)) || has_magic(d, "II*\0"sv) || has_magic(d, "MM\0*"sv) ||
           has_magic(d, "ftypheic"sv, 4) || has_magic(d, "ftypheix"sv, 4) || has_magic(d, "ftypmif1"sv, 4) ||
           has_magic(d, "8BPS"sv) || has_magic(d, "ftypavif"sv, 4) || has_magic(d, "\0\0\0\x0cjP  "sv) ||
           (ext.empty() && has_magic(d, "BM"sv));
}

std::optional<std::string> unreadable_kind(std::string_view ext, std::string_view d) {
    using namespace std::string_view_literals;
    // Videos: the chat page takes their frames and soundtrack itself (the formats this Mac plays); these do not play.
    if (in(ext, {".mp4", ".m4v", ".mov", ".avi", ".mkv", ".webm", ".wmv", ".flv", ".mpg", ".mpeg", ".3gp", ".ogv", ".mts", ".m2ts"}) ||
        has_magic(d, "ftypqt"sv, 4) || has_magic(d, "ftypisom"sv, 4) || has_magic(d, "ftypmp4"sv, 4) || has_magic(d, "\x1a\x45\xdf\xa3"sv) ||
        (has_magic(d, "RIFF"sv) && has_magic(d, "AVI "sv, 8)))
        return "This video could not be played here, so its frames and sound could not be taken. Convert it to MP4 "
               "(H.264) and attach it again.";
    if (in(ext, {".dmg", ".sparseimage", ".sparsebundle"}) || has_magic(d, "koly"sv, d.size() >= 512 ? d.size() - 512 : 0))
        return "Disk images (.dmg) cannot be opened here. Open it in Finder and attach the files inside.";
    return std::nullopt;
}

namespace {

// Reads the child's stdout until EOF, the deadline or the cap.
Result<std::string> read_output(int fd, std::chrono::steady_clock::time_point deadline) {
    std::string out;
    std::array<char, 65536> buf{};
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) return fail("timeout", "extraction took too long", 422);
#if ASTRALA_WINDOWS
        // Windows: the pipe HANDLE of proc (wait_any_readable / read_some instead of poll / read).
        const std::array<int, 1> fds{fd};
        auto ready = proc::wait_any_readable(fds, std::min(left, std::chrono::milliseconds(1000)));
        if (!ready) return fail("io", "poll failed", 500);
        if (!*ready) continue;
        auto got = proc::read_some(fd, buf);
        if (!got) return fail("io", "read failed", 500);
        if (!*got) continue;
        const std::size_t n = **got;
        if (n == 0) return out;
        if (out.size() + n > kExtractMaxOutput) return fail("limit", "extractor output too large", 422);
        out.append(buf.data(), n);
#else
        pollfd p{fd, POLLIN, 0};
        const int r = ::poll(&p, 1, static_cast<int>(std::min<long long>(left.count(), 1000)));
        if (r < 0 && errno != EINTR) return fail("io", "poll failed", 500);
        if (r <= 0) continue;
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return fail("io", "read failed", 500);
        }
        if (n == 0) return out;
        if (out.size() + static_cast<std::size_t>(n) > kExtractMaxOutput) return fail("limit", "extractor output too large", 422);
        out.append(buf.data(), static_cast<std::size_t>(n));
#endif
    }
}

}   // namespace

std::string attachment_name(std::string_view raw) {
    std::string path = raw.empty() ? std::string("file") : text::replace_all(raw, "\\", "/");
    std::string last;
    for (const auto part : text::split(path, '/')) {
        if (part.empty() || part == ".") continue;
        last = std::string(part);
    }
    const std::string name(cp_prefix(last, kNameMax));
    return name.empty() ? std::string("file") : name;
}

Result<stdfs::path> extractor_path() {
#if ASTRALA_WINDOWS
    // Windows: no execute bit; an absolute path to a regular file.
    const auto runnable = [](const stdfs::path& p) {
        std::error_code ec;
        return stdfs::is_regular_file(p, ec);
    };
    if (const char* env = std::getenv("ASTRALA_CHATS_EXTRACT"); env != nullptr && stdfs::path(env).is_absolute()) {
        if (runnable(env)) return stdfs::path(env);
        return fail("not_found", "ASTRALA_CHATS_EXTRACT is not an executable", 503);
    }
#else
    if (const char* env = std::getenv("ASTRALA_CHATS_EXTRACT"); env != nullptr && *env == '/') {
        if (::access(env, X_OK) == 0) return stdfs::path(env);
        return fail("not_found", "ASTRALA_CHATS_EXTRACT is not an executable", 503);
    }
#endif
    auto exe = proc::current_executable();
    if (!exe) return std::unexpected(exe.error());
    const stdfs::path dir = exe->parent_path();
    for (const stdfs::path& candidate : {dir / kProgram, dir.parent_path() / "feat_chats" / kProgram,
                                         dir.parent_path() / "src" / "feat_chats" / kProgram,
                                         dir.parent_path().parent_path() / "src" / "feat_chats" / kProgram}) {
#if ASTRALA_WINDOWS
        if (runnable(candidate)) return candidate.lexically_normal();
#else
        if (::access(candidate.c_str(), X_OK) == 0) return candidate.lexically_normal();
#endif
    }
    return fail("not_found", "the attachment extractor program (astrala-chats-extract) is missing", 503);
}

std::expected<Json, app::HttpError> extract_attachment(std::string_view raw_name, std::string_view data, const stdfs::path& work_dir_in,
                                                       bool vision) {
    const std::string name = attachment_name(raw_name);
    const std::string ext = ext_of(text::to_lower_ascii(name));
    // extract.py's dispatch order, as far as it refuses before parsing.
    const bool pdf = ext == ".pdf" || data.starts_with("%PDF-");
    const bool office = in(ext, {".docx", ".docm", ".dotx", ".xlsx", ".xlsm", ".xltx", ".pptx", ".pptm", ".potx", ".epub", ".eml"});
    const bool csv = ext == ".csv" || ext == ".tsv";
    const bool rtf = ext == ".rtf" || data.starts_with("{\\rtf");
    const stdfs::path kb_dir = work_dir_in.parent_path() / "kb-extract";
    // Pictures (every format ImageIO reads, Photoshop and camera RAW included; macOS, sandboxed): for a model that sees,
    // the picture as a JPEG (the chat page sends here only what it cannot draw itself); otherwise the text in it.
    if (!pdf && !office && !csv && !rtf && looks_like_image(ext, data)) {
        auto batch = feat_knowledge::pictures(kb_dir, picture_bundle({{name, std::string(data)}}), vision);
        if (!batch) {
            if (batch.error().status == 503) return std::unexpected(app::to_http_error(batch.error()));
            return std::unexpected(refusal(422, batch.error().message.empty() ? std::string("The image could not be read.") : batch.error().message));
        }
        if (batch->items.empty()) {
            if (batch->small > 0) return std::unexpected(refusal(422, "This picture is too small to read (under 48 pixels)."));
            return std::unexpected(refusal(422, "The image could not be read: it is damaged or in a format this Mac cannot open."));
        }
        if (vision) {
            Json one = Json::array();
            one.push_back(Json("data:image/jpeg;base64," + batch->items[0].jpeg_base64));
            return Json::object({{"name", name}, {"kind", "image"}, {"text", ""}, {"chars", 0ull}, {"truncated", false}, {"pictures", std::move(one)}});
        }
        std::string text = batch->items[0].text;
        if (text.find_first_not_of(" \t\r\n") == std::string::npos)
            return std::unexpected(refusal(422, "No text was found in this image, and the selected model cannot see pictures. "
                                                "Pick a model with vision to send the image itself."));
        const auto chars = static_cast<unsigned long long>(text::utf8_length(text));
        return Json::object({{"name", name}, {"kind", "image"}, {"text", std::move(text)}, {"chars", chars}, {"truncated", false}});
    }
    if (!pdf && !office && !csv && !rtf) {
        if (auto why = unreadable_kind(ext, data)) return std::unexpected(refusal(415, std::move(*why)));
    }
    if (!pdf && !office && csv && data.starts_with(std::string_view("PK\x03\x04", 4)) &&
        data.substr(0, 8192).find('\0') != std::string_view::npos)
        return std::unexpected(refusal(415, "This looks like binary data, not CSV."));

    auto program = extractor_path();
    if (!program) return std::unexpected(app::to_http_error(program.error()));
    if (auto st = fs::create_directories(work_dir_in, 0700); !st) return std::unexpected(app::to_http_error(st.error()));
    // The sandbox profile names files by their real path ("..", symlinks such as /tmp -> /private/tmp resolved).
    std::error_code ec;
    const stdfs::path work_dir = stdfs::canonical(work_dir_in, ec);
    const stdfs::path real_program = stdfs::canonical(*program, ec);
    if (work_dir.empty() || real_program.empty()) return std::unexpected(app::http_error(503, "The attachment extractor is not available."));
    const std::string tag = ids::token_hex(12);
    const stdfs::path input = work_dir / ("in-" + tag);
    const stdfs::path profile = work_dir / ("sb-" + tag + ".sb");
    struct Cleanup {
        stdfs::path a, b;
        ~Cleanup() {
            std::error_code ec;
            stdfs::remove(a, ec);
            stdfs::remove(b, ec);
        }
    } cleanup{input, profile};
    {
        auto fd = fs::open_beneath(work_dir, input.filename().string(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (!fd) return std::unexpected(app::to_http_error(fd.error()));
#if ASTRALA_WINDOWS
        if (!fd->write_all(data)) return std::unexpected(app::http_error(500, "Could not write the upload."));
#else
        std::string_view rest = data;
        while (!rest.empty()) {
            const ssize_t n = ::write(fd->get(), rest.data(), rest.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return std::unexpected(app::http_error(500, "Could not write the upload."));
            rest.remove_prefix(static_cast<std::size_t>(n));
        }
#endif
    }
    // A name with control characters cannot be an argument; only its extension matters to the extractor.
    std::string hint = name;
    if (!proc::is_safe_argument(hint, {.allow_leading_dash = true})) hint = proc::is_safe_argument("file" + ext) ? "file" + ext : "file";
    proc::SpawnOptions opts;
    opts.argv = {real_program.string(), input.string(), hint};
    opts.out = proc::Stdio::pipe();
    opts.err = proc::Stdio::null();
    proc::SandboxPolicy policy;
#if ASTRALA_MACOS
    policy.seatbelt = sandbox_profile(real_program, input);
#else
    // bubblewrap: the system libraries, the program and the one input file, read-only; no network, no other
    // processes, nothing writable.
    policy.files = proc::SandboxPolicy::Files::listed;
    policy.read = {input};
#if ASTRALA_WINDOWS
    policy.read.push_back(real_program.parent_path());   // AppContainer: the program and the DLLs beside it
#endif
    policy.network = proc::SandboxPolicy::Network::none;
    policy.fork = false;
#endif
    auto wrapped = proc::wrap_in_sandbox(std::move(opts), policy, profile);
    if (!wrapped) return std::unexpected(app::to_http_error(wrapped.error()));
    auto child = proc::Process::spawn(*wrapped);
    if (!child) return std::unexpected(app::to_http_error(child.error()));
    proc::UniqueFd out = child->take_stdout();
    const auto deadline = std::chrono::steady_clock::now() + kExtractTimeout;
    auto text_out = read_output(out.get(), deadline);
    if (!text_out) {
        child->kill_tree();
        (void)child->stop(std::chrono::milliseconds(0));
        if (text_out.error().code == "timeout") return std::unexpected(refusal(422, "The file could not be read (Timeout)."));
        return std::unexpected(refusal(422, "The file could not be read (Limit)."));
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    auto status = child->wait_for(std::max(left, std::chrono::milliseconds(1)));
    if (!status) {
        (void)child->stop(std::chrono::milliseconds(0));
        return std::unexpected(refusal(422, "The file could not be read (Timeout)."));
    }
    auto parsed = Json::parse(*text_out);
    if (!status->success() || !parsed || !parsed->is_object())
        return std::unexpected(refusal(422, "The file could not be read (Crash)."));
    const Json& r = *parsed;
    if (!r["ok"].bool_or(false)) {
        const std::string_view code = r["code"].string_or("");
        const int st = code == "unsupported" ? 415 : code == "limit" ? 413 : 422;
        return std::unexpected(refusal(st, std::string(r["message"].string_or("The file could not be read."))));
    }
    // Pictures inside the file: a PDF's embedded pictures (taken out by CoreGraphics) or the ones the extractor found.
    std::vector<std::pair<std::string, std::string>> found;
    for (const Json& p : r["pictures"].items()) {
        auto bytes = encoding::base64_decode(p["data"].string_or(""));
        if (bytes) found.emplace_back(std::string(p["name"].string_or("picture")), std::move(*bytes));
    }
    const bool is_pdf = r["kind"].string_or("") == "pdf";
    std::string text(r["text"].string_or(""));
    bool truncated = r["truncated"].bool_or(false);
    bool scanned = false;
    if (is_pdf && text.find_first_not_of(" \t\r\n\f\v") == std::string::npos) {
        // A scan: read the pages with macOS text recognition (at most 40 pages, 20 MB).
        auto pages = feat_knowledge::image_text(kb_dir, data);
        if (!pages && pages.error().status == 503) return std::unexpected(app::to_http_error(pages.error()));
        if (pages && pages->find_first_not_of(" \t\r\n") != std::string::npos) {
            text = std::move(*pages);
            scanned = true;
        }
    }
    // A model that sees gets the pictures as images (and a line saying so); any other gets the text in them. The text
    // of a scan's pages already holds what its pictures say.
    Json shown = Json::array();
    std::string note;
    if ((is_pdf && !(scanned && !vision)) || (!is_pdf && !found.empty())) {
        auto batch = feat_knowledge::pictures(kb_dir, is_pdf ? std::string(data) : picture_bundle(found), vision);
        if (!batch && batch.error().status == 503) return std::unexpected(app::to_http_error(batch.error()));
        if (batch && vision) {
            for (const auto& it : batch->items) shown.push_back(Json("data:image/jpeg;base64," + it.jpeg_base64));
            const std::size_t total = std::max(batch->found - std::min(batch->found, batch->small), shown.size());
            if (!(shown.size() == 0))
                note = total > shown.size()
                           ? std::format("[This file has {} pictures; the first {} are attached as images after this text.]", total, shown.size())
                           : std::format("[This file has {} picture{}; {} attached as image{} after this text.]", shown.size(),
                                         shown.size() == 1 ? "" : "s", shown.size() == 1 ? "it is" : "they are", shown.size() == 1 ? "" : "s");
        } else if (batch) {
            std::string section;
            std::size_t k = 0;
            for (const auto& it : batch->items) {
                ++k;
                if (it.text.find_first_not_of(" \t\r\n") == std::string::npos) continue;
                section += std::format("[Picture {}: {}]\n{}\n\n", k, it.name, it.text);
            }
            if (!section.empty()) note = "--- Text found in the pictures of this file ---\n\n" + section;
            else if (!batch->items.empty())
                note = std::format("[This file has {} picture{} with no text in {}. Pick a model with vision to look at {}.]",
                                   batch->items.size(), batch->items.size() == 1 ? "" : "s", batch->items.size() == 1 ? "it" : "them",
                                   batch->items.size() == 1 ? "it" : "them");
        }
    }
    const bool no_text = text.find_first_not_of(" \t\r\n\f\v") == std::string::npos;
    if (no_text && (shown.size() == 0) && (note.empty() || note.starts_with("[This file has"))) {
        if (is_pdf)
            return std::unexpected(refusal(422, "This PDF has no text in it and none could be recognised on its pages "
                                                "(it may be a scan of pictures without writing, or larger than 20 MB)."));
        return std::unexpected(refusal(422, "No text was found in this file."));
    }
    if (!note.empty()) text += (no_text ? "" : "\n\n") + note;
    if (text::utf8_length(text) > kTextMax) {
        text = std::string(cp_prefix(text, kTextMax));
        truncated = true;
    }
    Json result = Json::object({{"name", name}, {"kind", r["kind"]}, {"text", text},
                                {"chars", static_cast<unsigned long long>(text::utf8_length(text))}, {"truncated", truncated}});
    if (scanned) result.set("scanned", true);
    if (!(shown.size() == 0)) result.set("pictures", std::move(shown));
    for (const std::string_view k : {"pages", "sheets", "slides", "title", "date"}) {
        if (const Json* v = r.find(k)) result.set(k, *v);
    }
    return result;
}

}   // namespace astrala::feat_chats
