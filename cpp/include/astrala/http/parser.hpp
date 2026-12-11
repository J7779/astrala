// Strict HTTP/1.1 request parsing (RFC 9110 / RFC 9112). These functions see hostile bytes: every one returns a value
// or an Error whose `status` is the HTTP status to answer with (400, 413, 414, 417, 431, 501, 505).
//
// The normal form of a path (what the router and every handler see, Request::path()):
//   * the target is origin-form ("/..."); absolute-form ("http://h/p") is refused (400), "*" only for OPTIONS;
//   * the path is split on '/', each segment percent-decoded on its own (invalid escapes: 400);
//   * a decoded segment containing '/', '\' (that is %2F, %5C or a literal backslash), NUL or any other control
//     character (normalize_path; the server's normalize_path_flagged keeps controls other than NUL), or invalid
//     UTF-8, is refused (400): an encoded separator never becomes a separator;
//   * empty segments ("//") and "." segments are dropped; ".." (also "%2e%2e") removes the previous segment, and a
//     ".." that would climb above the root is refused (400), so a path never reaches a handler as a different path
//     outside the root;
//   * a trailing slash is kept ("/a/b/" stays "/a/b/"; "/a/." becomes "/a/"); the root is "/".
// The raw target and raw path stay available (Request::raw_target / raw_path) for policies that check both.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/http/headers.hpp"
#include "astrala/http/limits.hpp"

namespace astrala::http {

enum class BodyFraming { none, length, chunked };

struct RequestHead {
    std::string method;          // token, case-sensitive ("GET")
    std::string target;          // raw request-target as sent
    std::string raw_path;        // target before '?'
    std::string raw_query;       // target after '?' (without it); empty if none
    int minor_version = 1;       // HTTP/1.<minor>, 0 or 1
    Headers headers;
    BodyFraming framing = BodyFraming::none;
    std::uint64_t content_length = 0;   // valid when framing == length
    bool keep_alive = true;             // what the client asked for (1.1 default on, 1.0 default off)
    bool expect_continue = false;
    bool asterisk = false;              // "OPTIONS * HTTP/1.1"
};

// Parses a request head: request line, header fields, the final empty line. `head` must end with "\r\n\r\n";
// up to kMaxLeadingEmptyLines CRLFs before the request line are skipped. Framing rules: Content-Length must be one
// field of digits only; Transfer-Encoding must be exactly "chunked" and not combined with Content-Length; HTTP/1.1
// needs exactly one Host. Bare LF, bare CR, obs-fold and whitespace before ':' are refused.
[[nodiscard]] Result<RequestHead> parse_request_head(std::string_view head, const Limits& limits = {});

// The path normal form described above; raw_path must start with '/'. Refuses encoded separators (400).
[[nodiscard]] Result<std::string> normalize_path(std::string_view raw_path);

// What the server uses since 2026-12-09: like normalize_path, but a segment whose decoded bytes contain '/' or '\'
// (from %2F, %5C or a literal backslash) is not refused: those bytes stay encoded as "%2F" / "%5C" inside the
// segment (so the decoded path never gains a separator from an encoding, and "..%2F" is not a dot segment) and
// `encoded_separator` is set. A flagged request never matches a route and is never served by StaticFiles.
// Control characters other than NUL are kept decoded (Starlette kept them; such a path matches no fixed route, a
// {parameter} handler sees an unknown name, and the logs escape them: security/test_auth AUTH-3 wants 404 and one
// escaped "single sign-on failed" line). Everything else normalize_path refuses is still refused (NUL, bad escapes,
// invalid UTF-8, leaving root).
struct NormalizedPath {
    std::string path;
    bool encoded_separator = false;
};
[[nodiscard]] Result<NormalizedPath> normalize_path_flagged(std::string_view raw_path);

// Percent-decodes strictly: '%' must be followed by two hex digits. `plus_as_space` for form encoding.
[[nodiscard]] Result<std::string> percent_decode(std::string_view s, bool plus_as_space = false);

using Params = std::vector<std::pair<std::string, std::string>>;

// Parses "a=1&b=&c" like Python's parse_qsl(keep_blank_values=True): '+' is a space, invalid escapes are kept
// literally, invalid UTF-8 becomes U+FFFD. Refused (400): more than `max_params` pairs, a NUL in a name or value.
[[nodiscard]] Result<Params> parse_query(std::string_view query, std::size_t max_params = kMaxQueryParams);

// Replaces invalid UTF-8 sequences by U+FFFD (as Python's errors="replace").
[[nodiscard]] std::string utf8_replace_invalid(std::string_view s);
// True if `s` is valid UTF-8 (no overlongs, no surrogates, at most U+10FFFF).
[[nodiscard]] bool is_valid_utf8(std::string_view s) noexcept;

// Incremental decoder of a chunked request body (RFC 9112 7.1). Chunk extensions are validated and ignored;
// trailers are validated, limited and ignored. Refused: a non-hex or whitespace-padded size, a size line over
// kMaxLineBytes, a chunk larger than the remaining body limit (413), bare LF, missing CRLF after data.
class ChunkedDecoder {
public:
    struct Progress {
        std::size_t consumed = 0;   // bytes of `in` used
        bool done = false;          // last chunk and trailers seen; the message ends after `consumed`
    };
    // `limit` is the largest decoded body accepted (413 beyond it).
    explicit ChunkedDecoder(std::uint64_t limit, const Limits& limits = {}) noexcept;
    // Decodes from `in`, appending at most `out_max` decoded bytes to `out`.
    [[nodiscard]] Result<Progress> decode(std::string_view in, std::string& out, std::size_t out_max);
    [[nodiscard]] bool done() const noexcept { return state_ == State::done; }
    [[nodiscard]] std::uint64_t decoded() const noexcept { return total_; }

private:
    enum class State { size_line, data, data_cr, data_lf, trailer_line, done };
    State state_ = State::size_line;
    std::string line_;               // current size line or trailer line (bounded)
    std::uint64_t remaining_ = 0;    // bytes left in the current chunk
    std::uint64_t total_ = 0;
    std::uint64_t limit_;
    std::size_t trailer_bytes_ = 0;
    std::size_t trailer_count_ = 0;
    Limits limits_;
    [[nodiscard]] Status end_size_line();
    [[nodiscard]] Status end_trailer_line(bool& finished);
};

// IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT") of a Unix time in seconds.
[[nodiscard]] std::string http_date(std::int64_t unix_seconds);
// The current time as IMF-fixdate.
[[nodiscard]] std::string http_date_now();
// Parses an IMF-fixdate; other formats (obsolete RFC 850 / asctime) are not accepted.
[[nodiscard]] Result<std::int64_t> parse_http_date(std::string_view s);

// Writes `s` as a JSON string literal (with quotes), escaping per RFC 8259; invalid UTF-8 becomes U+FFFD.
[[nodiscard]] std::string json_quote(std::string_view s);

}   // namespace astrala::http
