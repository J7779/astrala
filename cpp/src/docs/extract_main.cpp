// astrala-docs-extract: runs one extraction in its own short-lived process so that a hostile document parsed by
// PDFKit or libxml2 cannot take the server down. The application (proc library) starts it with an argument vector,
// ideally sandboxed, with a time and memory limit, and reads its standard output:
//
//   astrala-docs-extract [--knowledge] [--name <upload name>] <path>
//
// Output on success (exit 0):   "ok <kind> <pages|-> <truncated 0|1> <chars>\n" followed by the UTF-8 text.
// Output on refusal (exit 2):   "error <code> <http status>\n<message>\n".
// Usage or I/O problems: exit 64 (usage) / 66 (cannot read the input), nothing on standard output.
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
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/docs/extract.hpp"

namespace {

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

// Reads a regular file of at most `cap` bytes (a reparse point at the path is not followed); nullopt otherwise.
std::optional<std::string> read_file(const char* path, std::size_t cap) {
    const std::string_view p(path);
    auto r = astrala::fs::read_file(std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(p.data()), p.size())),
                                    cap, false);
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

// Reads a regular file of at most `cap` bytes; nullopt otherwise.
std::optional<std::string> read_file(const char* path, std::size_t cap) {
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

}   // namespace

int main(int argc, char** argv) {
    using namespace astrala::docs;
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    Purpose purpose = Purpose::attachment;
    std::string_view name;
    const char* path = nullptr;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--knowledge") purpose = Purpose::knowledge;
        else if (a == "--name" && i + 1 < args.size()) name = args[++i];
        else if (path == nullptr && !a.starts_with("--")) path = args[i];
        else return 64;
    }
    if (path == nullptr) return 64;
    const auto data = read_file(path, kMaxInputBytes);
    if (!data) return 66;
    if (name.empty()) name = path;
    const auto r = extract_text(as_bytes(*data), name, purpose);
    if (!r) {
        (void)write_all(1, std::format("error {} {}\n{}\n", r.error().code, r.error().status, r.error().message));
        return 2;
    }
    const std::string pages = r->pages ? std::to_string(*r->pages) : std::string("-");
    if (!write_all(1, std::format("ok {} {} {} {}\n", r->kind, pages, r->truncated ? 1 : 0, r->chars))) return 74;
    if (!write_all(1, r->text)) return 74;
    return 0;
}
