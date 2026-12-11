// `interpreter` helper program: runs the JavaScript the agent writes, one job per process, inside the code
// interpreter's deny-by-default Seatbelt profile (feat_devtools builds the profile, rlimits, wall-clock timeout, memory
// watchdog and output caps; nothing of that moves here). Replaces cpp/helpers/interpreter.py (astrala/interpreter.py
// BOOT) and keeps its protocol: NOT protocol v1 on purpose.
//
//   stdin:  one JSON job {code, files: {name: text}, paths: [...] (ignored), timeout: seconds (optional)}
//   cwd:    the job folder (files are written there; the only folder the profile lets it write)
//   stdout: console.log / print output, then the value of the last expression (as a REPL shows it)
//   stderr: console.warn / console.error; an uncaught error as "<Name>: <message>" and its stack; exit status 1
//
// Extra to Python: `fs.readText(name)`, `fs.writeText(name, text)`, `fs.list()`, `fs.exists(name)` for plain file
// names in the job folder only (what the Python code could reach there with open()). A last value that is an array of
// objects is also written as result_table.csv (Python wrote a pandas DataFrame there).
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <format>
#include <string>
#include <vector>

#include "astrala/base/json.hpp"
#include "js_engine.hpp"

using astrala::Json;
using astrala::Result;

