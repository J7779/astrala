// Poppler shim for astrala/platform/pdf_text.hpp off macOS (compiled into astrala_docs), the counterpart of
// pdf_text.mm. Poppler is used through its C interface (poppler-glib) only: its C++ interface is built against
// libstdc++. Same limits, error codes and messages as the PDFKit version; the page text is Poppler's reading-order
// text of the page (poppler_page_get_text), which can differ from PDFKit's in line breaks and spacing.
#include "astrala/platform/pdf_text.hpp"

#include <poppler.h>

#include <format>
#include <memory>

namespace astrala::platform {

namespace {

struct GObjectUnref {
    void operator()(void* p) const noexcept {
        if (p != nullptr) g_object_unref(p);
    }
};
struct GBytesUnref {
    void operator()(GBytes* b) const noexcept {
        if (b != nullptr) g_bytes_unref(b);
    }
};
struct GErrorFree {
    void operator()(GError* e) const noexcept {
        if (e != nullptr) g_error_free(e);
    }
};
struct GFree {
    void operator()(char* p) const noexcept { g_free(p); }
};

}   // namespace

Result<PdfText> pdf_extract(std::span<const std::byte> data, const PdfLimits& limits) {
    if (data.size() > limits.max_bytes) return fail("limit", "The PDF is too large.", 413);
    if (data.empty()) return fail("damaged", "The PDF could not be read.", 422);
    // Poppler keeps a reference to the bytes for the document's life time: give it its own copy.
    const std::unique_ptr<GBytes, GBytesUnref> bytes(g_bytes_new(data.data(), data.size()));
    GError* raw_error = nullptr;
    // No password: Poppler then tries the empty user password itself (as PDFKit's unlockWithPassword:@"" and pypdf's
    // decrypt("")). An explicit "" is not passed: Poppler 26.01 crashes on it for some encrypted files.
    const std::unique_ptr<PopplerDocument, GObjectUnref> doc(
        poppler_document_new_from_bytes(bytes.get(), nullptr, &raw_error));
    const std::unique_ptr<GError, GErrorFree> error(raw_error);
    if (!doc) {
        if (error && error->domain == POPPLER_ERROR && error->code == POPPLER_ERROR_ENCRYPTED)
            return fail("locked", "The PDF is password protected.", 422);
        return fail("damaged", "The PDF could not be read.", 422);
    }
    const int count = poppler_document_get_n_pages(doc.get());
    const auto n = count > 0 ? static_cast<std::size_t>(count) : std::size_t{0};
    if (n > limits.max_pages) return fail("limit", std::format("The PDF has more than {} pages.", limits.max_pages), 413);
    PdfText out;
    out.page_count = n;
    out.pages.reserve(n);
    std::size_t total = 0;
    for (std::size_t i = 0; i < n; ++i) {
        std::string t;
        const std::unique_ptr<PopplerPage, GObjectUnref> page(poppler_document_get_page(doc.get(), static_cast<int>(i)));
        if (page) {
            const std::unique_ptr<char, GFree> text(poppler_page_get_text(page.get()));
            if (text) t = text.get();
        }
        total += t.size();
        out.pages.push_back(std::move(t));
        if (total > limits.max_text_bytes) break;
    }
    return out;
}

Result<std::vector<std::string>> pdf_pages(std::span<const std::byte> data, const PdfLimits& limits) {
    auto r = pdf_extract(data, limits);
    if (!r) return std::unexpected(r.error());
    return std::move(r->pages);
}

}   // namespace astrala::platform
