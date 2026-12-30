// Python reference: astrala/extract.py ocr_image() and _OCR_SWIFT (VNRecognizeTextRequest, .accurate,
// usesLanguageCorrection, VNImageRequestHandler, topCandidates(1) per observation, one line each).
#include "ocr_vision.hpp"

#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <Vision/Vision.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <format>
#include <set>
#include <vector>
#include <string>

#include "astrala/base/text.hpp"

namespace astrala::feat_knowledge {

namespace {
bool is_image(std::string_view d) {
    constexpr std::array<std::string_view, 6> kMagic = {std::string_view("\x89PNG", 4), std::string_view("\xff\xd8\xff", 3),
                                                       std::string_view("GIF8", 4), std::string_view("II*\0", 4),
                                                       std::string_view("MM\0*", 4), std::string_view("BM", 2)};
    for (const auto m : kMagic)
        if (d.starts_with(m)) return true;
    if (d.size() >= 12) {
        const auto ftyp = d.substr(4, 8);
        if (ftyp == "ftypheic" || ftyp == "ftypheix" || ftyp == "ftypmif1") return true;
        if (d.substr(8, 4) == "WEBP") return true;
    }
    return false;
}

// The text of one rendered picture, one line per observation. Vision runs at both recognition levels and the reading
// with more text wins: measured 2026-12-10 (macOS 27), the accurate level merged two tightly spaced lines into one
// observation and lost the first ("Dogs are loyal companions." gone, "They wee ..."), while the fast level read both
// lines exactly; on photos and small print the accurate level reads more.
std::string observations_text(NSArray* results) {
    std::string out;
    for (VNRecognizedTextObservation* obs in results) {
        NSArray<VNRecognizedText*>* top = [obs topCandidates:1];
        if (top.count == 0) continue;
        const char* s = top.firstObject.string.UTF8String;
        if (s == nullptr) continue;
        out.append(s, std::strlen(s));   // NSString UTF8String: NUL-terminated (C API boundary)
        out.push_back('\n');
    }
    return out;
}

std::size_t letters(std::string_view s) {
    std::size_t n = 0;
    for (const char c : s)
        if (static_cast<unsigned char>(c) >= 0x80 || std::isalnum(static_cast<unsigned char>(c))) ++n;
    return n;
}

bool recognise(CGImageRef image, std::string& out) {
    VNRecognizeTextRequest* accurate = [[VNRecognizeTextRequest alloc] init];
    accurate.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
    accurate.usesLanguageCorrection = YES;
    VNRecognizeTextRequest* fast = [[VNRecognizeTextRequest alloc] init];
    fast.recognitionLevel = VNRequestTextRecognitionLevelFast;
    fast.usesLanguageCorrection = YES;
    VNImageRequestHandler* handler = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
    NSError* error = nil;
    // The accurate level is not available everywhere: in a virtual Mac it fails (measured 2026-12-29, macOS 27.0.1)
    // while the fast one reads. One working level is enough.
    if ([handler performRequests:@[ accurate, fast ] error:&error] != YES) {
        const bool have_fast = [handler performRequests:@[ fast ] error:&error] == YES;
        const bool have_accurate = !have_fast && [handler performRequests:@[ accurate ] error:&error] == YES;
        if (!have_fast && !have_accurate) return false;
        out += observations_text(have_fast ? fast.results : accurate.results);
        return true;
    }
    std::string a = observations_text(accurate.results), f = observations_text(fast.results);
    out += letters(f) > letters(a) ? f : a;
    return true;
}

// A PDF without a text layer (a scan): each page is drawn by CoreGraphics at about 200 dpi (the longer side at most
// kOcrPageMaxPixels) on white and read by Vision. "[page N]" headers as the PDF attachment text has them.
Result<std::string> ocr_pdf(std::string_view data) {
    if (data.size() > kOcrMaxImageBytes) return fail("damaged", "The PDF is larger than 20 MB.", 422);
    std::string out;
    std::size_t total = 0;
    bool any_page = false;
    @autoreleasepool {
        CGDataProviderRef provider = CGDataProviderCreateWithData(nullptr, data.data(), data.size(), nullptr);
        if (provider == nullptr) return fail("damaged", "The PDF could not be read.", 422);
        CGPDFDocumentRef doc = CGPDFDocumentCreateWithProvider(provider);
        CGDataProviderRelease(provider);
        if (doc == nullptr) return fail("damaged", "The PDF could not be read.", 422);
        if (CGPDFDocumentIsEncrypted(doc) && !CGPDFDocumentUnlockWithPassword(doc, "")) {
            CGPDFDocumentRelease(doc);
            return fail("damaged", "The PDF is password protected.", 422);
        }
        const std::size_t pages = std::min<std::size_t>(CGPDFDocumentGetNumberOfPages(doc), kOcrMaxPdfPages);
        CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
        for (std::size_t n = 1; n <= pages && total < kOcrMaxChars; ++n) {
            @autoreleasepool {
                CGPDFPageRef page = CGPDFDocumentGetPage(doc, n);
                if (page == nullptr) continue;
                const CGRect box = CGPDFPageGetBoxRect(page, kCGPDFCropBox);
                if (box.size.width < 1 || box.size.height < 1) continue;
                double scale = 200.0 / 72.0;
                const double longest = std::max(box.size.width, box.size.height) * scale;
                if (longest > kOcrPageMaxPixels) scale *= kOcrPageMaxPixels / longest;
                const auto w = static_cast<std::size_t>(box.size.width * scale), h = static_cast<std::size_t>(box.size.height * scale);
                if (w == 0 || h == 0) continue;
                CGContextRef ctx = CGBitmapContextCreate(nullptr, w, h, 8, 0, rgb, kCGImageAlphaNoneSkipLast);
                if (ctx == nullptr) continue;
                CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
                CGContextFillRect(ctx, CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h)));
                CGContextScaleCTM(ctx, scale, scale);
                CGContextTranslateCTM(ctx, -box.origin.x, -box.origin.y);
                CGContextDrawPDFPage(ctx, page);
                CGImageRef image = CGBitmapContextCreateImage(ctx);
                CGContextRelease(ctx);
                if (image == nullptr) continue;
                std::string text;
                const bool ok = recognise(image, text);
                CGImageRelease(image);
                if (!ok) continue;
                any_page = true;
                const std::string_view t = text::trim(text);
                if (t.empty()) continue;
                out += std::format("{}[page {}]\n{}", out.empty() ? "" : "\n\n", n, t);
                total += t.size();
            }
        }
        CGColorSpaceRelease(rgb);
        CGPDFDocumentRelease(doc);
    }
    if (!any_page) return fail("damaged", "The PDF could not be read.", 422);
    return out;
}

}   // namespace

