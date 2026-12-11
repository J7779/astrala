// Private readers of the docs library for the formats beyond extract.py's list, so that every kind of file a chat can
// be given has a way in:
//   - OLE compound files (MS-CFB): Word 97-2003 .doc (piece table), Excel 97-2003 .xls (BIFF8, BIFF5 strings),
//     PowerPoint 97-2003 .ppt (slide text and notes), Outlook .msg (headers, body, attachments); pictures are carved
//     out of every stream (PNG, JPEG);
//   - OpenDocument (.odt .ods .odp .odg) content.xml, pictures under Pictures/;
//   - iWork 2013+ (.pages .numbers .key): Snappy-compressed IWA protobuf archives (text storages, table strings), the
//     preview picture and the pictures under Data/; iWork '09 index.xml;
//   - SQLite databases (opened from memory, read-only, defensive, time-bounded): tables, schemas and the first rows;
//   - archives through the system libarchive (7z, RAR, tar, gzip, bzip2, xz, ISO 9660, xar, cpio, cab) and ZIP
//     through ZipReader: the members are handed back to the caller, which reads each like an upload;
//   - any other binary file: what it is (Mach-O, ELF, PE, Java class, WebAssembly, font, ...) and its readable strings.
// Every reader is bounded (sizes, counts, loops, depth) and treats its input as hostile.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"
#include "astrala/docs/extract.hpp"

namespace astrala::docs::more {

inline constexpr std::size_t kMaxPictures = 40;                     // pictures handed back per file
inline constexpr std::size_t kMaxPictureBytes = 10u * 1024 * 1024;  // one picture
inline constexpr std::size_t kMaxPicturesTotal = 30u * 1024 * 1024; // all pictures of one file
inline constexpr std::size_t kMinPictureBytes = 1024;               // smaller ones are bullets and icons
inline constexpr std::size_t kMaxMembers = 2000;                    // archive members looked at
inline constexpr std::size_t kMaxMemberBytes = 40u * 1024 * 1024;   // one archive member, decompressed
inline constexpr std::size_t kMaxArchiveBytes = 120u * 1024 * 1024; // all members of one archive, decompressed

// Collects pictures within the caps above (duplicates and tiny ones dropped).
class PictureSink {
public:
    explicit PictureSink(std::vector<ExtractedPicture>& out) : out_(out) {}
    // True when the picture was kept.
    bool add(std::string name, std::string data);
    [[nodiscard]] bool full() const noexcept { return out_.size() >= kMaxPictures || bytes_ >= kMaxPicturesTotal; }

private:
    std::vector<ExtractedPicture>& out_;
    std::size_t bytes_ = 0;
    std::vector<std::size_t> hashes_;
};

// UTF-16LE bytes as UTF-8 (unpaired surrogates become U+FFFD; an odd last byte is dropped).
[[nodiscard]] std::string utf16le(std::string_view bytes);
// Little-endian integers at an offset, 0 when out of range.
[[nodiscard]] std::uint16_t le16(std::string_view d, std::size_t at) noexcept;
[[nodiscard]] std::uint32_t le32(std::string_view d, std::size_t at) noexcept;
[[nodiscard]] std::uint64_t le64(std::string_view d, std::size_t at) noexcept;

// True for file names whose extension names a raster picture format ImageIO reads.
[[nodiscard]] bool picture_name(std::string_view name);
// The PNG and JPEG pictures inside a blob (an OLE stream, a PowerPoint "Pictures" stream).
void carve_pictures(std::string_view blob, std::string_view label, PictureSink& sink);
// Pictures embedded in RTF (\\pict groups with \\pngblip or \\jpegblip data, hex or \\bin).
void rtf_pictures(std::string_view rtf, PictureSink& sink);
// Pictures embedded in HTML or Markdown as data: URIs (base64 PNG, JPEG, GIF, WebP, BMP, TIFF).
void html_pictures(std::string_view html, PictureSink& sink);
// The text with each base64 data: URI shortened to "data:…" (the pictures themselves go through html_pictures).
[[nodiscard]] std::string strip_data_uris(std::string_view text);

struct Doc {
    std::string kind;    // doc xls ppt msg odt ods odp odg pages numbers key sqlite binary
    std::string text;
    std::optional<std::size_t> pages, slides;
    std::optional<std::vector<std::string>> sheets;
    std::string title, date;
    struct Member {
        std::string name;
        std::string data;
    };
    std::vector<Member> members;   // attachments of a .msg, read by the caller like archive members
};

// ---- OLE compound files
[[nodiscard]] bool is_cfb(std::string_view data) noexcept;
// .doc .xls .ppt .msg by their streams (the extension only breaks ties). Errors: "damaged", "unsupported" (an OLE
// file of another kind with no readable text), "locked" (password-protected).
[[nodiscard]] Result<Doc> cfb_document(std::string_view data, std::string_view ext, PictureSink& pictures);

// ---- ZIP-based formats (the archive already opened by the caller)
[[nodiscard]] bool is_odf(const ZipReader& z);
[[nodiscard]] bool is_iwork(const ZipReader& z);
[[nodiscard]] Result<Doc> odf_document(ZipReader& z, std::string_view ext, const XmlLimits& xml, PictureSink& pictures);
[[nodiscard]] Result<Doc> iwork_document(ZipReader& z, std::string_view ext, const XmlLimits& xml, PictureSink& pictures);
// Pictures stored as members whose names start with one of the prefixes (all picture members when empty).
void zip_pictures(ZipReader& z, std::initializer_list<std::string_view> prefixes, PictureSink& pictures);

// ---- SQLite
[[nodiscard]] bool is_sqlite(std::string_view data) noexcept;
[[nodiscard]] Result<Doc> sqlite_document(std::string_view data, std::size_t max_chars);

// ---- archives
// True when libarchive recognises the data as an archive or a compressed file (not ZIP, which the caller reads).
[[nodiscard]] bool is_archive(std::string_view data, std::string_view ext) noexcept;
struct MemberSkip {
    std::string name;
    std::string why;
};
// Calls each(name, bytes) for every regular file member (directories, links and devices skipped), within the
// caps; each() returns false to stop. Members that cannot be read are reported in skipped.
[[nodiscard]] Status for_each_member(std::string_view data, std::string_view archive_name,
                                     const std::function<bool(std::string_view, std::string&&)>& each,
                                     std::vector<MemberSkip>& skipped, std::size_t& total);
[[nodiscard]] Status for_each_zip_member(ZipReader& z, const std::function<bool(std::string_view, std::string&&)>& each,
                                         std::vector<MemberSkip>& skipped);

// ---- anything else
// What a binary file is ("a 64-bit Mach-O program", "a TrueType font", ...), or "" when unknown.
[[nodiscard]] std::string binary_kind(std::string_view data, std::string_view ext);
// The readable text strings of a binary file (ASCII and UTF-16LE runs of at least 6 characters), with a header that
// says what the file is; nullopt when there are almost none.
[[nodiscard]] std::optional<Doc> binary_strings(std::string_view data, std::string_view ext, std::size_t max_chars);

}   // namespace astrala::docs::more
