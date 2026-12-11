// Test-only stand-in for astrala-kb-extract: behaves according to the first word of its input file, so the tests
// can check what the server does when the extraction child crashes, floods its output, hangs or answers garbage.
//   OK <text>  -> a valid answer        CRASH -> abort()           FLOOD -> 70 MiB of output
//   HANG       -> sleeps 60 s           GARBAGE -> not JSON        EXIT1 -> a valid answer, then exit status 1
#include <fcntl.h>
#if ASTRALA_WINDOWS
#include <io.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>

namespace {
void put(std::string_view s) {
    while (!s.empty()) {
#if ASTRALA_WINDOWS
        const int n = ::_write(1, s.data(), static_cast<unsigned>(std::min<std::size_t>(s.size(), 1U << 30)));
#else
        const ssize_t n = ::write(1, s.data(), s.size());
#endif
        if (n <= 0) return;
        s.remove_prefix(static_cast<std::size_t>(n));
    }
}
}   // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 64;
#if ASTRALA_WINDOWS
    (void)::_setmode(1, _O_BINARY);
    const int fd = ::_open(argv[argc > 2 && std::string_view(argv[1]) == "--ocr" ? 2 : 1], _O_RDONLY | _O_BINARY);
    if (fd < 0) return 66;
    std::string in(4096, '\0');
    const int n = ::_read(fd, in.data(), static_cast<unsigned>(in.size()));
    ::_close(fd);
#else
    const int fd = ::open(argv[argc > 2 && std::string_view(argv[1]) == "--ocr" ? 2 : 1], O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 66;
    std::string in(4096, '\0');
    const ssize_t n = ::read(fd, in.data(), in.size());
    ::close(fd);
#endif
    in.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
    const std::string_view v(in);
    if (v.starts_with("CRASH")) std::abort();
    if (v.starts_with("HANG")) std::this_thread::sleep_for(std::chrono::seconds(60));
    if (v.starts_with("GARBAGE")) {
        put("this is not json");
        return 0;
    }
    if (v.starts_with("FLOOD")) {
        const std::string chunk(1 << 20, 'x');
        put(R"({"ok":true,"kind":"text","text":")");
        for (int i = 0; i < 70; ++i) put(chunk);
        put("\"}");
        return 0;
    }
    put(R"({"ok":true,"kind":"text","text":"fine text from the child"})");
    return v.starts_with("EXIT1") ? 1 : 0;
}