Result<std::string> ocr_image(std::string_view data) {
    if (data.starts_with("%PDF-")) return ocr_pdf(data);
    if (data.size() > kOcrMaxImageBytes) return fail("damaged", "The image is larger than 20 MB.", 422);
    if (!is_image(data)) return fail("unsupported", "This is not an image format that can be read.", 415);
    std::string out;
    bool ok = false;
    @autoreleasepool {
        // Decoded by ImageIO and drawn on white: a transparent background would otherwise reach Vision as black and
        // hide dark text (measured 2026-12-10: a transparent PNG, HEIC and TIFF of black text gave no text at all).
        // Small pictures are drawn twice as large, which Vision reads more reliably.
        CFDataRef cf = CFDataCreateWithBytesNoCopy(nullptr, reinterpret_cast<const UInt8*>(data.data()),
                                                   static_cast<CFIndex>(data.size()), kCFAllocatorNull);
        CGImageSourceRef src = cf != nullptr ? CGImageSourceCreateWithData(cf, nullptr) : nullptr;
        CGImageRef raw = src != nullptr ? CGImageSourceCreateImageAtIndex(src, 0, nullptr) : nullptr;
        if (raw != nullptr) {
            const double w0 = static_cast<double>(CGImageGetWidth(raw)), h0 = static_cast<double>(CGImageGetHeight(raw));
            double scale = std::max(w0, h0) < 1200 ? 2.0 : 1.0;
            if (std::max(w0, h0) * scale > 8000) scale = 8000 / std::max(w0, h0);
            const auto w = static_cast<std::size_t>(w0 * scale), h = static_cast<std::size_t>(h0 * scale);
            CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
            CGContextRef ctx = w > 0 && h > 0 ? CGBitmapContextCreate(nullptr, w, h, 8, 0, rgb, kCGImageAlphaNoneSkipLast) : nullptr;
            if (ctx != nullptr) {
                const CGRect all = CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h));
                CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
                CGContextFillRect(ctx, all);
                CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
                CGContextDrawImage(ctx, all, raw);
                if (CGImageRef flat = CGBitmapContextCreateImage(ctx)) {
                    ok = recognise(flat, out);
                    CGImageRelease(flat);
                }
                CGContextRelease(ctx);
            }
            CGColorSpaceRelease(rgb);
            CGImageRelease(raw);
        }
        if (src != nullptr) CFRelease(src);
        if (cf != nullptr) CFRelease(cf);
    }
    if (!ok) return fail("damaged", "The image could not be read.", 422);
    const std::string_view stripped = text::trim(out);
    // .strip()[:MAX_CHARS] in code points
    std::string result;
    std::size_t n = 0, i = 0;
    while (i < stripped.size() && n < kOcrMaxChars) {
        const auto cp = text::decode_utf8(stripped, i);
        const std::size_t len = cp ? cp->length : 1;
        result.append(stripped.substr(i, len));
        i += len;
        ++n;
    }
    return result;
}

}   // namespace astrala::feat_knowledge

