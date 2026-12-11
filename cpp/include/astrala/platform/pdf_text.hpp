// Text of PDF pages through Apple's PDFKit (Objective-C++ shim in cpp/src/platform/pdf_text.mm), plain C++ interface.
//
// Hostile PDFs are parsed by PDFKit inside the calling process (PDFKit is Apple's code: CoreGraphics' PDF parser).
// Nothing is rendered and nothing remote is loaded (PDFKit's text extraction does not fetch). For untrusted uploads
// the application can run the extraction in a short-lived child process instead: see cpp/src/docs/extract_main.cpp.
#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::platform {

inline constexpr std::size_t kPdfMaxBytes = 200ull * 1024 * 1024;       // input size
inline constexpr std::size_t kPdfMaxPages = 10'000;                      // documents with more pages are refused
inline constexpr std::size_t kPdfMaxTextBytes = 64ull * 1024 * 1024;    // stop reading pages after this much text

struct PdfLimits {
    std::size_t max_bytes = kPdfMaxBytes;
    std::size_t max_pages = kPdfMaxPages;
    std::size_t max_text_bytes = kPdfMaxTextBytes;
};

struct PdfText {
    std::size_t page_count = 0;          // pages in the document
    std::vector<std::string> pages;      // UTF-8 text of the first pages.size() pages (fewer when text ran over)
};

// Text of each page, in order, as PDFKit's PDFPage.string returns it (not stripped). Encrypted documents are
// opened with the empty password (as pypdf's decrypt("")); errors: "locked" (a password is needed), "damaged"
// (PDFKit cannot open the data), "limit" (input size, page count).
[[nodiscard]] Result<PdfText> pdf_extract(std::span<const std::byte> data, const PdfLimits& limits = {});

// The pages of pdf_extract (the text of every page unless max_text_bytes cut it short).
[[nodiscard]] Result<std::vector<std::string>> pdf_pages(std::span<const std::byte> data, const PdfLimits& limits = {});

}   // namespace astrala::platform
