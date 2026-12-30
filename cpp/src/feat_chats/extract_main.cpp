// astrala-chats-extract: one attachment extraction (astrala/extract.py extract(name, data)) in a short-lived,
// sandboxed child process, so that a hostile document parsed by PDFKit or libxml2 cannot reach the server.
//
//   astrala-chats-extract <input path> <upload name>
//
// Prints one JSON object on standard output and exits 0:
//   {"ok": true, "kind", "text", "chars", "truncated", "pages"?, "sheets"?, "slides"?, "title"?, "date"?,
//    "pictures"?: [{"name", "data" (base64)}]}
//   {"ok": false, "code": "unsupported"|"damaged"|"limit"|..., "status": 415|422|413|..., "message": "..."}
// Exit 64: usage; 66: the input cannot be read. (astrala-docs-extract of the docs library prints no sheet / slide
// metadata, which the chat route returns; this program adds it.)
#if ASTRALA_WINDOWS
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <filesystem>
#include <vector>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "astrala/base/encoding.hpp"
#include "astrala/base/json.hpp"
#include "astrala/docs/extract.hpp"

namespace {

constexpr std::size_t kMaxInput = 25ull * 1024 * 1024;   // chatx.EXTRACT_LIMIT_MB

#if ASTRALA_WINDOWS
// Windows: standard output in binary mode (no \n -> \r\n), the input through a HANDLE that does not follow a reparse
// point and must be a regular disk file, the arguments as UTF-16 converted to UTF-8.
bool write_all(int, std::string_view s) {
    HANDLE h = ::GetStdHandle(STD_OUTPUT_HANDLE);
    while (!s.empty()) {
        DWORD done = 0;
        const DWORD chunk = s.size() > 0x40000000u ? 0x40000000u : static_cast<DWORD>(s.size());
        if (!::WriteFile(h, s.data(), chunk, &done, nullptr) || done == 0) return false;
        s.remove_prefix(done);
    }
    return true;
}

std::optional<std::string> read_input(const std::filesystem::path& path) {
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    std::optional<std::string> out;
    FILE_ATTRIBUTE_TAG_INFO tag{};
    LARGE_INTEGER size{};
    if (::GetFileType(h) == FILE_TYPE_DISK && ::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof tag) &&
        (tag.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0 && ::GetFileSizeEx(h, &size) &&
        size.QuadPart >= 0 && static_cast<std::uint64_t>(size.QuadPart) <= kMaxInput) {
        std::string data(static_cast<std::size_t>(size.QuadPart), '\0');
        std::size_t done = 0;
        bool ok = true;
        while (done < data.size()) {
            DWORD n = 0;
            if (!::ReadFile(h, data.data() + done, static_cast<DWORD>(data.size() - done), &n, nullptr) || n == 0) {
                ok = false;
                break;
            }
            done += n;
        }
        if (ok) out = std::move(data);
    }
    ::CloseHandle(h);
    return out;
}

std::string utf8(const wchar_t* w) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    s.resize(static_cast<std::size_t>(n - 1));
    return s;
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

std::optional<std::string> read_input(const char* path) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return std::nullopt;
    struct stat st {};
    std::optional<std::string> out;
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 && static_cast<std::uint64_t>(st.st_size) <= kMaxInput) {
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

int run(int argc, char** argv) {
#if ASTRALA_WINDOWS
    (void)argc;
    (void)argv;
    int wargc = 0;
    wchar_t** wargv = ::CommandLineToArgvW(::GetCommandLineW(), &wargc);
    if (wargv == nullptr) return 64;
    std::vector<std::wstring> args(wargv, wargv + wargc);
    ::LocalFree(wargv);
    if (args.size() != 3) return 64;
    const auto data = read_input(std::filesystem::path(args[1]));
    if (!data) return 66;
    const std::string name_text = utf8(args[2].c_str());
    const std::string_view name = name_text;
#else
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    if (args.size() != 3) return 64;
    const auto data = read_input(args[1]);
    if (!data) return 66;
    const std::string_view name = args[2];
#endif
    const auto bytes = std::as_bytes(std::span<const char>(data->data(), data->size()));
    const auto r = astrala::docs::extract_text(bytes, name, astrala::docs::Purpose::attachment);
    astrala::Json out = astrala::Json::object();
    if (!r) {
        out.set("ok", false);
        out.set("code", r.error().code);
        out.set("status", r.error().status);
        out.set("message", r.error().message);
    } else {
        out.set("ok", true);
        out.set("kind", r->kind);
        out.set("text", r->text);
        out.set("chars", static_cast<unsigned long long>(r->chars));
        out.set("truncated", r->truncated);
        if (r->pages) out.set("pages", static_cast<unsigned long long>(*r->pages));
        if (r->sheets) {
            astrala::Json sheets = astrala::Json::array();
            for (const auto& s : *r->sheets) sheets.push_back(s);
            out.set("sheets", std::move(sheets));
        }
        if (r->slides) out.set("slides", static_cast<unsigned long long>(*r->slides));
        if (!r->title.empty()) out.set("title", r->title);
        if (!r->date.empty()) out.set("date", r->date);
        if (!r->pictures.empty()) {   // pictures inside the file, as stored (the server converts or reads them)
            astrala::Json pics = astrala::Json::array();
            for (const auto& p : r->pictures)
                pics.push_back(astrala::Json::object({{"name", p.name}, {"data", astrala::encoding::base64_encode(p.data)}}));
            out.set("pictures", std::move(pics));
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