namespace astrala::feat_knowledge {

namespace {

// The picture drawn on white at `scale` (JPEG has no transparency; Vision reads transparency as black).
CGImageRef flatten(CGImageRef raw, double scale) {
    const auto w = static_cast<std::size_t>(std::max(1.0, static_cast<double>(CGImageGetWidth(raw)) * scale));
    const auto h = static_cast<std::size_t>(std::max(1.0, static_cast<double>(CGImageGetHeight(raw)) * scale));
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(nullptr, w, h, 8, 0, rgb, kCGImageAlphaNoneSkipLast);
    CGColorSpaceRelease(rgb);
    if (ctx == nullptr) return nullptr;
    const CGRect all = CGRectMake(0, 0, static_cast<CGFloat>(w), static_cast<CGFloat>(h));
    CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
    CGContextFillRect(ctx, all);
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, all, raw);
    CGImageRef flat = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    return flat;
}

bool read_text(CGImageRef raw, std::string& out) {
    const double w0 = static_cast<double>(CGImageGetWidth(raw)), h0 = static_cast<double>(CGImageGetHeight(raw));
    double scale = std::max(w0, h0) < 1200 ? 2.0 : 1.0;
    if (std::max(w0, h0) * scale > 8000) scale = 8000 / std::max(w0, h0);
    CGImageRef flat = flatten(raw, scale);
    if (flat == nullptr) return false;
    const bool ok = recognise(flat, out);
    CGImageRelease(flat);
    return ok;
}

std::string to_jpeg(CGImageRef raw) {
    const double longest = static_cast<double>(std::max(CGImageGetWidth(raw), CGImageGetHeight(raw)));
    CGImageRef flat = flatten(raw, longest > kPictureSeePixels ? kPictureSeePixels / longest : 1.0);
    if (flat == nullptr) return {};
    std::string out;
    CFMutableDataRef buf = CFDataCreateMutable(nullptr, 0);
    CGImageDestinationRef dest = buf != nullptr ? CGImageDestinationCreateWithData(buf, CFSTR("public.jpeg"), 1, nullptr) : nullptr;
    if (dest != nullptr) {
        NSDictionary* opts = @{(__bridge NSString*)kCGImageDestinationLossyCompressionQuality : @0.85};
        CGImageDestinationAddImage(dest, flat, (__bridge CFDictionaryRef)opts);
        if (CGImageDestinationFinalize(dest))
            out.assign(reinterpret_cast<const char*>(CFDataGetBytePtr(buf)), static_cast<std::size_t>(CFDataGetLength(buf)));
        CFRelease(dest);
    }
    if (buf != nullptr) CFRelease(buf);
    CGImageRelease(flat);
    return out;
}

// One encoded picture (any ImageIO format), oriented, at most max_side pixels on its longer side; its original size.
CGImageRef decode_picture(std::string_view data, double max_side, std::size_t& w, std::size_t& h) {
    CFDataRef cf = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(data.data()), static_cast<CFIndex>(data.size()));
    if (cf == nullptr) return nullptr;
    CGImageSourceRef src = CGImageSourceCreateWithData(cf, nullptr);
    CFRelease(cf);
    if (src == nullptr) return nullptr;
    CGImageRef out = nullptr;
    if (CGImageSourceGetCount(src) > 0) {
        NSDictionary* props = (__bridge_transfer NSDictionary*)CGImageSourceCopyPropertiesAtIndex(src, 0, nullptr);
        w = [props[(__bridge NSString*)kCGImagePropertyPixelWidth] unsignedLongValue];
        h = [props[(__bridge NSString*)kCGImagePropertyPixelHeight] unsignedLongValue];
        if (w >= kPictureMinSide && h >= kPictureMinSide) {
            NSDictionary* opts = @{
                (__bridge NSString*)kCGImageSourceCreateThumbnailFromImageAlways : @YES,
                (__bridge NSString*)kCGImageSourceCreateThumbnailWithTransform : @YES,
                (__bridge NSString*)kCGImageSourceThumbnailMaxPixelSize : @(std::min<double>(max_side, static_cast<double>(std::max(w, h)))),
            };
            out = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
        }
    }
    CFRelease(src);
    return out;
}

