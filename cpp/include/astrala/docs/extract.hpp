// Text out of documents: the front door for chat attachments and knowledge-base sources.
//
// Purpose::attachment mirrors astrala/extract.py extract(name, data) (the chat composer; nothing stored).
// Purpose::knowledge  mirrors astrala/knowledge.py extract_doc(name, data) (knowledge bases): the formats the
//                     original reader handled (PDF, DOCX, plain text, HTML by content) keep that reader's output,
//                     richer formats go through the attachment pipeline with for_index=True and 5,000,000 characters.
//
// Dispatch: content first (PDF "%PDF-", RTF "{\rtf", ZIP "PK\3\4" by its members when the extension does not
// name a ZIP-based format), then the extension, then plain-text decoding (UTF-16 with BOM, UTF-8 with or without BOM,
// otherwise cp1252 when the bytes look like text). Refusals: "unsupported" (HTTP 415, binary data or an archive of an
// unknown kind) and "damaged" (HTTP 422, the file claims a format but cannot be read, including XML entity
// declarations, zip bombs and password-protected PDFs), "limit" (input larger than max_input_bytes).
#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/docs/xml.hpp"
#include "astrala/docs/zip.hpp"
#include "astrala/platform/pdf_text.hpp"

namespace astrala::docs {

inline constexpr std::size_t kAttachMaxChars = 200'000;       // extract.py MAX_CHARS
inline constexpr std::size_t kIndexMaxChars = 5'000'000;      // knowledge.py KB_MAX_CHARS
inline constexpr std::size_t kMaxInputBytes = 64ull * 1024 * 1024;   // above the routes' caps (25 MB, 20 MB)
inline constexpr std::size_t kSheetMaxRows = 20'000;          // extract.py MAX_ROWS (per sheet)
inline constexpr std::size_t kSheetMaxWidth = 2000;           // columns shown per row
inline constexpr std::size_t kCsvFieldLimit = 131'072;        // csv.field_size_limit() default
inline constexpr std::size_t kCsvSniffChars = 4096;           // sample given to csv.Sniffer
inline constexpr std::size_t kDecodeProbeBytes = 8192;        // bytes checked for NUL / control characters
inline constexpr std::size_t kNameMaxChars = 200;
inline constexpr std::size_t kFrontMatterMaxChars = 20'000;

enum class Purpose { attachment, knowledge };

struct ExtractLimits {
    std::size_t max_input_bytes = kMaxInputBytes;
    std::optional<std::size_t> max_chars;   // default: 200,000 (attachment) / 5,000,000 (knowledge)
    ZipLimits zip;                          // per-entry 40 MiB / total 120 MiB as extract.py
    XmlLimits xml;
    HtmlLimits html;
    platform::PdfLimits pdf;
};

// A picture found inside a document (embedded image, archive member, preview), as stored: PNG, JPEG, TIFF, GIF, ...
struct ExtractedPicture {
    std::string name;   // where it was found, e.g. "word/media/image1.png", "slides/photo.jpg"
    std::string data;
};

struct Extracted {
    std::string name;                 // base name as extract.py reports it ("file" when empty), at most 200 chars
    std::string kind;                 // attachment: pdf docx xlsx csv tsv pptx epub rtf markdown json html code text
                                      // knowledge: knowledgex.doc_type(name), "html" for .html/.htm
    std::string text;                 // UTF-8; CRLF -> LF and NUL removed (attachment); stripped (knowledge)
    std::size_t chars = 0;            // code points of text
    bool truncated = false;
    std::optional<std::size_t> pages;                 // PDF
    std::optional<std::size_t> slides;                // PPTX
    std::optional<std::vector<std::string>> sheets;   // XLSX, workbook order
    std::string title, date;                          // EPUB, HTML (knowledge), Markdown front matter (knowledge)
    std::vector<std::string> tags;                    // Markdown front matter (knowledge)
    std::vector<ExtractedPicture> pictures;           // attachment purpose: pictures inside the file (kMaxPictures)
    std::vector<std::string> warnings;                // differences from the Python output this build knows of
};

// Text of one file. `filename_hint` is the uploaded name (only its extension and base name are used).
[[nodiscard]] Result<Extracted> extract_text(std::span<const std::byte> data, std::string_view filename_hint,
                                             Purpose purpose = Purpose::attachment, const ExtractLimits& limits = {});

// ---- building blocks (also used by other libraries) ----

// extract.py _decode: UTF-16 with BOM, UTF-8 (BOM dropped), else cp1252 when at most 2 % of the first 8192 bytes are
// control characters; nullopt for binary data (a NUL in the first 8192 bytes, or too many control characters).
[[nodiscard]] std::optional<std::string> decode_text(std::span<const std::byte> data);

// The delimiter csv.Sniffer().sniff(sample, delimiters=",;\t|") picks (Python 3.14), or nullopt when it raises.
[[nodiscard]] std::optional<char> sniff_csv_delimiter(std::string_view sample_utf8);

// Rows of csv.reader(io.StringIO(text), delimiter=d) with the excel dialect otherwise. Errors ("damaged") where
// Python's reader raises: a lone CR inside an unquoted line, a field longer than 131,072 characters.
// Stops after max_rows rows.
[[nodiscard]] Result<std::vector<std::vector<std::string>>> read_csv(std::string_view text_utf8, char delimiter,
                                                                     std::size_t max_rows = SIZE_MAX);

// extract.py _rtf: visible text of an RTF document (destinations such as font tables skipped).
[[nodiscard]] std::string rtf_to_text(std::span<const std::byte> data);

struct FrontMatter {
    std::string body;                 // the text after the front-matter block (all of it when there is none)
    std::string title, date;
    std::vector<std::string> tags;
};
// extract.py _front_matter: strips a leading `---` block and reads title, date and tags/keywords/categories.
[[nodiscard]] FrontMatter strip_front_matter(std::string_view text_utf8);

// extract.py _json_lines: JSON (lines_mode false) or JSON Lines flattened into "path: value" lines, at most about
// max_chars characters; text that is not JSON (or nested deeper than 256 levels) is returned unchanged.
[[nodiscard]] std::string json_lines_text(std::string_view text_utf8, bool lines_mode, std::size_t max_chars);

struct MailText {
    std::string text;           // "Subject: ...\nFrom: ...\n...\n\n<body>[\n\nAttachments: a, b]"
    std::string title, date;    // Subject (300 chars), Date (64 chars)
};
// extract.py _eml: headers, the first text/plain part (else the first text/html part as readable text) and the
// attachment names of an RFC 5322 / MIME message (the first 25 MiB).
[[nodiscard]] Result<MailText> email_text(std::span<const std::byte> data);

// knowledgex.py doc_type: the document type stored for a knowledge source name.
[[nodiscard]] std::string doc_type(std::string_view name);

}   // namespace astrala::docs
