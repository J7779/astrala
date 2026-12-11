// Shared pieces of the two command-line programs `astrala` (tools/astrala_cli.py) and `astrala-mcp-stdio`
// (tools/astrala_mcp_stdio.py): the process environment as a value, file-descriptor output that reports a closed
// pipe, terminal-safe text, Python's str()/repr() of JSON values, the server-URL rules and the secret holder.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/json.hpp"
#include "astrala/netclient/client.hpp"

namespace astrala::clitools {

inline constexpr std::string_view kDefaultUrl = "http://127.0.0.1:8080";   // both programs' DEFAULT_URL

// The environment a program sees (main() copies environ; tests pass their own). Lookups by exact name.
class Env {
public:
    Env() = default;
    // Builds from "NAME=value" C strings (environ); entries without '=' are skipped.
    [[nodiscard]] static Env from_environ(const char* const* environ_entries);
    // Adds or replaces a variable.
    Env& set(std::string_view name, std::string_view value);
    // The value or nullopt when unset.
    [[nodiscard]] std::optional<std::string> get(std::string_view name) const;

private:
    std::vector<std::pair<std::string, std::string>> vars_;
};

// Where a program reads and writes. File descriptors are borrowed.
struct Io {
    int in = 0;
    int out = 1;
    int err = 2;
};

// Start-up of the shipped programs (added for Windows; on POSIX these are argv[1..], environ and nothing):
//   program_args         the arguments after the program name as UTF-8 (Windows: the UTF-16 command line split with
//                        CommandLineToArgvW; the C runtime's narrow argv uses the ANSI code page)
//   program_environment  the environment (Windows: the UTF-16 environment block, converted to UTF-8)
//   prepare_stdio        Windows: stdin/stdout/stderr in binary mode (no CRLF translation of protocol output)
[[nodiscard]] std::vector<std::string> program_args(int argc, char** argv);
[[nodiscard]] Env program_environment(const char* const* environ_entries);
void prepare_stdio() noexcept;

// TEST SEAM (tests only; the shipped main() functions leave it empty): a trust anchor and a loopback connect
// override for the TLS tests, handed to netclient as is. Certificate and host-name verification stay on.
struct Seams {
    netclient::TestSeam net;
    std::shared_ptr<netclient::Resolver> resolver;
};

// Writes all of `text` to fd (retrying short writes and EINTR). False when the reader is gone (EPIPE) or on any
// other write error; never raises SIGPIPE when the caller ignores it (main() does).
[[nodiscard]] bool write_fd(int fd, std::string_view text) noexcept;

// `text` with every C0/C1 control character and DEL replaced by '?' except '\n' and '\t', and invalid UTF-8
// repaired (U+FFFD), so text from a server cannot drive the terminal (escape sequences, carriage-return overwrites).
[[nodiscard]] std::string terminal_safe(std::string_view text);

// Python str(value) of a JSON value as json.loads would have produced it: str -> itself, None/True/False, ints,
// floats as repr(float), lists and dicts as Python's repr ('single-quoted' strings).
[[nodiscard]] std::string py_str(const Json& value);

// Python str.strip() for the whitespace an ASCII or UTF-8 text can carry (ASCII whitespace, \x1c-\x1f, U+0085,
// U+00A0 and the other Unicode White_Space characters).
[[nodiscard]] std::string_view py_strip(std::string_view text) noexcept;

// The first `n` code points of a UTF-8 text (Python s[:n]).
[[nodiscard]] std::string_view first_code_points(std::string_view text, std::size_t n) noexcept;

// urllib.parse.urlparse(url) as far as the programs use it: lower-case scheme, the host name (lower case, no
// brackets, no user info; empty when missing) and the network location as written.
struct UrlParts {
    std::string scheme, hostname, netloc;
};
[[nodiscard]] UrlParts parse_url(std::string_view url);

// astrala_cli.is_loopback: "localhost", "*.localhost", or an IP literal in 127.0.0.0/8, ::1 or ::ffff:127.x.
[[nodiscard]] bool is_loopback_host(std::string_view host);

// `url` with any user info (user:password@) removed, for messages.
[[nodiscard]] std::string url_for_message(std::string_view url);

// True when a credential can be sent in an HTTP header as is: 1..4096 bytes of printable ASCII without spaces.
[[nodiscard]] bool header_safe_secret(std::string_view secret) noexcept;

// A secret (API key) that is wiped (memset_s) when it is replaced or destroyed. Never printed by any function here.
class Secret {
public:
    Secret() = default;
    explicit Secret(std::string value) noexcept : value_(std::move(value)) {}
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    Secret(Secret&& other) noexcept : value_(std::move(other.value_)) { other.wipe(); }
    Secret& operator=(Secret&& other) noexcept;
    ~Secret() { wipe(); }
    [[nodiscard]] bool empty() const noexcept { return value_.empty(); }
    [[nodiscard]] const std::string& value() const noexcept { return value_; }
    // Overwrites the bytes, then empties the string.
    void wipe() noexcept;

private:
    std::string value_;
};

// Overwrites a string's bytes (memset_s), then clears it.
void wipe_string(std::string& s) noexcept;

}   // namespace astrala::clitools
