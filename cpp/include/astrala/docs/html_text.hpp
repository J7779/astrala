// Text out of HTML pages, as the Python reference produces it:
//   readable_html    astrala/extract.py readable_html (knowledge bases, crawler, EPUB chapters, HTML e-mail)
//   fetch_html_text  astrala/tools.py _TextExtractor + the whitespace clean-up of web_fetch and
//                    astrala/knowledge.py extract_text (links kept inline as " (http...)")
// and the charset choice of astrala/crawler.py _charset / astrala/tools.py _decode_body.
// Parsing goes through parse_html (libxml2, locked down); see xml.hpp.
#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/docs/xml.hpp"

namespace astrala::docs {

inline constexpr std::size_t kHtmlMaxLinks = 2000;          // Readable.links
inline constexpr std::size_t kHtmlMaxEmitBytes = 20'000'000; // Readable._emit stops adding text after this
inline constexpr std::size_t kHtmlMaxTitleChars = 300;
inline constexpr std::size_t kHtmlMetaCharsetWindow = 4096;  // bytes searched for <meta charset>

struct ReadableHtml {
    std::string title;                // whitespace collapsed, stripped, at most 300 characters
    std::string text;                 // Markdown-ish: "## Heading", paragraphs separated by blank lines
    std::vector<std::string> links;   // href values of <a>, stripped, at most 2000, in document order
    std::string canonical;            // <link rel="canonical" href>
    std::string robots;               // <meta name="robots" content>, lower-case
};

// Readable text of a page: no scripts, styles or page chrome (nav, header, footer, aside, forms); the text of
// <main>/<article> when it carries the page. Never fails on malformed HTML; "limit" only for oversized input.
[[nodiscard]] Result<ReadableHtml> readable_html(std::string_view utf8, const HtmlLimits& limits = {});

struct FetchedHtmlText {
    std::string title;   // stripped (not unescaped a second time; see the status file)
    std::string text;
};

// Text of a page as the web_fetch tool shows it: skip script/style/noscript/svg/head/template/iframe, newlines
// around blocks, "# "/"## "/"### " before h1-h3, absolute links appended as " (url)".
[[nodiscard]] Result<FetchedHtmlText> fetch_html_text(std::string_view utf8, const HtmlLimits& limits = {});

// The charset named by a Content-Type header ("charset=..."), or nullopt.
[[nodiscard]] std::optional<std::string> charset_from_content_type(std::string_view content_type);
// The charset of a <meta ... charset=...> in the first 4096 bytes, or nullopt.
[[nodiscard]] std::optional<std::string> charset_from_meta(std::span<const std::byte> body);

// Decodes bytes in the named charset to UTF-8, invalid sequences replaced. UTF-8, US-ASCII, ISO-8859-1,
// windows-1252 and UTF-16 are decoded here exactly as CPython's codecs do with errors="replace"; other IANA names go
// through CoreFoundation (CFStringConvertIANACharSetNameToEncoding), and data CoreFoundation rejects falls back to
// UTF-8 with replacement. Returns nullopt for a charset name nothing here knows (callers then use UTF-8, as the
// Python code does on LookupError).
[[nodiscard]] std::optional<std::string> decode_charset(std::span<const std::byte> data, std::string_view charset);

}   // namespace astrala::docs
