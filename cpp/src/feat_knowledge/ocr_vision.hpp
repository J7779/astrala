// Text recognition in one image with macOS Vision (astrala/extract.py ocr_image + its Swift helper: accurate level,
// language correction on, one line per observation's top candidate). Pure C++ interface over ocr_vision.mm; used
// only inside the astrala-kb-extract child process.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::feat_knowledge {

inline constexpr std::size_t kOcrMaxImageBytes = 20u * 1024 * 1024;   // extract.MAX_IMAGE
inline constexpr std::size_t kOcrMaxChars = 200'000;                 // extract.MAX_CHARS
inline constexpr std::size_t kOcrMaxPdfPages = 40;                    // pages of a scanned PDF that are read
inline constexpr double kOcrPageMaxPixels = 2400;                     // longer side of a rendered page

// A PDF (data starting "%PDF-") is read page by page (scans; at most kOcrMaxPdfPages pages, "[page N]" headers).
// The recognised text (stripped, at most kOcrMaxChars code points). Errors: "damaged" ("The image is larger than
// 20 MB.", "The image could not be read."), "unsupported" ("This is not an image format that can be read.").
[[nodiscard]] Result<std::string> ocr_image(std::string_view data);

}   // namespace astrala::feat_knowledge

namespace astrala::feat_knowledge {

// Pictures handed to the picture batch (astrala-kb-extract --pictures): either a PDF (its embedded images are taken
// out, page by page) or a bundle: kPictureBundleMagic, then per picture a little-endian u32 name length, the name,
// a little-endian u32 data length and the data (any format ImageIO reads: PNG, JPEG, HEIC, TIFF, GIF, WebP, BMP,
// PSD, camera RAW, JPEG 2000, ...).
inline constexpr std::string_view kPictureBundleMagic = "ASTRALA-PICTURES-1\n";
inline constexpr std::size_t kPictureMinSide = 48;      // smaller pictures are icons, bullets and rules
inline constexpr std::size_t kPictureSeeMax = 12;       // pictures converted for a model that sees
inline constexpr std::size_t kPictureReadMax = 30;      // pictures whose text is recognised
inline constexpr double kPictureSeePixels = 1568;       // longer side of a converted picture

struct PictureItem {
    std::string name;
    std::size_t width = 0, height = 0;   // of the original
    std::string jpeg;                    // see: the picture as JPEG (white behind transparency, at most 1568 px)
    std::string text;                    // read: the text Vision recognised in it
};
struct PictureReport {
    std::vector<PictureItem> items;
    std::size_t found = 0;        // pictures in the input
    std::size_t small = 0;        // left out as too small
    std::size_t unreadable = 0;   // formats ImageIO cannot draw (EMF, WMF, ...)
};
// see: every picture as a JPEG; read: the text in every picture (Vision). Duplicates and tiny pictures are dropped.
[[nodiscard]] Result<PictureReport> process_pictures(std::string_view input, bool see);

}   // namespace astrala::feat_knowledge