namespace {

constexpr std::size_t kMaxJobBytes = 32u * 1024 * 1024;       // code (200 000 chars) + files (5 MB) fit easily
constexpr std::size_t kMaxStreamBytes = 4u * 1024 * 1024;      // per stream; the core keeps far less (64 000)
constexpr std::size_t kMaxReadBytes = 5u * 1024 * 1024;        // fs.readText
constexpr std::size_t kMaxWriteBytes = 20u * 1024 * 1024;      // fs.writeText (RLIMIT_FSIZE is the core's bound)
constexpr std::size_t kMaxNameBytes = 255;
constexpr std::size_t kMaxListed = 1000;
constexpr std::size_t kMaxTableRows = 100'000;
constexpr double kMaxSelfTimeout = 600;                        // seconds; the core's own limit is 120

struct Stream {
    int fd;
    std::size_t written = 0;
    bool cut = false;
    void line(std::string_view text) {
        if (cut) return;
        std::string s(text);
        s.push_back('\n');
        if (written + s.size() > kMaxStreamBytes) {
            // Keep the part that fits, then the marker: the core counts what arrives (its cap is 64 000 characters and
            // it stops the job past that, as Python did), so an oversized line must not shrink to a short marker.
            s.resize(kMaxStreamBytes - std::min(written, kMaxStreamBytes));
            s += "\n[output truncated: more than 4 MiB]\n";
            cut = true;
        }
        written += s.size();
        std::string_view v(s);
        while (!v.empty()) {
            const ssize_t n = ::write(fd, v.data(), v.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return;
            v.remove_prefix(static_cast<std::size_t>(n));
        }
    }
};

// A plain file name inside the job folder: no separator, not "." or "..", no NUL, not hidden-by-path tricks.
bool plain_name(std::string_view n) noexcept {
    return !n.empty() && n.size() <= kMaxNameBytes && n != "." && n != ".." && n.find('/') == std::string_view::npos &&
           n.find('\0') == std::string_view::npos;
}

Result<std::string> read_small(const std::string& name, std::size_t cap) {
    const int fd = ::open(name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return astrala::fail("io", std::format("cannot open {}: {}", name, std::strerror(errno)));
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return astrala::fail("io", std::format("{} is not a regular file", name));
    }
    std::string out;
    char buf[65536];
    while (true) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (out.size() + static_cast<std::size_t>(n) > cap) {
            ::close(fd);
            return astrala::fail("limit", std::format("{} is larger than {} bytes", name, cap));
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
}

Result<void> write_text(const std::string& name, std::string_view text) {
    const int fd = ::open(name.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return astrala::fail("io", std::format("cannot write {}: {}", name, std::strerror(errno)));
    while (!text.empty()) {
        const ssize_t n = ::write(fd, text.data(), text.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ::close(fd);
            return astrala::fail("io", std::format("cannot write {}: {}", name, std::strerror(errno)));
        }
        text.remove_prefix(static_cast<std::size_t>(n));
    }
    ::close(fd);
    return {};
}

std::string csv_cell(const Json& v) {
    std::string s = v.is_string() ? v.str() : (v.is_null() ? std::string() : v.dump());
    if (s.find_first_of(",\"\n\r") == std::string::npos) return s;
    std::string q = "\"";
    for (char c : s) {
        if (c == '"') q += "\"\"";
        else q.push_back(c);
    }
    q += '"';
    return q;
}

// An array of objects as result_table.csv (columns: keys in order of first appearance).
void write_table(const Json& v) {
    if (!v.is_array() || v.size() == 0 || v.size() > kMaxTableRows) return;
    std::vector<std::string> cols;
    for (const auto& row : v.items()) {
        if (!row.is_object()) return;
        for (const auto& [k, x] : row.members())
            if (std::ranges::find(cols, k) == cols.end()) cols.push_back(k);
    }
    std::string out;
    for (std::size_t i = 0; i < cols.size(); ++i) out += (i ? "," : "") + csv_cell(Json(cols[i]));
    out += "\n";
    for (const auto& row : v.items()) {
        for (std::size_t i = 0; i < cols.size(); ++i) {
            const Json* c = row.find(cols[i]);
            out += (i ? "," : "") + csv_cell(c ? *c : Json());
        }
        out += "\n";
        if (out.size() > kMaxWriteBytes) return;
    }
    (void)write_text("result_table.csv", out);
}

// "fn@code:3:9" -> "  at fn (line 3, column 9)"; "global code@code:2:2" -> "  at line 2, column 2".
std::string format_stack(std::string_view stack) {
    std::string out;
    while (!stack.empty()) {
        const auto nl = stack.find('\n');
        std::string_view f = stack.substr(0, nl);
        stack = nl == std::string_view::npos ? std::string_view() : stack.substr(nl + 1);
        const auto at = f.rfind('@');
        std::string_view fn = at == std::string_view::npos ? std::string_view() : f.substr(0, at);
        std::string_view where = at == std::string_view::npos ? f : f.substr(at + 1);
        if (!where.starts_with("code:")) continue;   // frames inside built-ins say nothing useful
        where.remove_prefix(5);
        const auto colon = where.find(':');
        const std::string_view line = where.substr(0, colon);
        const std::string_view col = colon == std::string_view::npos ? std::string_view() : where.substr(colon + 1);
        if (fn.empty() || fn == "global code") out += std::format("  at line {}, column {}\n", line, col);
        else out += std::format("  at {} (line {}, column {})\n", fn, line, col);
    }
    return out;
}

}   // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    std::string input;
    {
        char buf[65536];
        while (true) {
            const ssize_t n = ::read(0, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            if (input.size() + static_cast<std::size_t>(n) > kMaxJobBytes) {
                std::fputs("The job is too large.\n", stderr);
                return 2;
            }
            input.append(buf, static_cast<std::size_t>(n));
        }
    }
    auto job = Json::parse(input);
    if (!job || !job->is_object() || !(*job)["code"].is_string()) {
        std::fputs("The job is not valid: it needs {\"code\": \"...\"}.\n", stderr);
        return 2;
    }
    // Defence in depth: the core kills the process group on its own timeout; a job that names its timeout also
    // ends itself (SIGALRM's default action) one second after it, even if the core's watchdog is late.
    if (const Json& t = (*job)["timeout"]; t.is_number()) {
        const double sec = std::clamp(t.double_or(0), 0.0, kMaxSelfTimeout);
        if (sec > 0) ::alarm(static_cast<unsigned>(std::ceil(sec)) + 1);
    }
    for (const auto& [name, text] : (*job)["files"].members()) {
        if (!plain_name(name) || !text.is_string()) {
            std::fputs(std::format("Invalid input file name: {}\n", name).c_str(), stderr);
            return 2;
        }
        if (auto st = write_text(name, text.str()); !st) {
            std::fputs((st.error().message + "\n").c_str(), stderr);
            return 2;
        }
    }

    Stream out{1}, err{2};
    astrala::helperkit::js::Engine engine([&](std::string_view s) { out.line(s); }, [&](std::string_view s) { err.line(s); });
    using Args = std::vector<Json>;
    engine.define("fs", "readText", [](const Args& a) -> Result<Json> {
        if (a.empty() || !a[0].is_string() || !plain_name(a[0].str())) return astrala::fail("invalid", "fs.readText: a plain file name in the job folder");
        auto r = read_small(a[0].str(), kMaxReadBytes);
        if (!r) return std::unexpected(r.error());
        return Json(std::move(*r));
    });
    engine.define("fs", "writeText", [](const Args& a) -> Result<Json> {
        if (a.size() < 2 || !a[0].is_string() || !plain_name(a[0].str()) || !a[1].is_string())
            return astrala::fail("invalid", "fs.writeText: a plain file name in the job folder and a string");
        if (a[1].str().size() > kMaxWriteBytes) return astrala::fail("limit", "fs.writeText: the text is larger than 20 MiB");
        if (auto st = write_text(a[0].str(), a[1].str()); !st) return std::unexpected(st.error());
        return Json();
    });
    engine.define("fs", "exists", [](const Args& a) -> Result<Json> {
        if (a.empty() || !a[0].is_string() || !plain_name(a[0].str())) return Json(false);
        struct stat st{};
        return Json(::lstat(a[0].str().c_str(), &st) == 0 && S_ISREG(st.st_mode));
    });
    // Lists the job folder only. Any argument other than none or "." is refused (it never silently lists the job
    // folder in place of the folder asked for), and a folder that cannot be opened is an error, not an empty list.
    engine.define("fs", "list", [](const Args& a) -> Result<Json> {
        if (!a.empty() && !(a.size() == 1 && (a[0].is_null() || (a[0].is_string() && a[0].str() == "."))))
            return astrala::fail("invalid", "fs.list: only the job folder can be listed (fs.list() with no argument)");
        Json names = Json::array();
        DIR* d = ::opendir(".");
        if (d == nullptr) return astrala::fail("io", std::format("fs.list: cannot open the job folder: {}", std::strerror(errno)));
        while (const dirent* e = ::readdir(d)) {
            const std::string_view n(e->d_name);
            if (n == "." || n == "..") continue;
            names.push_back(n);
            if (names.size() >= kMaxListed) break;
        }
        ::closedir(d);
        return names;
    });

    auto r = engine.eval((*job)["code"].str(), "code");
    if (!r.ok) {
        std::string text = r.error + "\n" + format_stack(r.stack);
        err.line(text.ends_with('\n') ? std::string_view(text).substr(0, text.size() - 1) : std::string_view(text));
        return 1;
    }
    // `undefined` and `null` show nothing (Python's REPL showed nothing for None; fs.writeText returns null).
    if (!r.undefined && !(r.json_ok && r.value.is_null())) {
        if (r.json_ok) write_table(r.value);
        out.line(r.display);
    }
    return 0;
}
