// Process hygiene and private file handling of the licence generator (POSIX + macOS).
#include "system.hpp"

#include <fcntl.h>
#include <pwd.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <format>
#include <vector>

namespace astrala::licensing {
namespace {

class Fd {
public:
    explicit Fd(int fd) noexcept : fd_(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() {
        if (fd_ >= 0) ::close(fd_);
    }
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool ok() const noexcept { return fd_ >= 0; }

private:
    int fd_;
};

Status write_all(int fd, std::string_view content) {
    std::size_t done = 0;
    while (done < content.size()) {
        const ssize_t n = ::write(fd, content.data() + done, content.size() - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return fail("io", "write failed");
        }
        done += static_cast<std::size_t>(n);
    }
    if (::fsync(fd) != 0) return fail("io", "fsync failed");
    return {};
}

// Reads one line (without the newline) into a fixed secure buffer.
Result<license::SecureBytes> read_line(int fd) {
    license::SecureBytes buf(kMaxPassphrase + 1);
    std::size_t len = 0;
    while (true) {
        char c = 0;
        const ssize_t n = ::read(fd, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || c == '\n') break;
        if (len >= kMaxPassphrase) {
            c = 0;
            return fail("invalid", std::format("passphrase longer than {} bytes", kMaxPassphrase));
        }
        buf.span()[len++] = static_cast<std::uint8_t>(c);
        c = 0;
    }
    if (len > 0 && buf.span()[len - 1] == '\r') --len;
    buf.truncate(len);
    return buf;
}

class EchoOff {
public:
    explicit EchoOff(int fd) noexcept : fd_(fd) {
        if (::tcgetattr(fd_, &saved_) == 0) {
            termios t = saved_;
            t.c_lflag &= ~static_cast<tcflag_t>(ECHO | ECHONL);
            t.c_lflag |= ICANON;
            active_ = ::tcsetattr(fd_, TCSAFLUSH, &t) == 0;
        }
    }
    EchoOff(const EchoOff&) = delete;
    EchoOff& operator=(const EchoOff&) = delete;
    ~EchoOff() {
        if (active_) (void)::tcsetattr(fd_, TCSAFLUSH, &saved_);
    }
    [[nodiscard]] bool active() const noexcept { return active_; }

private:
    int fd_;
    termios saved_{};
    bool active_ = false;
};

}   // namespace

Status harden_process() {
    ::umask(077);
    const rlimit none{0, 0};
    if (::setrlimit(RLIMIT_CORE, &none) != 0) return fail("hygiene", "could not disable core dumps");
    if (::geteuid() == 0 || ::getuid() == 0) return fail("hygiene", "refusing to run as root");
#if defined(ASTRALA_LICENSE_DENY_ATTACH)
    // Release builds: debuggers cannot attach to read the decrypted key from memory.
    (void)::ptrace(PT_DENY_ATTACH, 0, nullptr, 0);
#endif
    return {};
}

Result<std::string> read_file(const std::string& path, std::size_t max_bytes) {
    Fd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd.ok()) return fail("io", std::format("cannot open {}", path));
    struct stat st {};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) return fail("io", std::format("{} is not a regular file", path));
    if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > max_bytes) {
        return fail("limit", std::format("{} is larger than {} bytes", path, max_bytes));
    }
    std::string out(static_cast<std::size_t>(st.st_size), '\0');
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::read(fd.get(), out.data() + done, out.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<std::size_t>(n);
    }
    out.resize(done);
    return out;
}

Status write_new_file(const std::string& path, std::string_view content) {
    Fd fd(::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd.ok()) return fail("io", std::format("cannot create {} (it may already exist)", path));
    return write_all(fd.get(), content);
}

Status replace_file(const std::string& path, std::string_view content) {
    const std::string tmp = path + ".tmp-" + std::to_string(::getpid());
    (void)::unlink(tmp.c_str());
    {
        Fd fd(::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!fd.ok()) return fail("io", std::format("cannot create {}", tmp));
        if (auto st = write_all(fd.get(), content); !st) {
            (void)::unlink(tmp.c_str());
            return st;
        }
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        (void)::unlink(tmp.c_str());
        return fail("io", std::format("cannot replace {}", path));
    }
    return {};
}

bool file_exists(const std::string& path) noexcept {
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0;
}

Status check_private_dir(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) return fail("permission", std::format("{} does not exist", path));
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return fail("permission", std::format("{} is not a directory", path));
    if (st.st_uid != ::getuid()) return fail("permission", std::format("{} belongs to another user", path));
    if ((st.st_mode & 077) != 0) {
        return fail("permission", std::format("{} is accessible to other users (mode {:o}); run: chmod 700 '{}'", path,
                                              st.st_mode & 0777, path));
    }
    return {};
}

Status ensure_private_dir(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        if (::mkdir(path.c_str(), 0700) != 0) return fail("io", std::format("cannot create directory {}", path));
    }
    return check_private_dir(path);
}

