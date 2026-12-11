// PDFKit shim for astrala/platform/pdf_text.hpp (compiled with ARC, into astrala_docs). Replaces pypdf's
// PdfReader(...).pages[i].extract_text() used by astrala/extract.py _pdf and astrala/knowledge.py extract_text.
#import <Foundation/Foundation.h>
#import <PDFKit/PDFKit.h>

#include "astrala/platform/pdf_text.hpp"

#include <format>

namespace astrala::platform {

namespace {

std::string utf8_of(NSString* s) {
    if (s == nil) return {};
    NSData* d = [s dataUsingEncoding:NSUTF8StringEncoding allowLossyConversion:YES];
    if (d == nil || d.length == 0) return {};
    // NSData bytes are raw memory (documented Objective-C boundary).
    return std::string(static_cast<const char*>(d.bytes), d.length);
}

}   // namespace

Result<PdfText> pdf_extract(std::span<const std::byte> data, const PdfLimits& limits) {
    if (data.size() > limits.max_bytes) return fail("limit", "The PDF is too large.", 413);
    @autoreleasepool {
        NSData* bytes = [NSData dataWithBytes:data.data() length:data.size()];
        PDFDocument* doc = [[PDFDocument alloc] initWithData:bytes];
        if (doc == nil) return fail("damaged", "The PDF could not be read.", 422);
        if (doc.isLocked && ![doc unlockWithPassword:@""]) return fail("locked", "The PDF is password protected.", 422);
        const NSUInteger count = doc.pageCount;
        const auto n = static_cast<std::size_t>(count);
        if (n > limits.max_pages) return fail("limit", std::format("The PDF has more than {} pages.", limits.max_pages), 413);
        PdfText out;
        out.page_count = n;
        out.pages.reserve(n);
        std::size_t total = 0;
        for (std::size_t i = 0; i < n; ++i) {
            @autoreleasepool {
                PDFPage* page = [doc pageAtIndex:static_cast<NSUInteger>(i)];
                std::string t = page == nil ? std::string() : utf8_of(page.string);
                total += t.size();
                out.pages.push_back(std::move(t));
            }
            if (total > limits.max_text_bytes) break;
        }
        return out;
    }
}

Result<std::vector<std::string>> pdf_pages(std::span<const std::byte> data, const PdfLimits& limits) {
    auto r = pdf_extract(data, limits);
    if (!r) return std::unexpected(r.error());
    return std::move(r->pages);
}

}   // namespace astrala::platform
