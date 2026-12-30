// astrala-kb-extract: text of one knowledge-base document (astrala/knowledge.py extract_doc) or the text in one image
// (astrala/extract.py ocr_image, macOS Vision), in a short-lived child process, so that a hostile document parsed by
// PDFKit, libxml2, ImageIO or Vision cannot reach the server.
//
//   astrala-kb-extract <input path> <document name>     -> {"ok", "kind", "text", "title"?, "date"?, "tags"?}
//   astrala-kb-extract --ocr <input path>               -> {"ok", "text"}
//   astrala-kb-extract --pictures <input path> see|read  -> {"ok", "found", "small", "unreadable",
//                                                          "items": [{"name", "width", "height", "jpeg" (base64) | "text"}]}
//     (input: a PDF, whose embedded pictures are taken, or a picture bundle, see ocr_vision.hpp)
// Failures: {"ok": false, "code", "status", "message"}. Exit 64: usage; 66: the input cannot be read.
#if ASTRALA_WINDOWS
#include <windows.h>

#include <algorithm>
#include <filesystem>

#include "astrala/base/fs.hpp"
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "astrala/base/encoding.hpp"
#include "astrala/base/json.hpp"
#include "astrala/docs/extract.hpp"
#include "ocr_vision.hpp"

namespace {

constexpr std::uint64_t kMaxInput = 20ull * 1000 * 1000;   // knowledge.MAX_FILE_BYTES (images: 20 MiB, checked below)

#if ASTRALA_WINDOWS
// fd 1 is standard output; written with WriteFile on the standard handle (no text-mode line-ending translation).
bool write_all(int fd, std::string_view s) {
    HANDLE h = ::GetStdHandle(fd == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
    while (!s.empty()) {
        DWORD n = 0;
        if (::WriteFile(h, s.data(), static_cast<DWORD>(std::min<std::size_t>(s.size(), 1U << 30)), &n, nullptr) == FALSE || n == 0) {
            return false;
        }
        s.remove_prefix(n);
    }
    return true;
}

// A regular file of at most `cap` bytes (a reparse point at the path is not followed, as O_NOFOLLOW); nullopt otherwise.
std::optional<std::string> read_input(const char* path, std::uint64_t cap) {
    const std::string_view p(path);
    auto r = astrala::fs::read_file(std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(p.data()), p.size())),
                                    static_cast<std::size_t>(cap), false);
    if (!r) return std::nullopt;
    return std::move(*r);
}
#else
bool write_all(int fd, std::string_view s) {
    while (!s.empty()) {
        const ssize_t n = ::write(fd, s.data(), s.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        s.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

std::optional<std::string> read_input(const char* path, std::uint64_t cap) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::nullopt;
    struct stat st {};
    std::optional<std::string> out;
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 && static_cast<std::uint64_t>(st.st_size) <= cap) {
        std::string data(static_cast<std::size_t>(st.st_size), '\0');
        std::size_t done = 0;
        bool ok = true;
        while (done < data.size()) {
            const ssize_t n = ::read(fd, data.data() + done, data.size() - done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                ok = false;
                break;
            }
            done += static_cast<std::size_t>(n);
        }
        if (ok) out = std::move(data);
    }
    ::close(fd);
    return out;
}
#endif

astrala::Json failure(const astrala::Error& e) {
    return astrala::Json::object({{"ok", false}, {"code", e.code}, {"status", e.status}, {"message", e.message}});
}

int run(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    if (args.size() == 4 && std::string_view(args[1]) == "--pictures") {
        const auto input = read_input(args[2], 64ull * 1024 * 1024);
        if (!input) return 66;
        const bool see = std::string_view(args[3]) == "see";
        auto r = astrala::feat_knowledge::process_pictures(*input, see);
        if (!r) return write_all(1, failure(r.error()).dump()) ? 0 : 74;
        astrala::Json items = astrala::Json::array();
        for (const auto& it : r->items) {
            astrala::Json j = astrala::Json::object({{"name", it.name}, {"width", static_cast<unsigned long long>(it.width)},
                                                     {"height", static_cast<unsigned long long>(it.height)}});
            if (see) j.set("jpeg", astrala::encoding::base64_encode(it.jpeg));
            else j.set("text", it.text);
            items.push_back(std::move(j));
        }
        astrala::Json out = astrala::Json::object({{"ok", true}, {"found", static_cast<unsigned long long>(r->found)},
                                                   {"small", static_cast<unsigned long long>(r->small)},
                                                   {"unreadable", static_cast<unsigned long long>(r->unreadable)}, {"items", std::move(items)}});
        return write_all(1, out.dump()) ? 0 : 74;
    }
    if (args.size() != 3) return 64;
    const bool ocr = std::string_view(args[1]) == "--ocr";
    const auto data = read_input(ocr ? args[2] : args[1], ocr ? 20ull * 1024 * 1024 + 1 : kMaxInput + 1);
    if (!data) return 66;
    astrala::Json out = astrala::Json::object();
    if (ocr) {
        auto r = astrala::feat_knowledge::ocr_image(*data);
        out = r ? astrala::Json::object({{"ok", true}, {"text", *r}}) : failure(r.error());
        return write_all(1, out.dump()) ? 0 : 74;
    }
    const auto bytes = std::as_bytes(std::span<const char>(data->data(), data->size()));
    const auto r = astrala::docs::extract_text(bytes, args[2], astrala::docs::Purpose::knowledge);
    if (!r) {
        out = failure(r.error());
    } else {
        out.set("ok", true);
        out.set("kind", r->kind);
        out.set("text", r->text);
        if (!r->title.empty()) out.set("title", r->title);
        if (!r->date.empty()) out.set("date", r->date);
        if (!r->tags.empty()) {
            astrala::Json tags = astrala::Json::array();
            for (const auto& t : r->tags) tags.push_back(t);
            out.set("tags", std::move(tags));
        }
    }
    return write_all(1, out.dump()) ? 0 : 74;
}

}   // namespace

int main(int argc, char** argv) {
    const int code = run(argc, argv);
#if ASTRALA_WINDOWS
    // The answer is written and nothing else is kept: end here. An ordinary exit runs the shutdown code of every
    // library loaded for PDFs and pictures while their threads are ended wherever they are, and now and then one of
    // them waits for good; the server would then call a document it has already been given unreadable.
    (void)::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code));
#endif
    return code;
}
