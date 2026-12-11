// Text recognition and picture extraction off macOS: the counterpart of ocr_vision.mm (Vision, ImageIO, CoreGraphics)
// for astrala-kb-extract, with the same interface (ocr_vision.hpp), limits, JSON and error messages.
//
//   recognition   Tesseract through its C interface (tesseract/capi.h's functions, declared below; its C++ interface
//                 is built against libstdc++), English, automatic page segmentation, one line per text line.
//   decoding      Leptonica (PNG, JPEG, TIFF, GIF, WebP, BMP, JPEG 2000, PNM), libheif (HEIC/HEIF); every other format
//                 (Photoshop, camera RAW, EMF, ...) is "could not be read" / unreadable, as ImageIO's gaps are on macOS.
//   PDF           Poppler through poppler-glib: pages rendered with cairo for scanned PDFs, embedded pictures taken
//                 from each page's image list.
//   JPEG output   Leptonica's writer (libjpeg) at quality 85, as ImageIO's 0.85.
// Image sizes are checked from the headers before anything is decoded (a decompression bomb is refused, not drawn).
#include "ocr_vision.hpp"

#include <cairo.h>
#include <leptonica/allheaders.h>
#include <libheif/heif.h>
#include <poppler.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <span>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "astrala/base/text.hpp"

// The few Tesseract C functions used (tesseract/capi.h, Tesseract 4 and 5). Declared here because capi.h pulls in the
// C++ headers of the libstdc++-built library when compiled as C++.
extern "C" {
struct TessBaseAPI;
struct TessResultIterator;
struct ETEXT_DESC;
TessBaseAPI* TessBaseAPICreate(void);
void TessBaseAPIDelete(TessBaseAPI* handle);
int TessBaseAPIInit3(TessBaseAPI* handle, const char* datapath, const char* language);
void TessBaseAPIEnd(TessBaseAPI* handle);
int TessBaseAPISetVariable(TessBaseAPI* handle, const char* name, const char* value);
void TessBaseAPISetPageSegMode(TessBaseAPI* handle, int mode);
void TessBaseAPISetImage2(TessBaseAPI* handle, Pix* pix);
int TessBaseAPIRecognize(TessBaseAPI* handle, ETEXT_DESC* monitor);
TessResultIterator* TessBaseAPIGetIterator(TessBaseAPI* handle);
int TessResultIteratorNext(TessResultIterator* handle, int level);
char* TessResultIteratorGetUTF8Text(const TessResultIterator* handle, int level);
void TessResultIteratorDelete(TessResultIterator* handle);
void TessDeleteText(const char* text);
}

