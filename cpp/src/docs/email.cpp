// E-mail (.eml) to text, ported from astrala/extract.py _eml (CPython email.parser.BytesParser with policy.default):
// the Subject/From/To/Cc/Date lines, the first text/plain part (else the first text/html part as readable text),
// and the names of attachments. MIME handled here: unfolded headers, RFC 2047 encoded words (B and Q), parameters
// with quoted values, nested multiparts (depth-capped), base64 and quoted-printable transfer encodings, charsets
// through decode_charset.
#include <algorithm>
#include <format>
#include <optional>
#include <string>
#include <vector>

#include "astrala/docs/extract.hpp"
#include "astrala/docs/html_text.hpp"
#include "text_util.hpp"

namespace astrala::docs {

namespace {

constexpr std::size_t kMailMaxBytes = 25ull * 1024 * 1024;   // data[:25 * 1024 * 1024]
constexpr std::size_t kMailMaxDepth = 32;
constexpr std::size_t kMailMaxParts = 10'000;
constexpr std::size_t kMailHeaderChars = 500;
constexpr std::size_t kMailMaxAttachmentsListed = 50;

struct Header {
    std::string name;    // lower-case
    std::string value;   // raw, unfolded
};

struct Part {
    std::vector<Header> headers;
    std::string_view body;
};

std::string_view trim_ws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

// Splits headers from body at the first empty line; unfolds continuation lines.
Part split_part(std::string_view s) {
    Part p;
    std::size_t i = 0;
    while (i < s.size()) {
        std::size_t nl = s.find('\n', i);
        const std::size_t end = nl == std::string_view::npos ? s.size() : nl;
        std::string_view line = s.substr(i, end - i);
        if (line.ends_with('\r')) line.remove_suffix(1);
        const std::size_t next = nl == std::string_view::npos ? s.size() : nl + 1;
        if (line.empty()) {
            p.body = s.substr(next);
            return p;
        }
        if ((line.front() == ' ' || line.front() == '\t') && !p.headers.empty()) {
            p.headers.back().value += std::string(line);
        } else if (const std::size_t colon = line.find(':'); colon != std::string_view::npos && colon > 0) {
            p.headers.push_back({text::ascii_lower(trim_ws(line.substr(0, colon))), std::string(trim_ws(line.substr(colon + 1)))});
        } else {
            // Not a header line: CPython treats the rest as the body (a defect is recorded).
            p.body = s.substr(i);
            return p;
        }
        i = next;
    }
    p.body = s.substr(s.size());
    return p;
}

std::optional<std::string> get(const Part& p, std::string_view name) {
    for (const auto& h : p.headers)
        if (h.name == name) return h.value;
    return std::nullopt;
}

int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string base64_decode(std::string_view s) {
    std::string out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char c : s) {
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') break;
        if (v < 0) continue;   // whitespace and junk are skipped
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 0xFF));
        }
    }
    return out;
}