Status check_private_file(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) return fail("io", std::format("{} does not exist", path));
    if (!S_ISREG(st.st_mode)) return fail("permission", std::format("{} is not a regular file", path));
    if (st.st_uid != ::getuid()) return fail("permission", std::format("{} belongs to another user", path));
    if ((st.st_mode & 077) != 0) {
        return fail("permission", std::format("{} is readable by other users; run: chmod 600 '{}'", path, path));
    }
    return {};
}

std::string parent_dir(const std::string& path) {
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos) return ".";
    if (slash == 0) return "/";
    return path.substr(0, slash);
}

std::string join(const std::string& dir, std::string_view name) {
    if (!dir.empty() && dir.back() == '/') return dir + std::string(name);
    return dir + "/" + std::string(name);
}

std::string home_dir() {
    const passwd* pw = ::getpwuid(::getuid());
    if (pw != nullptr && pw->pw_dir != nullptr) return std::string(pw->pw_dir);
    return "/";
}

bool inside_git_repository(const std::string& path) {
    // Start from the nearest existing ancestor, resolved.
    std::string p = path;
    std::array<char, PATH_MAX> buf{};
    while (::realpath(p.c_str(), buf.data()) == nullptr) {
        const std::string up = parent_dir(p);
        if (up == p) return false;
        p = up;
    }
    std::string cur(buf.data());
    while (true) {
        if (file_exists(join(cur, ".git"))) return true;
        if (cur == "/") return false;
        cur = parent_dir(cur);
    }
}

Status check_secret_location(const std::string& path) {
    if (inside_git_repository(path)) {
        return fail("permission", std::format("{} is inside a git repository; keep keys and the ledger outside "
                                              "any repository so they are never committed",
                                              path));
    }
    return {};
}

Result<license::SecureBytes> read_passphrase(std::string_view prompt, std::optional<int> fd, bool confirm,
                                             bool enforce_minimum) {
    license::SecureBytes first;
    if (fd) {
        if (*fd < 0 || *fd > 1024) return fail("invalid", "--passphrase-fd must be an open file descriptor");
        auto line = read_line(*fd);
        if (!line) return line;
        first = std::move(*line);
    } else {
        Fd tty(::open("/dev/tty", O_RDWR | O_CLOEXEC));
        if (!tty.ok()) return fail("invalid", "no terminal to read the passphrase from (use --passphrase-fd N)");
        EchoOff echo(tty.get());
        if (!echo.active()) return fail("invalid", "cannot turn off terminal echo");
        const auto ask = [&](std::string_view p) -> Result<license::SecureBytes> {
            (void)::write(tty.get(), p.data(), p.size());
            auto line = read_line(tty.get());
            (void)::write(tty.get(), "\n", 1);
            return line;
        };
        auto a = ask(prompt);
        if (!a) return a;
        first = std::move(*a);
        if (confirm) {
            auto b = ask("Repeat the passphrase: ");
            if (!b) return b;
            if (!license::equal_constant_time(first.view(), b->view())) {
                return fail("invalid", "the passphrases do not match");
            }
        }
    }
    if (enforce_minimum && first.size() < kMinPassphrase) {
        return fail("invalid", std::format("the passphrase must have at least {} characters", kMinPassphrase));
    }
    if (first.empty()) return fail("invalid", "empty passphrase");
    return first;
}

std::string current_user() {
    const passwd* pw = ::getpwuid(::getuid());
    if (pw != nullptr && pw->pw_name != nullptr) return std::string(pw->pw_name);
    return std::format("uid-{}", ::getuid());
}

std::int64_t unix_now() noexcept {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

Result<std::int64_t> parse_date(std::string_view t) {
    const auto digits = [&](std::size_t from, std::size_t n, int& out) {
        out = 0;
        for (std::size_t i = from; i < from + n; ++i) {
            if (t[i] < '0' || t[i] > '9') return false;
            out = out * 10 + (t[i] - '0');
        }
        return true;
    };
    int y = 0, m = 0, d = 0;
    if (t.size() != 10 || t[4] != '-' || t[7] != '-' || !digits(0, 4, y) || !digits(5, 2, m) || !digits(8, 2, d)) {
        return fail("invalid", std::format("'{}' is not a date (YYYY-MM-DD)", t));
    }
    const std::chrono::year_month_day ymd{std::chrono::year{y}, std::chrono::month{static_cast<unsigned>(m)},
                                          std::chrono::day{static_cast<unsigned>(d)}};
    if (!ymd.ok() || y < 1970) return fail("invalid", std::format("'{}' is not a valid date", t));
    const std::chrono::sys_days days{ymd};
    return std::chrono::duration_cast<std::chrono::seconds>(days.time_since_epoch()).count();
}

std::string format_time(std::int64_t t) {
    const std::chrono::sys_seconds s{std::chrono::seconds{t}};
    return std::format("{:%Y-%m-%d %H:%M:%S} UTC", s);
}

}   // namespace astrala::licensing