namespace astrala::feat_knowledge {

namespace {

constexpr int kPsmAuto = 3;               // TessPageSegMode PSM_AUTO
constexpr int kLevelTextLine = 2;         // TessPageIteratorLevel RIL_TEXTLINE
constexpr std::uint64_t kMaxDecodePixels = 100'000'000;   // larger pictures are not decoded at all
constexpr std::uint32_t kMaxDecodeSide = 30'000;

// ---- owners ----

struct PixFree {
    void operator()(Pix* p) const noexcept { pixDestroy(&p); }
};
using PixPtr = std::unique_ptr<Pix, PixFree>;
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
struct SurfaceFree {
    void operator()(cairo_surface_t* s) const noexcept { cairo_surface_destroy(s); }
};
using Surface = std::unique_ptr<cairo_surface_t, SurfaceFree>;
struct CairoFree {
    void operator()(cairo_t* c) const noexcept { cairo_destroy(c); }
};

void quiet_leptonica() {
    static std::once_flag once;
    std::call_once(once, [] { (void)setMsgSeverity(L_SEVERITY_NONE); });
}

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

bool is_heif(std::string_view d) {
    if (d.size() < 12 || d.substr(4, 4) != "ftyp") return false;
    const auto brand = d.substr(8, 4);
    return brand == "heic" || brand == "heix" || brand == "mif1" || brand == "msf1" || brand == "hevc" || brand == "heim" ||
           brand == "heis" || brand == "hevx";
}

// ---- pixels ----

// 32 bpp Leptonica picture (0xRRGGBBAA words) from straight-alpha RGBA rows.
PixPtr pix_from_rgba(const std::uint8_t* rgba, std::size_t stride, std::uint32_t w, std::uint32_t h) {
    PixPtr pix(pixCreate(static_cast<l_int32>(w), static_cast<l_int32>(h), 32));
    if (!pix) return {};
    pixSetSpp(pix.get(), 4);
    l_uint32* data = pixGetData(pix.get());
    const auto wpl = static_cast<std::size_t>(pixGetWpl(pix.get()));
    for (std::size_t y = 0; y < h; ++y) {
        const std::span<const std::uint8_t> row(rgba + y * stride, std::size_t{w} * 4);
        const std::span<l_uint32> out(data + y * wpl, w);
        for (std::size_t x = 0; x < w; ++x) {
            out[x] = (l_uint32{row[x * 4]} << 24) | (l_uint32{row[x * 4 + 1]} << 16) | (l_uint32{row[x * 4 + 2]} << 8) |
                     l_uint32{row[x * 4 + 3]};
        }
    }
    return pix;
}

// A cairo ARGB32 (premultiplied) or RGB24 surface drawn on white, as a 32 bpp RGB picture.
PixPtr pix_from_surface_on_white(cairo_surface_t* s) {
    cairo_surface_flush(s);
    const int w = cairo_image_surface_get_width(s), h = cairo_image_surface_get_height(s);
    const int stride = cairo_image_surface_get_stride(s);
    const unsigned char* bytes = cairo_image_surface_get_data(s);
    if (w <= 0 || h <= 0 || bytes == nullptr || stride < w * 4) return {};
    const bool alpha = cairo_image_surface_get_format(s) == CAIRO_FORMAT_ARGB32;
    PixPtr pix(pixCreate(w, h, 32));
    if (!pix) return {};
    l_uint32* data = pixGetData(pix.get());
    const auto wpl = static_cast<std::size_t>(pixGetWpl(pix.get()));
    for (std::size_t y = 0; y < static_cast<std::size_t>(h); ++y) {
        std::uint32_t word = 0;
        const std::span<l_uint32> out(data + y * wpl, static_cast<std::size_t>(w));
        for (std::size_t x = 0; x < static_cast<std::size_t>(w); ++x) {
            // cairo: native-endian 32-bit words 0xAARRGGBB (C API boundary: rows of words in a byte buffer)
            std::memcpy(&word, bytes + y * static_cast<std::size_t>(stride) + x * 4, 4);
            const std::uint32_t a = alpha ? (word >> 24) & 0xFFu : 255u;
            const auto over = [a](std::uint32_t c) { return std::min<std::uint32_t>(255u, c + (255u - a)); };   // premultiplied over white
            const std::uint32_t r = over((word >> 16) & 0xFFu), g = over((word >> 8) & 0xFFu), b = over(word & 0xFFu);
            out[x] = (r << 24) | (g << 16) | (b << 8) | 0xFFu;
        }
    }
    return pix;
}

// The picture as 32 bpp RGB drawn on white (transparency would reach the recogniser as black).
PixPtr flatten_on_white(Pix* src) {
    PixPtr rgb(pixConvertTo32(src));
    if (!rgb) return {};
    if (pixGetSpp(src) == 4 || pixGetSpp(rgb.get()) == 4) {
        pixSetSpp(rgb.get(), 4);
        PixPtr blended(pixAlphaBlendUniform(rgb.get(), 0xFFFFFF00u));
        if (!blended) return {};
        pixSetSpp(blended.get(), 3);
        return blended;
    }
    pixSetSpp(rgb.get(), 3);
    return rgb;
}

PixPtr scaled(Pix* pix, double scale) {
    if (std::fabs(scale - 1.0) < 1e-9) return PixPtr(pixClone(pix));
    const auto s = static_cast<l_float32>(scale);
    // Leptonica picks smooth area mapping for reductions and linear interpolation (with sharpening off) for enlargement.
    return PixPtr(pixScaleGeneral(pix, s, s, 0.0F, 0));
}

// EXIF orientation of a JPEG (1 when absent); the orientation ImageIO applies when it makes a thumbnail.
int jpeg_orientation(std::string_view d) {
    std::size_t p = 2;
    for (int seg = 0; seg < 1000 && p + 4 <= d.size(); ++seg) {
        if (static_cast<unsigned char>(d[p]) != 0xFF) return 1;
        const auto marker = static_cast<unsigned char>(d[p + 1]);
        if (marker == 0xDA || marker == 0xD9) return 1;
        const std::size_t len = (std::size_t{static_cast<unsigned char>(d[p + 2])} << 8) | static_cast<unsigned char>(d[p + 3]);
        if (len < 2 || p + 2 + len > d.size()) return 1;
        if (marker == 0xE1 && len >= 16 && d.substr(p + 4, 6) == std::string_view("Exif\0\0", 6)) {
            const std::string_view t = d.substr(p + 10, len - 8);
            const bool le = t.starts_with("II");
            if (!le && !t.starts_with("MM")) return 1;
            const auto u16 = [&](std::size_t at) -> std::optional<std::uint32_t> {
                if (at + 2 > t.size()) return std::nullopt;
                const auto a = static_cast<unsigned char>(t[at]), b = static_cast<unsigned char>(t[at + 1]);
                return le ? (std::uint32_t{b} << 8 | a) : (std::uint32_t{a} << 8 | b);
            };
            const auto u32 = [&](std::size_t at) -> std::optional<std::uint32_t> {
                const auto lo = u16(le ? at : at + 2), hi = u16(le ? at + 2 : at);
                if (!lo || !hi) return std::nullopt;
                return (*hi << 16) | *lo;
            };
            const auto ifd = u32(4);
            if (!ifd) return 1;
            const auto count = u16(*ifd);
            if (!count) return 1;
            for (std::uint32_t i = 0; i < *count && i < 512; ++i) {
                const std::size_t e = *ifd + 2 + std::size_t{i} * 12;
                const auto tag = u16(e);
                if (!tag) return 1;
                if (*tag == 0x0112) {
                    const auto v = u16(e + 8);
                    return v && *v >= 1 && *v <= 8 ? static_cast<int>(*v) : 1;
                }
            }
            return 1;
        }
        p += 2 + len;
    }
    return 1;
}

PixPtr oriented(PixPtr pix, int o) {
    if (!pix || o <= 1 || o > 8) return pix;
    switch (o) {
        case 2: return PixPtr(pixFlipLR(nullptr, pix.get()));
        case 3: return PixPtr(pixRotate180(nullptr, pix.get()));
        case 4: return PixPtr(pixFlipTB(nullptr, pix.get()));
        case 5: {   // transpose: rotate 90 clockwise, then mirror
            PixPtr r(pixRotate90(pix.get(), 1));
            return r ? PixPtr(pixFlipLR(nullptr, r.get())) : PixPtr();
        }
        case 6: return PixPtr(pixRotate90(pix.get(), 1));
        case 7: {   // transverse: rotate 90 counter-clockwise, then mirror
            PixPtr r(pixRotate90(pix.get(), -1));
            return r ? PixPtr(pixFlipLR(nullptr, r.get())) : PixPtr();
        }
        case 8: return PixPtr(pixRotate90(pix.get(), -1));
        default: return pix;
    }
}

// HEIC/HEIF through libheif (primary image, its rotation and mirroring applied), or nullptr.
PixPtr decode_heif(std::string_view data, std::size_t& w, std::size_t& h) {
    heif_context* ctx = heif_context_alloc();
    if (ctx == nullptr) return {};
    const std::unique_ptr<heif_context, decltype(&heif_context_free)> owned_ctx(ctx, &heif_context_free);
    if (heif_context_read_from_memory_without_copy(ctx, data.data(), data.size(), nullptr).code != heif_error_Ok) return {};
    heif_image_handle* handle = nullptr;
    if (heif_context_get_primary_image_handle(ctx, &handle).code != heif_error_Ok || handle == nullptr) return {};
    const std::unique_ptr<heif_image_handle, decltype(&heif_image_handle_release)> owned_handle(handle, &heif_image_handle_release);
    const int iw = heif_image_handle_get_width(handle), ih = heif_image_handle_get_height(handle);
    if (iw <= 0 || ih <= 0) return {};
    w = static_cast<std::size_t>(iw);
    h = static_cast<std::size_t>(ih);
    if (w > kMaxDecodeSide || h > kMaxDecodeSide || static_cast<std::uint64_t>(w) * h > kMaxDecodePixels) return {};
    heif_image* img = nullptr;
    if (heif_decode_image(handle, &img, heif_colorspace_RGB, heif_chroma_interleaved_RGBA, nullptr).code != heif_error_Ok ||
        img == nullptr)
        return {};
    const std::unique_ptr<heif_image, decltype(&heif_image_release)> owned_img(img, &heif_image_release);
    int stride = 0;
    const std::uint8_t* plane = heif_image_get_plane_readonly(img, heif_channel_interleaved, &stride);
    const int dw = heif_image_get_width(img, heif_channel_interleaved), dh = heif_image_get_height(img, heif_channel_interleaved);
    if (plane == nullptr || dw <= 0 || dh <= 0 || stride < dw * 4) return {};
    return pix_from_rgba(plane, static_cast<std::size_t>(stride), static_cast<std::uint32_t>(dw), static_cast<std::uint32_t>(dh));
}

// One encoded picture decoded (orientation applied only when `orient`), its stored size in w/h (also set when only
// the size is known: then nullptr, and a side below `min_side` tells "too small" from "unreadable").
PixPtr decode_any(std::string_view data, bool orient, std::size_t min_side, std::size_t& w, std::size_t& h) {
    quiet_leptonica();
    if (is_heif(data)) return decode_heif(data, w, h);
    const auto* bytes = reinterpret_cast<const l_uint8*>(data.data());   // C API boundary: Leptonica takes bytes
    l_int32 format = 0, pw = 0, ph = 0, bps = 0, spp = 0, cmap = 0;
    if (pixReadHeaderMem(bytes, data.size(), &format, &pw, &ph, &bps, &spp, &cmap) != 0 || pw <= 0 || ph <= 0) return {};
    w = static_cast<std::size_t>(pw);
    h = static_cast<std::size_t>(ph);
    if (w > kMaxDecodeSide || h > kMaxDecodeSide || static_cast<std::uint64_t>(w) * h > kMaxDecodePixels) return {};
    if (w < min_side || h < min_side) return {};   // the caller counts it as small; not decoded
    PixPtr pix(pixReadMem(bytes, data.size()));
    if (!pix) return {};
    if (static_cast<std::size_t>(pixGetWidth(pix.get())) != w || static_cast<std::size_t>(pixGetHeight(pix.get())) != h) return {};
    if (orient && format == IFF_JFIF_JPEG) pix = oriented(std::move(pix), jpeg_orientation(data));
    return pix;
}

// ---- recognition ----

struct Tess {
    TessBaseAPI* api = nullptr;
    Tess() : api(TessBaseAPICreate()) {}
    Tess(const Tess&) = delete;
    Tess& operator=(const Tess&) = delete;
    ~Tess() {
        if (api != nullptr) {
            TessBaseAPIEnd(api);
            TessBaseAPIDelete(api);
        }
    }
};

// The text of one picture drawn on white, one line per text line Tesseract finds.
bool recognise(Pix* image, std::string& out) {
    static std::once_flag once;
#if ASTRALA_WINDOWS
    std::call_once(once, [] {   // one thread: the child is short-lived (not overwritten if set, as setenv(..., 0))
        std::size_t n = 0;
        if (::getenv_s(&n, nullptr, 0, "OMP_THREAD_LIMIT") != 0 || n == 0) (void)::_putenv_s("OMP_THREAD_LIMIT", "1");
    });
#else
    std::call_once(once, [] { (void)::setenv("OMP_THREAD_LIMIT", "1", 0); });   // one thread: the child is short-lived
#endif
    Tess t;
    if (t.api == nullptr || TessBaseAPIInit3(t.api, nullptr, "eng") != 0) return false;
    #if ASTRALA_WINDOWS
    (void)TessBaseAPISetVariable(t.api, "debug_file", "NUL");
#else
    (void)TessBaseAPISetVariable(t.api, "debug_file", "/dev/null");
#endif
    TessBaseAPISetPageSegMode(t.api, kPsmAuto);
    TessBaseAPISetImage2(t.api, image);
    if (TessBaseAPIRecognize(t.api, nullptr) != 0) return false;
    TessResultIterator* it = TessBaseAPIGetIterator(t.api);
    if (it == nullptr) return true;   // nothing found
    do {
        char* line = TessResultIteratorGetUTF8Text(it, kLevelTextLine);
        if (line == nullptr) continue;
        const std::string_view s = text::trim(std::string_view(line));
        if (!s.empty()) {
            out.append(s);
            out.push_back('\n');
        }
        TessDeleteText(line);
    } while (TessResultIteratorNext(it, kLevelTextLine) != 0);
    TessResultIteratorDelete(it);
    return true;
}

// Small pictures are read at twice their size (as on macOS), the longer side at most 8000 pixels.
bool read_text(Pix* raw, std::string& out) {
    PixPtr flat = flatten_on_white(raw);
    if (!flat) return false;
    const double w0 = pixGetWidth(flat.get()), h0 = pixGetHeight(flat.get());
    double scale = std::max(w0, h0) < 1200 ? 2.0 : 1.0;
    if (std::max(w0, h0) * scale > 8000) scale = 8000 / std::max(w0, h0);
    PixPtr big = scaled(flat.get(), scale);
    if (!big) return false;
    return recognise(big.get(), out);
}

// ---- PDF ----

using PdfDoc = std::unique_ptr<PopplerDocument, GObjectUnref>;

struct OpenedPdf {
    std::unique_ptr<GBytes, GBytesUnref> bytes;
    PdfDoc doc;
};

Result<OpenedPdf> open_pdf(std::string_view data) {
    OpenedPdf o;
    o.bytes.reset(g_bytes_new(data.data(), data.size()));
    GError* raw_error = nullptr;
    // No password given: Poppler tries the empty user password (as CGPDFDocumentUnlockWithPassword(doc, "")).
    o.doc.reset(poppler_document_new_from_bytes(o.bytes.get(), nullptr, &raw_error));
    const std::unique_ptr<GError, GErrorFree> error(raw_error);
    if (!o.doc) {
        if (error && error->domain == POPPLER_ERROR && error->code == POPPLER_ERROR_ENCRYPTED)
            return fail("damaged", "The PDF is password protected.", 422);
        return fail("damaged", "The PDF could not be read.", 422);
    }
    return o;
}

// A scanned PDF: each page drawn at about 200 dpi (the longer side at most kOcrPageMaxPixels) on white and read.
Result<std::string> ocr_pdf(std::string_view data) {
    if (data.size() > kOcrMaxImageBytes) return fail("damaged", "The PDF is larger than 20 MB.", 422);
    auto pdf = open_pdf(data);
    if (!pdf) return std::unexpected(pdf.error());
    std::string out;
    std::size_t total = 0;
    bool any_page = false;
    const int count = std::max(0, poppler_document_get_n_pages(pdf->doc.get()));
    const std::size_t pages = std::min<std::size_t>(static_cast<std::size_t>(count), kOcrMaxPdfPages);
    for (std::size_t n = 1; n <= pages && total < kOcrMaxChars; ++n) {
        const std::unique_ptr<PopplerPage, GObjectUnref> page(poppler_document_get_page(pdf->doc.get(), static_cast<int>(n - 1)));
        if (!page) continue;
        double pw = 0, ph = 0;
        poppler_page_get_size(page.get(), &pw, &ph);
        if (pw < 1 || ph < 1) continue;
        double scale = 200.0 / 72.0;
        const double longest = std::max(pw, ph) * scale;
        if (longest > kOcrPageMaxPixels) scale *= kOcrPageMaxPixels / longest;
        const auto w = static_cast<int>(pw * scale), h = static_cast<int>(ph * scale);
        if (w <= 0 || h <= 0) continue;
        const Surface surface(cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h));
        if (cairo_surface_status(surface.get()) != CAIRO_STATUS_SUCCESS) continue;
        {
            const std::unique_ptr<cairo_t, CairoFree> cr(cairo_create(surface.get()));
            cairo_set_source_rgb(cr.get(), 1, 1, 1);
            cairo_paint(cr.get());
            cairo_scale(cr.get(), scale, scale);
            poppler_page_render(page.get(), cr.get());
        }
        PixPtr pix = pix_from_surface_on_white(surface.get());
        if (!pix) continue;
        std::string t;
        if (!recognise(pix.get(), t)) continue;
        any_page = true;
        const std::string_view s = text::trim(t);
        if (s.empty()) continue;
        out += std::format("{}[page {}]\n{}", out.empty() ? "" : "\n\n", n, s);
        total += s.size();
    }
    if (!any_page) return fail("damaged", "The PDF could not be read.", 422);
    return out;
}

struct Found {
    std::string name;
    std::string encoded;   // an encoded picture, or
    PixPtr image;          // pixels taken from a PDF page
    std::size_t width = 0, height = 0;
};

Result<std::vector<Found>> pdf_pictures(std::string_view data, std::size_t& found, std::size_t& small) {
    auto pdf = open_pdf(data);
    if (!pdf) return std::unexpected(pdf.error());
    std::vector<Found> out;
    std::set<std::size_t> seen;   // the same picture on several pages: once (by its pixels)
    const int count = std::max(0, poppler_document_get_n_pages(pdf->doc.get()));
    const std::size_t pages = std::min<std::size_t>(static_cast<std::size_t>(count), 500);
    for (std::size_t p = 1; p <= pages && out.size() < 60; ++p) {
        const std::unique_ptr<PopplerPage, GObjectUnref> page(poppler_document_get_page(pdf->doc.get(), static_cast<int>(p - 1)));
        if (!page) continue;
        GList* mapping = poppler_page_get_image_mapping(page.get());
        std::size_t on_page = 0;
        for (GList* l = mapping; l != nullptr && out.size() < 60; l = l->next) {
            const auto* m = static_cast<const PopplerImageMapping*>(l->data);
            if (m == nullptr) continue;
            const Surface s(poppler_page_get_image(page.get(), m->image_id));
            if (!s || cairo_surface_status(s.get()) != CAIRO_STATUS_SUCCESS) continue;
            const int w = cairo_image_surface_get_width(s.get()), h = cairo_image_surface_get_height(s.get());
            cairo_surface_flush(s.get());
            const unsigned char* px = cairo_image_surface_get_data(s.get());
            const int stride = cairo_image_surface_get_stride(s.get());
            if (px == nullptr || stride <= 0 || w <= 0 || h <= 0) continue;
            // C API boundary: cairo's pixel rows as bytes, hashed to see the same picture only once
            const std::string_view all(reinterpret_cast<const char*>(px), static_cast<std::size_t>(stride) * static_cast<std::size_t>(h));
            if (!seen.insert(std::hash<std::string_view>{}(all) ^ (static_cast<std::size_t>(w) << 20)).second) continue;
            ++found;
            if (w < static_cast<int>(kPictureMinSide) || h < static_cast<int>(kPictureMinSide) || w > 20000 || h > 20000) {
                ++small;
                continue;
            }
            Found f;
            f.name = std::format("page {} picture {}", p, ++on_page);
            f.width = static_cast<std::size_t>(w);
            f.height = static_cast<std::size_t>(h);
            f.image = pix_from_surface_on_white(s.get());
            if (f.image) out.push_back(std::move(f));
        }
        poppler_page_free_image_mapping(mapping);
    }
    return out;
}

std::string to_jpeg(Pix* raw) {
    PixPtr flat = flatten_on_white(raw);
    if (!flat) return {};
    const double longest = std::max(pixGetWidth(flat.get()), pixGetHeight(flat.get()));
    PixPtr small = scaled(flat.get(), longest > kPictureSeePixels ? kPictureSeePixels / longest : 1.0);
    if (!small) return {};
    l_uint8* data = nullptr;
    size_t size = 0;
    if (pixWriteMemJpeg(&data, &size, small.get(), 85, 0) != 0 || data == nullptr) return {};
    std::string out(reinterpret_cast<const char*>(data), size);   // C API boundary: Leptonica's byte buffer
    lept_free(data);
    return out;
}

}   // namespace