std::string qp_decode(std::string_view s, bool header) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (header && c == '_') {
            out.push_back(' ');
        } else if (c == '=' && i + 2 < s.size() && hexv(s[i + 1]) >= 0 && hexv(s[i + 2]) >= 0) {
            out.push_back(static_cast<char>(hexv(s[i + 1]) * 16 + hexv(s[i + 2])));
            i += 2;
        } else if (c == '=' && !header && i + 1 < s.size() && (s[i + 1] == '\n' || s[i + 1] == '\r')) {
            ++i;   // soft line break
            if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') ++i;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// RFC 2047 encoded words; whitespace between two encoded words is dropped.
std::string decode_header(std::string_view v) {
    std::string out;
    std::size_t i = 0;
    bool last_encoded = false;
    std::string pending_ws;
    while (i < v.size()) {
        if (v.substr(i).starts_with("=?")) {
            const std::size_t q1 = v.find('?', i + 2);
            const std::size_t q2 = q1 == std::string_view::npos ? q1 : v.find('?', q1 + 1);
            const std::size_t end = q2 == std::string_view::npos ? q2 : v.find("?=", q2 + 1);
            if (end != std::string_view::npos && q2 == q1 + 2) {
                std::string_view charset = v.substr(i + 2, q1 - i - 2);
                if (const auto star = charset.find('*'); star != std::string_view::npos) charset = charset.substr(0, star);
                const char enc = v[q1 + 1];
                const std::string_view payload = v.substr(q2 + 1, end - q2 - 1);
                std::string raw;
                if (enc == 'B' || enc == 'b') raw = base64_decode(payload);
                else if (enc == 'Q' || enc == 'q') raw = qp_decode(payload, true);
                if (!raw.empty() || enc == 'B' || enc == 'b' || enc == 'Q' || enc == 'q') {
                    if (!last_encoded) out += pending_ws;
                    pending_ws.clear();
                    out += decode_charset(as_bytes(raw), charset).value_or(text::utf8_replace(raw));
                    last_encoded = true;
                    i = end + 2;
                    continue;
                }
            }
        }
        const char c = v[i];
        if (c == ' ' || c == '\t') {
            pending_ws.push_back(c);
        } else {
            out += pending_ws;
            pending_ws.clear();
            out.push_back(c);
            last_encoded = false;
        }
        ++i;
    }
    out += pending_ws;
    return text::utf8_replace(out);
}

// Value and parameters of a structured header (Content-Type, Content-Disposition).
struct Structured {
    std::string value;   // lower-case
    std::vector<std::pair<std::string, std::string>> params;
    [[nodiscard]] std::optional<std::string> param(std::string_view n) const {
        for (const auto& [k, v] : params)
            if (k == n) return v;
        return std::nullopt;
    }
};

Structured parse_structured(std::string_view h) {
    Structured s;
    std::size_t semi = h.find(';');
    s.value = text::ascii_lower(trim_ws(h.substr(0, semi)));
    while (semi != std::string_view::npos) {
        std::size_t i = semi + 1;
        while (i < h.size() && (h[i] == ' ' || h[i] == '\t')) ++i;
        const std::size_t eq = h.find('=', i);
        if (eq == std::string_view::npos) break;
        const std::string key = text::ascii_lower(trim_ws(h.substr(i, eq - i)));
        std::size_t j = eq + 1;
        while (j < h.size() && (h[j] == ' ' || h[j] == '\t')) ++j;
        std::string val;
        if (j < h.size() && h[j] == '"') {
            ++j;
            while (j < h.size() && h[j] != '"') {
                if (h[j] == '\\' && j + 1 < h.size()) ++j;
                val.push_back(h[j++]);
            }
            semi = h.find(';', j);
        } else {
            semi = h.find(';', j);
            val = std::string(trim_ws(h.substr(j, semi == std::string_view::npos ? std::string_view::npos : semi - j)));
        }
        s.params.emplace_back(key, std::move(val));
    }
    return s;
}

struct Walk {
    std::optional<std::string> plain, html;
    std::vector<std::string> attachments;
    std::size_t parts = 0;
};

std::string decode_body(const Part& p, std::string_view charset) {
    const std::string cte = text::ascii_lower(trim_ws(get(p, "content-transfer-encoding").value_or("")));
    std::string raw;
    if (cte == "base64") raw = base64_decode(p.body);
    else if (cte == "quoted-printable") raw = qp_decode(p.body, false);
    else raw = std::string(p.body);
    return decode_charset(as_bytes(raw), charset.empty() ? "us-ascii" : charset).value_or(text::utf8_replace(raw));
}

void walk(std::string_view data, std::size_t depth, Walk& w) {
    if (depth > kMailMaxDepth || ++w.parts > kMailMaxParts) return;
    const Part p = split_part(data);
    const Structured ct = parse_structured(get(p, "content-type").value_or("text/plain"));
    const std::string ctype = ct.value.find('/') == std::string::npos ? std::string("text/plain") : ct.value;
    if (ctype.starts_with("multipart/")) {
        const auto boundary = ct.param("boundary");
        if (!boundary || boundary->empty()) return;
        const std::string delim = "--" + *boundary;
        // Parts lie between lines starting with the delimiter; the line break before a delimiter belongs to it.
        std::size_t pos = 0;
        std::optional<std::size_t> part_start;
        while (pos <= p.body.size()) {
            const std::size_t nl = p.body.find('\n', pos);
            std::string_view line = p.body.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
            if (line.ends_with('\r')) line.remove_suffix(1);
            if (line.starts_with(delim)) {
                if (part_start) {
                    std::size_t end = pos;
                    if (end > *part_start && p.body[end - 1] == '\n') --end;
                    if (end > *part_start && p.body[end - 1] == '\r') --end;
                    walk(p.body.substr(*part_start, end - *part_start), depth + 1, w);
                }
                if (line.substr(delim.size()).starts_with("--")) return;
                part_start = nl == std::string_view::npos ? p.body.size() : nl + 1;
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 1;
        }
        if (part_start) walk(p.body.substr(*part_start), depth + 1, w);
        return;
    }
    const auto disp = get(p, "content-disposition");
    if (disp && parse_structured(*disp).value == "attachment") {
        const Structured d = parse_structured(*disp);
        std::string name = d.param("filename").value_or(ct.param("name").value_or(""));
        w.attachments.push_back(name.empty() ? std::string("attachment") : decode_header(name));
        return;
    }
    if (!ctype.starts_with("text/")) return;
    std::string content = decode_body(p, ct.param("charset").value_or(""));
    if (ctype == "text/plain" && !w.plain) w.plain = std::move(content);
    else if (ctype == "text/html" && !w.html) w.html = std::move(content);
}

}   // namespace

Result<MailText> email_text(std::span<const std::byte> data) {
    MailText m;
    std::string& title = m.title;
    std::string& date = m.date;
    const std::string_view raw(reinterpret_cast<const char*>(data.data()), std::min(data.size(), kMailMaxBytes));
    const Part top = split_part(raw);
    std::vector<std::string> head;
    for (const char* h : {"Subject", "From", "To", "Cc", "Date"}) {
        const auto v = get(top, text::ascii_lower(h));
        if (!v) continue;
        const std::string d = decode_header(*v);
        if (d.empty()) continue;
        head.push_back(std::format("{}: {}", h, d.substr(0, text::prefix_bytes(d, kMailHeaderChars))));
    }
    if (const auto s = get(top, "subject")) {
        const std::string d = decode_header(*s);
        title = d.substr(0, text::prefix_bytes(d, 300));
    }
    if (const auto s = get(top, "date")) {
        const std::string d = decode_header(*s);
        date = d.substr(0, text::prefix_bytes(d, 64));
    }
    Walk w;
    walk(raw, 0, w);
    std::string body;
    if (w.plain) {
        body = *w.plain;
    } else if (w.html) {
        auto r = readable_html(*w.html);
        if (r) body = std::move(r->text);
    }
    std::string out;
    for (std::size_t i = 0; i < head.size(); ++i) out += (i ? "\n" : "") + head[i];
    out += "\n\n" + std::string(text::py_strip(body));
    if (!w.attachments.empty()) {
        out += "\n\nAttachments: ";
        for (std::size_t i = 0; i < w.attachments.size() && i < kMailMaxAttachmentsListed; ++i)
            out += (i ? ", " : "") + w.attachments[i];
    }
    m.text = std::move(out);
    return m;
}

}   // namespace astrala::docs