struct Found {
    std::string name;
    std::string encoded;           // PNG, JPEG, JPEG 2000 ... (decoded by ImageIO), or
    CGImageRef image = nullptr;    // a picture CoreGraphics built from raw PDF samples
    std::size_t width = 0, height = 0;
};

// ---- pictures inside a PDF

CGColorSpaceRef pdf_color_space(CGPDFObjectRef obj, std::size_t& components, int depth = 0) {
    const char* name = nullptr;
    if (CGPDFObjectGetValue(obj, kCGPDFObjectTypeName, &name)) {
        const std::string_view n = name;
        if (n == "DeviceRGB" || n == "CalRGB") { components = 3; return CGColorSpaceCreateDeviceRGB(); }
        if (n == "DeviceGray" || n == "CalGray") { components = 1; return CGColorSpaceCreateDeviceGray(); }
        if (n == "DeviceCMYK") { components = 4; return CGColorSpaceCreateDeviceCMYK(); }
        return nullptr;
    }
    CGPDFArrayRef arr = nullptr;
    if (depth > 2 || !CGPDFObjectGetValue(obj, kCGPDFObjectTypeArray, &arr) || CGPDFArrayGetCount(arr) < 1) return nullptr;
    if (!CGPDFArrayGetName(arr, 0, &name)) return nullptr;
    const std::string_view n = name;
    if (n == "ICCBased" || n == "CalRGB" || n == "CalGray" || n == "Lab") {
        CGPDFStreamRef st = nullptr;
        CGPDFInteger count = n == "CalGray" ? 1 : 3;
        if (n == "ICCBased" && CGPDFArrayGetStream(arr, 1, &st)) CGPDFDictionaryGetInteger(CGPDFStreamGetDictionary(st), "N", &count);
        components = static_cast<std::size_t>(count);
        if (count == 1) return CGColorSpaceCreateDeviceGray();
        if (count == 3) return CGColorSpaceCreateDeviceRGB();
        if (count == 4) return CGColorSpaceCreateDeviceCMYK();
        return nullptr;
    }
    if (n == "Indexed" && CGPDFArrayGetCount(arr) >= 4) {
        CGPDFObjectRef base_obj = nullptr;
        CGPDFInteger hival = 0;
        if (!CGPDFArrayGetObject(arr, 1, &base_obj) || !CGPDFArrayGetInteger(arr, 2, &hival) || hival < 0 || hival > 255) return nullptr;
        std::size_t base_n = 0;
        CGColorSpaceRef base = pdf_color_space(base_obj, base_n, depth + 1);
        if (base == nullptr) return nullptr;
        std::string table;
        CGPDFStringRef str = nullptr;
        CGPDFStreamRef st = nullptr;
        if (CGPDFArrayGetString(arr, 3, &str)) {
            table.assign(reinterpret_cast<const char*>(CGPDFStringGetBytePtr(str)), CGPDFStringGetLength(str));
        } else if (CGPDFArrayGetStream(arr, 3, &st)) {
            CGPDFDataFormat fmt;
            if (CFDataRef d = CGPDFStreamCopyData(st, &fmt)) {
                table.assign(reinterpret_cast<const char*>(CFDataGetBytePtr(d)), static_cast<std::size_t>(CFDataGetLength(d)));
                CFRelease(d);
            }
        }
        CGColorSpaceRef out = nullptr;
        if (table.size() >= static_cast<std::size_t>(hival + 1) * base_n)
            out = CGColorSpaceCreateIndexed(base, static_cast<size_t>(hival), reinterpret_cast<const unsigned char*>(table.data()));
        CGColorSpaceRelease(base);
        components = 1;
        return out;
    }
    return nullptr;
}

