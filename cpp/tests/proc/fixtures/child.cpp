// Hostile and helpful child behaviours for the proc library's tests: the C++ replacement of scripts/child.py
// (removed 2026-12-10 with the Python tooling), same modes, same output.
//
//     astrala-test-proc-child <mode> [args...]
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(__APPLE__)
#include <crt_externs.h>
static char** env_array() { return *_NSGetEnviron(); }
#else
extern char** environ;
static char** env_array() { return environ; }
#endif
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

void say(std::string_view s) {
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fflush(stdout);
}

void write_all(int fd, std::string_view s) {
    while (!s.empty()) {
        const ssize_t n = ::write(fd, s.data(), s.size());
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            std::_Exit(0);   // the reader is gone (the tests close the pipe)
        }
        s.remove_prefix(static_cast<std::size_t>(n));
    }
}

[[noreturn]] void sleep_forever(int seconds = 120) {
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    std::_Exit(0);
}

long long as_ll(rlim_t v) { return v == RLIM_INFINITY ? -1 : static_cast<long long>(v); }

long arg_long(const std::vector<std::string>& args, std::size_t i, long fallback) {
    if (i >= args.size()) return fallback;
    char* end = nullptr;
    const long v = std::strtol(args[i].c_str(), &end, 10);
    return end != nullptr && *end == '\0' ? v : fallback;
}

}   // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fputs("unknown mode\n", stderr);
        return 2;
    }
    const std::string mode = argv[1];
    const std::vector<std::string> args(argv + 2, argv + argc);
    if (mode == "env") {
        std::vector<std::string> lines;
        for (char** e = env_array(); e != nullptr && *e != nullptr; ++e) lines.emplace_back(*e);
        std::ranges::sort(lines, [](const std::string& a, const std::string& b) {
            return a.substr(0, a.find('=')) < b.substr(0, b.find('='));
        });
        std::string out;
        for (const auto& l : lines) out += l + "\n";
        say(out);
    } else if (mode == "exit") {
        std::_Exit(static_cast<int>(arg_long(args, 0, 0)));
    } else if (mode == "fds") {
        std::vector<int> fds;
        if (DIR* d = ::opendir("/dev/fd")) {
            while (const dirent* e = ::readdir(d)) {
                if (e->d_name[0] >= '0' && e->d_name[0] <= '9') fds.push_back(std::atoi(e->d_name));
            }
            ::closedir(d);
        }
        std::ranges::sort(fds);
        std::string out;
        for (std::size_t i = 0; i < fds.size(); ++i) out += (i ? " " : "") + std::to_string(fds[i]);
        say(out + "\n");
    } else if (mode == "ignore_term") {
        ::signal(SIGTERM, SIG_IGN);
        say("ready\n");
        sleep_forever();
    } else if (mode == "fork_exit" || mode == "fork_stay" || mode == "fork_setsid") {
        if (mode != "fork_exit") ::signal(SIGTERM, SIG_IGN);   // before the pids are printed (the test signals then)
        std::string pids;
        for (int i = 0; i < 3; ++i) {
            const pid_t pid = ::fork();
            if (pid == 0) {
                if (mode == "fork_setsid") ::setsid();
                ::signal(SIGTERM, SIG_IGN);
                for (int fd = 0; fd < 3; ++fd) ::close(fd);   // do not hold the parent's pipe open
                sleep_forever();
            }
            pids += (i ? " " : "") + std::to_string(pid);
        }
        say(pids + "\n");
        if (mode == "fork_exit") std::_Exit(0);
        sleep_forever();
    } else if (mode == "close_stdout") {
        say("bye\n");
        ::close(1);
        sleep_forever();
    } else if (mode == "flood_line") {   // one endless line
        const std::string chunk(65536, 'x');
        while (true) write_all(1, chunk);
    } else if (mode == "flood_lines") {
        std::string block;
        for (int i = 0; i < 600; ++i) block += std::string(100, 'y') + "\n";
        while (true) write_all(1, block);
    } else if (mode == "bytes") {   // N bytes of output, then exit
        const auto n = static_cast<std::size_t>(std::max(0L, arg_long(args, 0, 0)));
        std::string out;
        out.reserve(n);
        for (std::size_t i = 0; i < n; ++i) out.push_back(static_cast<char>('0' + i % 10));
        write_all(1, out);
    } else if (mode == "limits") {
        const std::pair<const char*, int> names[] = {
            {"RLIMIT_CPU", RLIMIT_CPU}, {"RLIMIT_FSIZE", RLIMIT_FSIZE}, {"RLIMIT_NOFILE", RLIMIT_NOFILE}, {"RLIMIT_CORE", RLIMIT_CORE}};
        std::string out;
        for (const auto& [name, which] : names) {
            rlimit r{};
            ::getrlimit(which, &r);
            out += std::string(name) + "=" + std::to_string(as_ll(r.rlim_cur)) + "," + std::to_string(as_ll(r.rlim_max)) + "\n";
        }
        say(out);
    } else if (mode == "alloc") {   // hold N MiB resident for a while
        const auto mib = static_cast<std::size_t>(std::max(0L, arg_long(args, 0, 0)));
        std::vector<unsigned char> block(mib * 1024 * 1024);
        for (std::size_t i = 0; i < block.size(); i += 4096) block[i] = 1;
        say("held\n");
        const double secs = args.size() > 1 ? std::strtod(args[1].c_str(), nullptr) : 2.0;
        std::this_thread::sleep_for(std::chrono::duration<double>(secs));
        volatile unsigned char keep = block.empty() ? 0 : block[0];
        (void)keep;
    } else if (mode == "sigmask") {   // signals blocked / ignored at start must be the defaults
        struct sigaction sa {};
        ::sigaction(SIGTERM, nullptr, &sa);
        const bool dfl = sa.sa_handler == SIG_DFL;
        sigset_t cur;
        sigemptyset(&cur);
        ::pthread_sigmask(SIG_BLOCK, nullptr, &cur);
        bool none = true;
        for (int s = 1; s < NSIG; ++s) none = none && sigismember(&cur, s) != 1;
        say(std::string(dfl ? "True" : "False") + " " + (none ? "True" : "False") + "\n");
    } else if (mode == "stderr") {
        say("out\n");
        std::fputs("err\n", stderr);
        std::fflush(stderr);
    } else if (mode == "cr") {
        say("a\rb\nc\r\nlast");
    } else if (mode == "flock_hold") {   // hold an exclusive flock on a file until stdin closes
        if (args.empty()) return 2;
        const int fd = ::open(args[0].c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0 || ::flock(fd, LOCK_EX) != 0) return 1;
        say("locked\n");
        char buf[4096];
        while (::read(0, buf, sizeof buf) > 0) {
        }
    } else {
        std::fputs("unknown mode\n", stderr);
        std::_Exit(2);
    }
    return 0;
}
