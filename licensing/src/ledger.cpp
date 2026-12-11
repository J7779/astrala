// Hash-chained, append-only issuance ledger (see ledger.hpp).
#include "ledger.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <format>

#include "astrala/license/codec.hpp"

namespace astrala::licensing {
namespace {

namespace cj = license::cjson;

class LockedFile {
public:
    explicit LockedFile(const std::string& path) noexcept
        : fd_(::open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600)) {
        if (fd_ >= 0 && ::flock(fd_, LOCK_EX) != 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }
    LockedFile(const LockedFile&) = delete;
    LockedFile& operator=(const LockedFile&) = delete;
    ~LockedFile() {
        if (fd_ >= 0) {
            (void)::flock(fd_, LOCK_UN);
            ::close(fd_);
        }
    }
    [[nodiscard]] int fd() const noexcept { return fd_; }

private:
    int fd_;
};

std::unexpected<Error> tamper(std::size_t line, std::string_view what) {
    return fail("tamper", std::format("ledger line {}: {}", line, what));
}

}   // namespace

Result<Ledger> ledger_parse(std::string_view text) {
    if (text.size() > kMaxLedgerBytes) return fail("limit", "ledger too large");
    Ledger out;
    std::size_t lineno = 0;
    while (!text.empty()) {
        ++lineno;
        const auto nl = text.find('\n');
        if (nl == std::string_view::npos) return tamper(lineno, "last line has no newline (truncated write?)");
        const std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl + 1);
        if (line.size() > kMaxLedgerLine) return tamper(lineno, "line too long");
        auto v = cj::parse_canonical(line, cj::Limits{3, kMaxLedgerLine});
        if (!v || v->kind != cj::Value::Kind::object) return tamper(lineno, "not a canonical JSON object");
        const cj::Value* seq = v->find("seq");
        const cj::Value* prev = v->find("prev");
        const cj::Value* event = v->find("event");
        if (seq == nullptr || seq->kind != cj::Value::Kind::integer ||
            seq->integer != static_cast<std::int64_t>(lineno)) {
            return tamper(lineno, "sequence number out of order");
        }
        if (prev == nullptr || prev->kind != cj::Value::Kind::string || prev->string != out.head) {
            return tamper(lineno, "hash chain broken (this or the previous line was changed)");
        }
        if (event == nullptr || event->kind != cj::Value::Kind::string) return tamper(lineno, "no event");
        out.head = license::sha256_hex(line);
        out.entries.push_back(std::move(*v));
    }
    return out;
}

Result<Ledger> ledger_read(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) return Ledger{};
    LockedFile f(path);
    if (f.fd() < 0) return fail("io", "cannot open the ledger");
    if (::fstat(f.fd(), &st) != 0 || !S_ISREG(st.st_mode)) return fail("io", "ledger is not a regular file");
    if (static_cast<std::uint64_t>(st.st_size) > kMaxLedgerBytes) return fail("limit", "ledger too large");
    std::string text(static_cast<std::size_t>(st.st_size), '\0');
    std::size_t done = 0;
    while (done < text.size()) {
        const ssize_t n = ::pread(f.fd(), text.data() + done, text.size() - done, static_cast<off_t>(done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<std::size_t>(n);
    }
    text.resize(done);
    return ledger_parse(text);
}

Result<std::string> ledger_append(const std::string& path, std::vector<cj::Member> fields, std::int64_t at,
                                  const std::string& by) {
    LockedFile f(path);
    if (f.fd() < 0) return fail("io", "cannot open the ledger");
    struct stat st {};
    if (::fstat(f.fd(), &st) != 0 || !S_ISREG(st.st_mode)) return fail("io", "ledger is not a regular file");
    if (static_cast<std::uint64_t>(st.st_size) > kMaxLedgerBytes) return fail("limit", "ledger too large");
    std::string text(static_cast<std::size_t>(st.st_size), '\0');
    std::size_t done = 0;
    while (done < text.size()) {
        const ssize_t n = ::pread(f.fd(), text.data() + done, text.size() - done, static_cast<off_t>(done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<std::size_t>(n);
    }
    text.resize(done);
    auto ledger = ledger_parse(text);
    if (!ledger) return std::unexpected(ledger.error());
    fields.push_back({"seq", cj::integer(static_cast<std::int64_t>(ledger->entries.size() + 1))});
    fields.push_back({"prev", cj::string(ledger->head)});
    fields.push_back({"at", cj::integer(at)});
    fields.push_back({"by", cj::string(by)});
    const std::string line = cj::dump_canonical(cj::object(std::move(fields)));
    if (line.size() > kMaxLedgerLine) return fail("limit", "ledger line too long");
    const std::string with_nl = line + "\n";
    std::size_t written = 0;
    while (written < with_nl.size()) {
        const ssize_t n = ::write(f.fd(), with_nl.data() + written, with_nl.size() - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail("io", "ledger write failed");
        written += static_cast<std::size_t>(n);
    }
    if (::fsync(f.fd()) != 0) return fail("io", "ledger fsync failed");
    return license::sha256_hex(line);
}

}   // namespace astrala::licensing