struct PdfWalk {
    std::vector<Found>& out;
    std::set<const void*> seen;
    std::size_t page = 0, on_page = 0, found = 0, small = 0;
};

void pdf_image(CGPDFStreamRef stream, PdfWalk& walk) {
    CGPDFDictionaryRef dict = CGPDFStreamGetDictionary(stream);
    CGPDFBoolean mask = false;
    if (CGPDFDictionaryGetBoolean(dict, "ImageMask", &mask) && mask) return;
    CGPDFInteger w = 0, h = 0, bpc = 8;
    CGPDFDictionaryGetInteger(dict, "Width", &w);
    CGPDFDictionaryGetInteger(dict, "Height", &h);
    CGPDFDictionaryGetInteger(dict, "BitsPerComponent", &bpc);
    ++walk.found;
    if (w < static_cast<CGPDFInteger>(kPictureMinSide) || h < static_cast<CGPDFInteger>(kPictureMinSide) || w > 20000 || h > 20000) {
        ++walk.small;
        return;
    }
    if (walk.out.size() >= 60) return;
    Found f;
    f.name = std::format("page {} picture {}", walk.page, ++walk.on_page);
    f.width = static_cast<std::size_t>(w);
    f.height = static_cast<std::size_t>(h);
    CGPDFDataFormat fmt = CGPDFDataFormatRaw;
    CFDataRef data = CGPDFStreamCopyData(stream, &fmt);
    if (data == nullptr) return;
    if (fmt == CGPDFDataFormatJPEGEncoded || fmt == CGPDFDataFormatJPEG2000) {
        f.encoded.assign(reinterpret_cast<const char*>(CFDataGetBytePtr(data)), static_cast<std::size_t>(CFDataGetLength(data)));
        CFRelease(data);
        walk.out.push_back(std::move(f));
        return;
    }
    CGPDFObjectRef cs_obj = nullptr;
    std::size_t n = 0;
    CGColorSpaceRef cs = CGPDFDictionaryGetObject(dict, "ColorSpace", &cs_obj) ? pdf_color_space(cs_obj, n) : nullptr;
    const auto uw = static_cast<std::size_t>(w), uh = static_cast<std::size_t>(h), ub = static_cast<std::size_t>(bpc);
    const std::size_t row = (uw * n * ub + 7) / 8;
    if (cs != nullptr && (bpc == 1 || bpc == 2 || bpc == 4 || bpc == 8 || bpc == 16) &&
        static_cast<std::size_t>(CFDataGetLength(data)) >= row * uh) {
        std::vector<CGFloat> decode;
        CGPDFArrayRef darr = nullptr;
        if (CGPDFDictionaryGetArray(dict, "Decode", &darr) && CGPDFArrayGetCount(darr) == 2 * n) {
            for (std::size_t i = 0; i < 2 * n; ++i) {
                CGPDFReal v = 0;
                CGPDFArrayGetNumber(darr, i, &v);
                decode.push_back(v);
            }
        }
        CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
        f.image = CGImageCreate(uw, uh, ub, ub * n, row, cs, static_cast<CGBitmapInfo>(kCGImageAlphaNone), provider,
                                decode.empty() ? nullptr : decode.data(), false, kCGRenderingIntentDefault);
        CGDataProviderRelease(provider);
    }
    if (cs != nullptr) CGColorSpaceRelease(cs);
    CFRelease(data);
    if (f.image != nullptr) walk.out.push_back(std::move(f));
}

