// Owning file descriptor (move-only; closed in the destructor).
#pragma once

#if !ASTRALA_WINDOWS
#include <unistd.h>
#endif

#include <utility>

namespace astrala::http {

#if ASTRALA_WINDOWS
// Windows: the descriptor is a C runtime file descriptor or a Winsock socket value; closes whichever it is
// (fileio_windows.cpp).
void close_descriptor(int fd) noexcept;
#endif

class Fd {
public:
    Fd() noexcept = default;
    explicit Fd(int fd) noexcept : fd_(fd) {}
    Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
    Fd& operator=(Fd&& o) noexcept {
        if (this != &o) {
            reset();
            fd_ = std::exchange(o.fd_, -1);
        }
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }

    // The descriptor, or -1.
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    // Closes the descriptor now (idempotent).
    void reset() noexcept {
#if ASTRALA_WINDOWS
        if (fd_ >= 0) close_descriptor(fd_);
#else
        if (fd_ >= 0) ::close(fd_);
#endif
        fd_ = -1;
    }

private:
    int fd_ = -1;
};

}   // namespace astrala::http