Result<std::string> ocr_image(std::string_view data) {
    if (data.starts_with("%PDF-")) return ocr_pdf(data);
    if (data.size() > kOcrMaxImageBytes) return fail("damaged", "The image is larger than 20 MB.", 422);
    if (!is_image(data)) return fail("unsupported", "This is not an image format that can be read.", 415);
    std::string out;
    std::size_t w = 0, h = 0;
    PixPtr raw = decode_any(data, false, 1, w, h);
    const bool ok = raw && read_text(raw.get(), out);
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
        if (rep.items.size() >= cap) continue;
        PixPtr img = std::move(f.image);
        std::size_t w = f.width, h = f.height;
        if (!img) {
            if (!hashes.insert(std::hash<std::string_view>{}(f.encoded)).second) continue;
            img = decode_any(f.encoded, true, kPictureMinSide, w, h);
            if (!img) {
                if (w > 0 && h > 0 && (w < kPictureMinSide || h < kPictureMinSide)) ++rep.small;
                else ++rep.unreadable;
                continue;
            }
            // At most the size the picture is used at (1568 px to see, 4000 px to read), as ImageIO's thumbnail.
            const double max_side = see ? kPictureSeePixels : 4000;
            const double longest = std::max(pixGetWidth(img.get()), pixGetHeight(img.get()));
            if (longest > max_side) {
                img = scaled(img.get(), max_side / longest);
                if (!img) {
                    ++rep.unreadable;
                    continue;
                }
            }
        }
        PictureItem item;
        item.name = f.name;
        item.width = w;
        item.height = h;
        if (see) {
            item.jpeg = to_jpeg(img.get());
            if (item.jpeg.empty()) ++rep.unreadable;
            else rep.items.push_back(std::move(item));
        } else {
            std::string t;
            if (read_text(img.get(), t)) {
                item.text = std::string(text::trim(t));
                rep.items.push_back(std::move(item));
            } else {
                ++rep.unreadable;
            }
        }
    }
    return rep;
}

}   // namespace astrala::feat_knowledge