void pdf_resources(CGPDFDictionaryRef resources, PdfWalk& walk, int depth) {
    CGPDFDictionaryRef xobjects = nullptr;
    if (depth > 3 || resources == nullptr || !CGPDFDictionaryGetDictionary(resources, "XObject", &xobjects)) return;
    PdfWalk* w = &walk;
    CGPDFDictionaryApplyBlock(xobjects, ^bool(const char*, CGPDFObjectRef value, void*) {
        CGPDFStreamRef stream = nullptr;
        if (!CGPDFObjectGetValue(value, kCGPDFObjectTypeStream, &stream)) return true;
        if (!w->seen.insert(stream).second) return true;   // the same picture on several pages: once
        CGPDFDictionaryRef dict = CGPDFStreamGetDictionary(stream);
        const char* subtype = nullptr;
        if (!CGPDFDictionaryGetName(dict, "Subtype", &subtype)) return true;
        if (std::string_view(subtype) == "Image") pdf_image(stream, *w);
        else if (std::string_view(subtype) == "Form") {
            CGPDFDictionaryRef res = nullptr;
            if (CGPDFDictionaryGetDictionary(dict, "Resources", &res)) pdf_resources(res, *w, depth + 1);
        }
        return w->out.size() < 60;
    }, nullptr);
}

Result<std::vector<Found>> pdf_pictures(std::string_view data, std::size_t& found, std::size_t& small) {
    std::vector<Found> out;
    CGDataProviderRef provider = CGDataProviderCreateWithData(nullptr, data.data(), data.size(), nullptr);
    if (provider == nullptr) return fail("damaged", "The PDF could not be read.", 422);
    CGPDFDocumentRef doc = CGPDFDocumentCreateWithProvider(provider);
    CGDataProviderRelease(provider);
    if (doc == nullptr) return fail("damaged", "The PDF could not be read.", 422);
    if (CGPDFDocumentIsEncrypted(doc) && !CGPDFDocumentUnlockWithPassword(doc, "")) {
        CGPDFDocumentRelease(doc);
        return fail("damaged", "The PDF is password protected.", 422);
    }
    PdfWalk walk{out, {}, 0, 0, 0, 0};
    const std::size_t pages = std::min<std::size_t>(CGPDFDocumentGetNumberOfPages(doc), 500);
    for (std::size_t p = 1; p <= pages && out.size() < 60; ++p) {
        CGPDFPageRef page = CGPDFDocumentGetPage(doc, p);
        if (page == nullptr) continue;
        walk.page = p;
        walk.on_page = 0;
        CGPDFDictionaryRef res = nullptr;
        if (CGPDFDictionaryGetDictionary(CGPDFPageGetDictionary(page), "Resources", &res)) pdf_resources(res, walk, 0);
    }
    CGPDFDocumentRelease(doc);
    found = walk.found;
    small = walk.small;
    return out;
}

}   // namespace

