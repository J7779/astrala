// Request head, path, query and chunked-body parsing. Python reference: what uvicorn (h11) and Starlette accept,
// tightened per RFC 9112 (smuggling: CL+TE, duplicate CL, obs-fold, bare LF are refused); query parsing matches
// urllib.parse.parse_qsl(keep_blank_values=True) as Starlette uses it; path normal form matches the dot-segment and
// '//' handling server.py's guard applies (os.path.normpath) and refuses anything that would leave the root.
#include "astrala/http/parser.hpp"

#include <array>
#include <charconv>
#include <chrono>
#include <ctime>
#include <format>

namespace astrala::http {

namespace {

constexpr std::string_view kCrlf = "\r\n";

constexpr int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

constexpr bool is_ctl(unsigned char c) noexcept { return c < 0x20 || c == 0x7f; }

std::string_view trim_ows(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

bool all_digits(std::string_view s) noexcept {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

bool valid_host(std::string_view h) noexcept {
    constexpr std::string_view extra = "-._~:[]!$&'()*+,;=%";
    for (char c : h) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        extra.find(c) != std::string_view::npos;
        if (!ok) return false;
    }
    return true;
}

// Splits off one CRLF-terminated line from `rest`. Bare LF and bare CR are errors.
Result<std::string_view> next_line(std::string_view& rest, std::size_t max_line, int too_long_status) {
    const auto lf = rest.find('\n');
    if (lf == std::string_view::npos) return fail("parse", "Incomplete request head.", 400);
    if (lf == 0 || rest[lf - 1] != '\r') return fail("parse", "Bare LF in request head.", 400);
    const auto line = rest.substr(0, lf - 1);
    if (line.size() > max_line) {
        return fail("limit", too_long_status == 414 ? "Request line too long." : "Header line too long.",
                    too_long_status);
    }
    if (line.find('\r') != std::string_view::npos) return fail("parse", "Bare CR in request head.", 400);
    rest.remove_prefix(lf + 1);
    return line;
}

Result<std::uint64_t> parse_content_length(std::string_view v) {
    if (!all_digits(v) || v.size() > 19) return fail("parse", "Invalid Content-Length.", 400);
    std::uint64_t n = 0;
    const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
    if (ec != std::errc() || ptr != v.data() + v.size()) return fail("parse", "Invalid Content-Length.", 400);
    return n;
}

void append_utf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// Length of the valid UTF-8 sequence at s[i], or 0 if invalid.
std::size_t utf8_seq(std::string_view s, std::size_t i) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) return 1;
    std::size_t len = 0;
    char32_t cp = 0;
    char32_t min = 0;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        len = 2; cp = b0 & 0x1Fu; min = 0x80;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        len = 3; cp = b0 & 0x0Fu; min = 0x800;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        len = 4; cp = b0 & 0x07u; min = 0x10000;
    } else {
        return 0;
    }
    if (s.size() - i < len) return 0;
    for (std::size_t k = 1; k < len; ++k) {
        const auto b = static_cast<unsigned char>(s[i + k]);
        if ((b & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (b & 0x3Fu);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    return len;
}

// Lenient percent-decoding (Python's unquote): invalid escapes stay as they are.
std::string unquote_lenient(std::string_view s, bool plus_as_space) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '%' && s.size() - i >= 3 && hex_value(s[i + 1]) >= 0 && hex_value(s[i + 2]) >= 0) {
            out.push_back(static_cast<char>(hex_value(s[i + 1]) * 16 + hex_value(s[i + 2])));
            i += 2;
        } else if (c == '+' && plus_as_space) {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

}   // namespace

bool is_valid_utf8(std::string_view s) noexcept {
    for (std::size_t i = 0; i < s.size();) {
        const auto n = utf8_seq(s, i);
        if (n == 0) return false;
        i += n;
    }
    return true;
}

std::string utf8_replace_invalid(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const auto n = utf8_seq(s, i);
        if (n == 0) {
            append_utf8(out, 0xFFFD);
            ++i;
        } else {
            out.append(s.substr(i, n));
            i += n;
        }
    }
    return out;
}

Result<RequestHead> parse_request_head(std::string_view head, const Limits& limits) {
    if (head.size() > limits.max_header_bytes) return fail("limit", "Request head too large.", 431);
    std::string_view rest = head;
    for (std::size_t i = 0; i < kMaxLeadingEmptyLines && rest.starts_with(kCrlf); ++i) rest.remove_prefix(2);

    RequestHead out;
    auto line = next_line(rest, limits.max_line_bytes, 414);
    if (!line) return std::unexpected(line.error());
    {
        const std::string_view rl = *line;
        const auto sp1 = rl.find(' ');
        const auto sp2 = sp1 == std::string_view::npos ? sp1 : rl.find(' ', sp1 + 1);
        if (sp1 == std::string_view::npos || sp2 == std::string_view::npos ||
            rl.find(' ', sp2 + 1) != std::string_view::npos) {
            return fail("parse", "Malformed request line.", 400);
        }
        const auto method = rl.substr(0, sp1);
        const auto target = rl.substr(sp1 + 1, sp2 - sp1 - 1);
        const auto version = rl.substr(sp2 + 1);
        if (!is_token(method) || method.size() > kMaxMethodBytes) return fail("parse", "Invalid method.", 400);
        if (target.empty()) return fail("parse", "Empty request target.", 400);
        for (char ch : target) {
            const auto c = static_cast<unsigned char>(ch);
            if (c <= 0x20 || c >= 0x7f || c == '#') return fail("parse", "Invalid character in request target.", 400);
        }
        if (version == "HTTP/1.1") {
            out.minor_version = 1;
        } else if (version == "HTTP/1.0") {
            out.minor_version = 0;
        } else if (version.size() == 8 && version.starts_with("HTTP/") && version[5] >= '0' && version[5] <= '9' &&
                   version[6] == '.' && version[7] >= '0' && version[7] <= '9') {
            return fail("version", "HTTP version not supported.", 505);
        } else {
            return fail("parse", "Malformed HTTP version.", 400);
        }
        out.method = std::string(method);
        out.target = std::string(target);
        if (target == "*") {
            if (method != "OPTIONS") return fail("parse", "Asterisk target is only valid for OPTIONS.", 400);
            out.asterisk = true;
            out.raw_path = "*";
        } else if (target.front() != '/') {
            return fail("parse", "Only origin-form request targets are accepted.", 400);
        } else {
            const auto q = target.find('?');
            out.raw_path = std::string(target.substr(0, q));
            if (q != std::string_view::npos) out.raw_query = std::string(target.substr(q + 1));
        }
    }

    for (;;) {
        auto field = next_line(rest, limits.max_line_bytes, 431);
        if (!field) return std::unexpected(field.error());
        const std::string_view f = *field;
        if (f.empty()) break;
        if (f.front() == ' ' || f.front() == '\t') return fail("parse", "Obsolete line folding is not accepted.", 400);
        const auto colon = f.find(':');
        if (colon == std::string_view::npos) return fail("parse", "Header line without colon.", 400);
        const auto name = f.substr(0, colon);
        if (!is_token(name)) return fail("parse", "Invalid header name.", 400);
        const auto value = trim_ows(f.substr(colon + 1));
        if (!is_field_value(value)) return fail("parse", "Invalid character in header value.", 400);
        if (out.headers.size() >= limits.max_header_count) return fail("limit", "Too many header fields.", 431);
        out.headers.add(std::string(name), std::string(value));
    }
    if (!rest.empty()) return fail("parse", "Data after the request head.", 400);

    // Host
    const auto hosts = out.headers.count("host");
    if (out.minor_version == 1 && hosts != 1) return fail("parse", "Exactly one Host header is required.", 400);
    if (hosts > 1) return fail("parse", "Exactly one Host header is required.", 400);
    if (hosts == 1 && !valid_host(*out.headers.get("host"))) return fail("parse", "Invalid Host header.", 400);

    // Framing (request smuggling: anything ambiguous is refused).
    const auto cls = out.headers.count("content-length");
    const auto tes = out.headers.count("transfer-encoding");
    if (cls > 1) return fail("parse", "Duplicate Content-Length.", 400);
    if (tes > 1) return fail("parse", "Duplicate Transfer-Encoding.", 400);
    if (cls == 1 && tes == 1) return fail("parse", "Content-Length with Transfer-Encoding.", 400);
    if (tes == 1) {
        if (out.minor_version == 0) return fail("parse", "Transfer-Encoding in an HTTP/1.0 request.", 400);
        if (!iequals(*out.headers.get("transfer-encoding"), "chunked")) {
            return fail("unsupported", "Unsupported transfer coding.", 501);
        }
        out.framing = BodyFraming::chunked;
    } else if (cls == 1) {
        auto n = parse_content_length(*out.headers.get("content-length"));
        if (!n) return std::unexpected(n.error());
        out.content_length = *n;
        out.framing = *n == 0 ? BodyFraming::none : BodyFraming::length;
    }

    // Connection
    if (out.minor_version == 1) {
        out.keep_alive = !out.headers.has_token("connection", "close");
    } else {
        out.keep_alive = out.headers.has_token("connection", "keep-alive") &&
                         !out.headers.has_token("connection", "close");
    }

    // Expect
    if (const auto e = out.headers.get("expect")) {
        if (!iequals(*e, "100-continue")) return fail("expect", "Expectation not supported.", 417);
        out.expect_continue = out.minor_version == 1;
    }
    return out;
}

Result<std::string> percent_decode(std::string_view s, bool plus_as_space) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '%') {
            if (s.size() - i < 3) return fail("parse", "Invalid percent-escape.", 400);
            const int hi = hex_value(s[i + 1]);
            const int lo = hex_value(s[i + 2]);
            if (hi < 0 || lo < 0) return fail("parse", "Invalid percent-escape.", 400);
            out.push_back(static_cast<char>(hi * 16 + lo));
            i += 2;
        } else if (c == '+' && plus_as_space) {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

namespace {

// flagged == nullptr: refuse encoded separators (normalize_path). Otherwise keep them encoded ("%2F" / "%5C") inside
// their segment and set *flagged.
Result<std::string> normalize_impl(std::string_view raw, bool* flagged) {
    if (raw.empty() || raw.front() != '/') return fail("parse", "Path must start with '/'.", 400);
    std::vector<std::string> segments;
    bool trailing = false;
    std::string_view rest = raw.substr(1);
    for (;;) {
        const auto slash = rest.find('/');
        const auto seg_raw = rest.substr(0, slash);
        const bool last = slash == std::string_view::npos;
        auto seg = percent_decode(seg_raw, false);
        if (!seg) return std::unexpected(seg.error());
        bool has_separator = false;
        for (char ch : *seg) {
            const auto c = static_cast<unsigned char>(ch);
            if (c == '/' || c == '\\') {
                if (flagged == nullptr) return fail("parse", "Encoded path separator.", 400);
                has_separator = true;
            }
            // NUL is refused in both forms. Other control characters are refused by normalize_path; the server's form
            // (flagged) keeps them, as Starlette did: no route segment matches them except a {parameter}, whose handler
            // treats it as an unknown name (404), and every log writer escapes them.
            if (c == 0) return fail("parse", "NUL in path.", 400);
            if (is_ctl(c) && flagged == nullptr) return fail("parse", "Control character in path.", 400);
        }
        if (has_separator) {
            *flagged = true;
            std::string kept;
            for (char ch : *seg) {
                if (ch == '/') kept += "%2F";
                else if (ch == '\\') kept += "%5C";
                else kept.push_back(ch);
            }
            *seg = std::move(kept);
        }
        if (!is_valid_utf8(*seg)) return fail("parse", "Invalid UTF-8 in path.", 400);
        if (seg->empty() || *seg == ".") {
            trailing = last;
        } else if (*seg == "..") {
            if (segments.empty()) return fail("parse", "Path leaves the root.", 400);
            segments.pop_back();
            trailing = last;
        } else {
            if (segments.size() >= kMaxPathSegments) return fail("limit", "Too many path segments.", 414);
            segments.push_back(std::move(*seg));
            trailing = false;
        }
        if (last) break;
        rest.remove_prefix(slash + 1);
    }
    std::string out;
    for (const auto& s : segments) {
        out.push_back('/');
        out += s;
    }
    if (out.empty() || trailing) out.push_back('/');
    return out;
}

}   // namespace

Result<std::string> normalize_path(std::string_view raw) { return normalize_impl(raw, nullptr); }

Result<NormalizedPath> normalize_path_flagged(std::string_view raw) {
    NormalizedPath out;
    auto p = normalize_impl(raw, &out.encoded_separator);
    if (!p) return std::unexpected(p.error());
    out.path = std::move(*p);
    return out;
}

Result<Params> parse_query(std::string_view query, std::size_t max_params) {
    Params out;
    while (!query.empty()) {
        const auto amp = query.find('&');
        const auto piece = query.substr(0, amp);
        if (!piece.empty()) {
            if (out.size() >= max_params) return fail("limit", "Too many query parameters.", 400);
            const auto eq = piece.find('=');
            auto name = utf8_replace_invalid(unquote_lenient(piece.substr(0, eq), true));
            auto value = eq == std::string_view::npos ? std::string()
                                                     : utf8_replace_invalid(unquote_lenient(piece.substr(eq + 1), true));
            if (name.find('\0') != std::string::npos || value.find('\0') != std::string::npos) {
                return fail("parse", "NUL in query string.", 400);
            }
            out.emplace_back(std::move(name), std::move(value));
        }
        if (amp == std::string_view::npos) break;
        query.remove_prefix(amp + 1);
    }
    return out;
}

// ---------------------------------------------------------------- chunked

ChunkedDecoder::ChunkedDecoder(std::uint64_t limit, const Limits& limits) noexcept : limit_(limit), limits_(limits) {}

Status ChunkedDecoder::end_size_line() {
    // line_ holds the line without LF; it must end with CR.
    if (line_.empty() || line_.back() != '\r') return fail("parse", "Bare LF in chunk size line.", 400);
    line_.pop_back();
    std::string_view l = line_;
    if (l.find('\r') != std::string_view::npos) return fail("parse", "Bare CR in chunk size line.", 400);
    const auto semi = l.find(';');
    const auto size = l.substr(0, semi);
    if (size.empty() || size.size() > 16) return fail("parse", "Invalid chunk size.", 400);
    std::uint64_t n = 0;
    for (char c : size) {
        const int v = hex_value(c);
        if (v < 0) return fail("parse", "Invalid chunk size.", 400);
        if (n > (UINT64_MAX >> 4)) return fail("parse", "Chunk size overflow.", 400);
        n = (n << 4) | static_cast<std::uint64_t>(v);
    }
    if (semi != std::string_view::npos) {
        // chunk-ext = *( ";" token [ "=" ( token / quoted-string ) ] ), no whitespace accepted.
        std::string_view ext = l.substr(semi);
        while (!ext.empty()) {
            if (ext.front() != ';') return fail("parse", "Invalid chunk extension.", 400);
            ext.remove_prefix(1);
            std::size_t k = 0;
            while (k < ext.size() && ext[k] != '=' && ext[k] != ';') ++k;
            if (!is_token(ext.substr(0, k))) return fail("parse", "Invalid chunk extension.", 400);
            ext.remove_prefix(k);
            if (!ext.empty() && ext.front() == '=') {
                ext.remove_prefix(1);
                if (!ext.empty() && ext.front() == '"') {
                    std::size_t j = 1;
                    bool closed = false;
                    while (j < ext.size()) {
                        const auto c = static_cast<unsigned char>(ext[j]);
                        if (c == '\\') {
                            if (j + 1 >= ext.size() || is_ctl(static_cast<unsigned char>(ext[j + 1])) ) {
                                return fail("parse", "Invalid chunk extension.", 400);
                            }
                            j += 2;
                            continue;
                        }
                        if (c == '"') { closed = true; ++j; break; }
                        if (is_ctl(c) && c != '\t') return fail("parse", "Invalid chunk extension.", 400);
                        ++j;
                    }
                    if (!closed) return fail("parse", "Invalid chunk extension.", 400);
                    ext.remove_prefix(j);
                } else {
                    std::size_t j = 0;
                    while (j < ext.size() && ext[j] != ';') ++j;
                    if (!is_token(ext.substr(0, j))) return fail("parse", "Invalid chunk extension.", 400);
                    ext.remove_prefix(j);
                }
            }
        }
    }
    line_.clear();
    if (n == 0) {
        state_ = State::trailer_line;
        return {};
    }
    if (n > limit_ - total_) return fail("limit", "Request body too large.", 413);
    remaining_ = n;
    state_ = State::data;
    return {};
}

Status ChunkedDecoder::end_trailer_line(bool& finished) {
    if (line_.empty() || line_.back() != '\r') return fail("parse", "Bare LF in trailer.", 400);
    line_.pop_back();
    std::string_view l = line_;
    finished = false;
    if (l.empty()) {
        finished = true;
        return {};
    }
    if (l.find('\r') != std::string_view::npos) return fail("parse", "Bare CR in trailer.", 400);
    if (l.front() == ' ' || l.front() == '\t') return fail("parse", "Obsolete line folding in trailer.", 400);
    const auto colon = l.find(':');
    if (colon == std::string_view::npos || !is_token(l.substr(0, colon)) ||
        !is_field_value(trim_ows(l.substr(colon + 1)))) {
        return fail("parse", "Invalid trailer field.", 400);
    }
    if (++trailer_count_ > limits_.max_header_count) return fail("limit", "Too many trailer fields.", 431);
    line_.clear();
    return {};
}

Result<ChunkedDecoder::Progress> ChunkedDecoder::decode(std::string_view in, std::string& out, std::size_t out_max) {
    Progress p;
    std::size_t produced = 0;
    std::size_t i = 0;
    while (i < in.size() && state_ != State::done) {
        switch (state_) {
            case State::size_line:
            case State::trailer_line: {
                const auto lf = in.find('\n', i);
                const auto end = lf == std::string_view::npos ? in.size() : lf;
                const auto piece = in.substr(i, end - i);
                const bool trailer = state_ == State::trailer_line;
                const std::size_t cap = limits_.max_line_bytes + 1;   // + CR
                if (piece.size() > cap - std::min(cap, line_.size())) {
                    return fail("limit", trailer ? "Trailer line too long." : "Chunk size line too long.",
                                trailer ? 431 : 400);
                }
                if (trailer) {
                    trailer_bytes_ += piece.size() + 1;
                    if (trailer_bytes_ > kMaxTrailerBytes) return fail("limit", "Trailers too large.", 431);
                }
                line_.append(piece);
                i = end;
                if (lf == std::string_view::npos) break;
                ++i;   // the LF
                if (!trailer) {
                    if (auto st = end_size_line(); !st) return std::unexpected(st.error());
                } else {
                    bool finished = false;
                    if (auto st = end_trailer_line(finished); !st) return std::unexpected(st.error());
                    if (finished) state_ = State::done;
                }
                break;
            }
            case State::data: {
                if (produced >= out_max) {
                    p.consumed = i;
                    return p;
                }
                const std::uint64_t avail = in.size() - i;
                const std::uint64_t want = std::min<std::uint64_t>(remaining_, std::min<std::uint64_t>(avail, out_max - produced));
                const auto n = static_cast<std::size_t>(want);
                out.append(in.substr(i, n));
                i += n;
                produced += n;
                remaining_ -= n;
                total_ += n;
                if (remaining_ == 0) state_ = State::data_cr;
                break;
            }
            case State::data_cr:
                if (in[i] != '\r') return fail("parse", "Missing CRLF after chunk data.", 400);
                ++i;
                state_ = State::data_lf;
                break;
            case State::data_lf:
                if (in[i] != '\n') return fail("parse", "Missing CRLF after chunk data.", 400);
                ++i;
                state_ = State::size_line;
                break;
            case State::done:
                break;
        }
    }
    p.consumed = i;
    p.done = state_ == State::done;
    return p;
}

// ---------------------------------------------------------------- dates, JSON strings

namespace {
constexpr std::array<std::string_view, 7> kDays{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
constexpr std::array<std::string_view, 12> kMonths{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
}   // namespace

std::string http_date(std::int64_t unix_seconds) {
    const std::time_t t = static_cast<std::time_t>(unix_seconds);
    std::tm tm{};
#if ASTRALA_WINDOWS
    if (::gmtime_s(&tm, &t) != 0) return "Thu, 01 Jan 1970 00:00:00 GMT";
#else
    if (gmtime_r(&t, &tm) == nullptr) return "Thu, 01 Jan 1970 00:00:00 GMT";
#endif
    return std::format("{}, {:02} {} {:04} {:02}:{:02}:{:02} GMT", kDays.at(static_cast<std::size_t>(tm.tm_wday % 7)),
                       tm.tm_mday, kMonths.at(static_cast<std::size_t>(tm.tm_mon % 12)), tm.tm_year + 1900,
                       tm.tm_hour, tm.tm_min, tm.tm_sec);
}

std::string http_date_now() {
    const auto now = std::chrono::system_clock::now();
    return http_date(std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());
}

Result<std::int64_t> parse_http_date(std::string_view s) {
    // "Sun, 06 Nov 1994 08:49:37 GMT"
    if (s.size() != 29 || s.substr(3, 2) != ", " || s[7] != ' ' || s[11] != ' ' || s[16] != ' ' || s[19] != ':' ||
        s[22] != ':' || s.substr(25) != " GMT") {
        return fail("parse", "Invalid HTTP date.", 400);
    }
    auto num = [&](std::size_t pos, std::size_t len) -> int {
        int v = 0;
        for (std::size_t k = 0; k < len; ++k) {
            const char c = s[pos + k];
            if (c < '0' || c > '9') return -1;
            v = v * 10 + (c - '0');
        }
        return v;
    };
    int month = -1;
    for (std::size_t m = 0; m < kMonths.size(); ++m) {
        if (s.substr(8, 3) == kMonths[m]) month = static_cast<int>(m);
    }
    const int day = num(5, 2), year = num(12, 4), hh = num(17, 2), mm = num(20, 2), ss = num(23, 2);
    if (month < 0 || day < 1 || day > 31 || year < 1970 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) {
        return fail("parse", "Invalid HTTP date.", 400);
    }
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month;
    tm.tm_mday = day;
    tm.tm_hour = hh;
    tm.tm_min = mm;
    tm.tm_sec = ss;
#if ASTRALA_WINDOWS
    const std::time_t t = ::_mkgmtime(&tm);
#else
    const std::time_t t = timegm(&tm);
#endif
    if (t == static_cast<std::time_t>(-1)) return fail("parse", "Invalid HTTP date.", 400);
    return static_cast<std::int64_t>(t);
}

std::string json_quote(std::string_view raw) {
    const std::string s = utf8_replace_invalid(raw);
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                } else {
                    out.push_back(ch);
                }
        }
    }
    out.push_back('"');
    return out;
}

}   // namespace astrala::http
