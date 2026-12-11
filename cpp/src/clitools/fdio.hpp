// Descriptor reads and the terminal check of the two programs (private to clitools): read(2) / isatty(3) on POSIX,
// the C runtime's _read / _isatty on Windows (stdin is put in binary mode by prepare_stdio()).
#pragma once

#if ASTRALA_WINDOWS
#include <io.h>
#else
#include <unistd.h>
#endif

#include <cstddef>
#include <cstdint>

namespace astrala::clitools::fdio {

#if ASTRALA_WINDOWS
inline std::ptrdiff_t read_fd(int fd, void* into, std::size_t len) noexcept {
    const unsigned n = len > (1u << 30) ? (1u << 30) : static_cast<unsigned>(len);
    return ::_read(fd, into, n);
}
inline bool is_tty(int fd) noexcept { return ::_isatty(fd) != 0; }
#else
inline ssize_t read_fd(int fd, void* into, std::size_t len) noexcept { return ::read(fd, into, len); }
inline bool is_tty(int fd) noexcept { return ::isatty(fd) != 0; }
#endif

}   // namespace astrala::clitools::fdio