Result<PictureReport> process_pictures(std::string_view input, bool see) {
    PictureReport rep;
    std::vector<Found> list;
    if (input.starts_with("%PDF-")) {
        auto r = pdf_pictures(input, rep.found, rep.small);
        if (!r) return std::unexpected(r.error());
        list = std::move(*r);
    } else if (input.starts_with(kPictureBundleMagic)) {
        std::size_t p = kPictureBundleMagic.size();
        auto u32 = [&](std::size_t at) -> std::size_t {
            if (at + 4 > input.size()) return SIZE_MAX;
            return static_cast<std::size_t>(static_cast<unsigned char>(input[at])) | (static_cast<std::size_t>(static_cast<unsigned char>(input[at + 1])) << 8) |
                   (static_cast<std::size_t>(static_cast<unsigned char>(input[at + 2])) << 16) | (static_cast<std::size_t>(static_cast<unsigned char>(input[at + 3])) << 24);
        };
        while (p < input.size() && list.size() < 200) {
            const std::size_t nl = u32(p);
            if (nl == SIZE_MAX || nl > 4096 || p + 4 + nl > input.size()) return fail("damaged", "The picture bundle is damaged.", 422);
            Found f;
            f.name.assign(input.substr(p + 4, nl));
            p += 4 + nl;
            const std::size_t dl = u32(p);
            if (dl == SIZE_MAX || p + 4 + dl > input.size()) return fail("damaged", "The picture bundle is damaged.", 422);
            f.encoded.assign(input.substr(p + 4, dl));
            p += 4 + dl;
            ++rep.found;
            list.push_back(std::move(f));
        }
    } else {
        Found f;
        f.name = "picture";
        f.encoded.assign(input);
        ++rep.found;
        list.push_back(std::move(f));
    }
    std::set<std::size_t> hashes;
    const std::size_t cap = see ? kPictureSeeMax : kPictureReadMax;
    for (auto& f : list) {
        @autoreleasepool {
            if (rep.items.size() >= cap) {
                if (f.image != nullptr) CGImageRelease(f.image);
                continue;
            }
            CGImageRef img = f.image;
            std::size_t w = f.width, h = f.height;
            if (img == nullptr) {
                if (!hashes.insert(std::hash<std::string_view>{}(f.encoded)).second) continue;
                img = decode_picture(f.encoded, see ? kPictureSeePixels : 4000, w, h);
                if (img == nullptr) {
                    if (w > 0 && h > 0 && (w < kPictureMinSide || h < kPictureMinSide)) ++rep.small;
                    else ++rep.unreadable;
                    continue;
                }
            }
            PictureItem item;
            item.name = f.name;
            item.width = w;
            item.height = h;
            if (see) {
                item.jpeg = to_jpeg(img);
                if (item.jpeg.empty()) ++rep.unreadable;
                else rep.items.push_back(std::move(item));
            } else {
                std::string t;
                if (read_text(img, t)) {
                    item.text = std::string(text::trim(t));
                    rep.items.push_back(std::move(item));
                } else {
                    ++rep.unreadable;
                }
            }
            CGImageRelease(img);
        }
    }
    return rep;
}

}   // namespace astrala::feat_knowledge
