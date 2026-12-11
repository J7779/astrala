// Content sniffing. Matches astrala/media.py (sniff_image), astrala/store.py (sniff_image), astrala/audioin.py (sniff),
// astrala/audiogen.py (sniff_audio), astrala/icons.py (sniff), astrala/extract.py (_IMAGE_MAGIC gate),
// astrala/api_ollama.py (_mime). The general sniff() adds HEIC/AVIF/BMP/TIFF/PDF/HTML/GLB.
#include "detail.hpp"

#include <array>
#include <astrala/media/sniff.hpp>

namespace astrala::media {
namespace {

using detail::has_at;

constexpr std::size_t kTextHead = 1024;     // icons.sniff: data[:1024].lstrip(...)
constexpr std::size_t kSvgSearch = 8192;    // icons.sniff: re.search(rb"<svg[\s>]", data[:8192])

constexpr bool is_py_space(std::uint8_t c) noexcept {   // Python bytes.lstrip(b"\xef\xbb\xbf \t\r\n") set, minus BOM
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
constexpr bool is_re_space(std::uint8_t c) noexcept {   // \s for a bytes pattern
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
constexpr std::uint8_t lower(std::uint8_t c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<std::uint8_t>(c + 32) : c; }

// data[:1024].lstrip(b"\xef\xbb\xbf \t\r\n"): lstrip removes any of those bytes (each byte of the BOM counts).
Bytes text_head(Bytes d) noexcept {
    Bytes h = d.first(std::min(d.size(), kTextHead));
    std::size_t i = 0;
    while (i < h.size() && (is_py_space(h[i]) || h[i] == 0xEF || h[i] == 0xBB || h[i] == 0xBF)) ++i;
    return h.subspan(i);
}

bool contains_svg_tag(Bytes d) noexcept {
    const Bytes h = d.first(std::min(d.size(), kSvgSearch));
    for (std::size_t i = 0; i + 4 < h.size(); ++i) {
        if (h[i] == '<' && h[i + 1] == 's' && h[i + 2] == 'v' && h[i + 3] == 'g' && (is_re_space(h[i + 4]) || h[i + 4] == '>'))
            return true;
    }
    return false;
}

bool starts_ci(Bytes d, std::string_view lower_magic) noexcept {
    if (d.size() < lower_magic.size()) return false;
    for (std::size_t i = 0; i < lower_magic.size(); ++i) {
        if (lower(d[i]) != static_cast<std::uint8_t>(lower_magic[i])) return false;
    }
    return true;
}

// WHATWG MIME Sniffing "HTML" patterns: the tag name followed by a space or '>' (case-insensitive).
bool looks_like_html(Bytes h) noexcept {
    static constexpr std::array<std::string_view, 17> tags = {
        "<!doctype html", "<html", "<head", "<script", "<iframe", "<h1", "<div", "<font", "<table",
        "<a", "<style", "<title", "<b", "<body", "<br", "<p", "<!--"};
    for (const auto t : tags) {
        if (!starts_ci(h, t)) continue;
        if (h.size() == t.size()) return true;
        const std::uint8_t next = h[t.size()];
        if (next == ' ' || next == '>' || next == '\t' || next == '\n' || next == '\r' || next == '\f') return true;
    }
    return false;
}

bool mpeg_sync_audioin(Bytes d) noexcept {   // audioin: data[0] == 0xFF and (data[1] & 0xE6) in (0xE2, 0xE4, 0xE6)
    if (d.size() < 2 || d[0] != 0xFF) return false;
    const unsigned m = d[1] & 0xE6u;
    return m == 0xE2 || m == 0xE4 || m == 0xE6;
}

Kind ftyp_kind(Bytes d) noexcept {
    if (!has_at(d, 4, "ftyp")) return Kind::unknown;
    for (const auto b : {"heic", "heix", "hevc", "hevx", "heim", "heis", "mif1", "msf1"}) {
        if (has_at(d, 8, b)) return Kind::heic;
    }
    if (has_at(d, 8, "avif") || has_at(d, 8, "avis")) return Kind::avif;
    return Kind::m4a;
}

bool plausible_bmp(Bytes d) noexcept {
    if (!has_at(d, 0, "BM")) return false;
    const auto dib = detail::le32(d, 14);
    return dib && (*dib == 12 || *dib == 40 || *dib == 52 || *dib == 56 || *dib == 64 || *dib == 108 || *dib == 124);
}

}   // namespace

std::string_view kind_name(Kind k) noexcept {
    switch (k) {
        case Kind::png: return "png";
        case Kind::jpeg: return "jpeg";
        case Kind::webp: return "webp";
        case Kind::gif: return "gif";
        case Kind::heic: return "heic";
        case Kind::avif: return "avif";
        case Kind::bmp: return "bmp";
        case Kind::tiff: return "tiff";
        case Kind::svg: return "svg";
        case Kind::html: return "html";
        case Kind::pdf: return "pdf";
        case Kind::wav: return "wav";
        case Kind::mp3: return "mp3";
        case Kind::m4a: return "m4a";
        case Kind::flac: return "flac";
        case Kind::ogg: return "ogg";
        case Kind::webm: return "webm";
        case Kind::aiff: return "aiff";
        case Kind::caf: return "caf";
        case Kind::glb: return "glb";
        case Kind::unknown: break;
    }
    return "unknown";
}

std::string_view mime_type(Kind k) noexcept {
    switch (k) {
        case Kind::png: return "image/png";
        case Kind::jpeg: return "image/jpeg";
        case Kind::webp: return "image/webp";
        case Kind::gif: return "image/gif";
        case Kind::heic: return "image/heic";
        case Kind::avif: return "image/avif";
        case Kind::bmp: return "image/bmp";
        case Kind::tiff: return "image/tiff";
        case Kind::svg: return "image/svg+xml";
        case Kind::html: return "text/html";
        case Kind::pdf: return "application/pdf";
        case Kind::wav: return "audio/wav";           // media.MEDIA_TYPES
        case Kind::mp3: return "audio/mpeg";
        case Kind::m4a: return "audio/mp4";
        case Kind::flac: return "audio/flac";
        case Kind::ogg: return "audio/ogg";
        case Kind::webm: return "video/webm";         // media.MEDIA_TYPES / videogen.WEBM_MEDIA_TYPE
        case Kind::aiff: return "audio/aiff";
        case Kind::caf: return "audio/x-caf";
        case Kind::glb: return "model/gltf-binary";   // threed.FORMATS
        case Kind::unknown: break;
    }
    return "application/octet-stream";
}

bool is_raster(Kind k) noexcept {
    return k == Kind::png || k == Kind::jpeg || k == Kind::webp || k == Kind::gif || k == Kind::heic || k == Kind::avif ||
           k == Kind::bmp || k == Kind::tiff;
}

bool is_audio_container(Kind k) noexcept {
    return k == Kind::wav || k == Kind::mp3 || k == Kind::m4a || k == Kind::flac || k == Kind::ogg || k == Kind::webm ||
           k == Kind::aiff || k == Kind::caf;
}

Kind sniff(Bytes d) noexcept {
    if (has_at(d, 0, "\x89PNG\r\n\x1a\n")) return Kind::png;
    if (has_at(d, 0, "\xff\xd8\xff")) return Kind::jpeg;
    if (has_at(d, 0, "RIFF") && has_at(d, 8, "WEBP")) return Kind::webp;
    if (has_at(d, 0, "RIFF") && has_at(d, 8, "WAVE")) return Kind::wav;
    if (has_at(d, 0, "GIF87a") || has_at(d, 0, "GIF89a")) return Kind::gif;
    if (has_at(d, 0, "glTF")) return Kind::glb;
    if (has_at(d, 0, "%PDF-")) return Kind::pdf;
    if (has_at(d, 0, "fLaC")) return Kind::flac;
    if (has_at(d, 0, "OggS")) return Kind::ogg;
    if (has_at(d, 0, "\x1a\x45\xdf\xa3")) return Kind::webm;
    if (has_at(d, 0, "FORM") && (has_at(d, 8, "AIFF") || has_at(d, 8, "AIFC"))) return Kind::aiff;
    if (has_at(d, 0, "caff")) return Kind::caf;
    if (const Kind k = ftyp_kind(d); k != Kind::unknown) return k;
    if (has_at(d, 0, std::string_view("II*\0", 4)) || has_at(d, 0, std::string_view("MM\0*", 4))) return Kind::tiff;
    if (plausible_bmp(d)) return Kind::bmp;
    if (has_at(d, 0, "ID3") || mpeg_sync_audioin(d)) return Kind::mp3;
    const Bytes h = text_head(d);
    if ((starts_ci(h, "<?xml") || starts_ci(h, "<svg") || starts_ci(h, "<!--")) && contains_svg_tag(d)) return Kind::svg;
    if (looks_like_html(h)) return Kind::html;
    return Kind::unknown;
}

std::optional<std::string_view> sniff_image_store(Bytes d) noexcept {
    if (has_at(d, 0, "\x89PNG\r\n\x1a\n")) return "png";
    if (has_at(d, 0, "\xff\xd8\xff")) return "jpeg";
    if (has_at(d, 0, "RIFF") && has_at(d, 8, "WEBP")) return "webp";
    if (has_at(d, 0, "GIF87a") || has_at(d, 0, "GIF89a")) return "gif";
    return std::nullopt;
}

std::optional<std::string_view> sniff_image_media(Bytes d) noexcept {
    if (has_at(d, 0, "\x89PNG\r\n\x1a\n")) return "png";
    if (has_at(d, 0, "\xff\xd8\xff")) return "jpg";
    if (has_at(d, 0, "RIFF") && has_at(d, 8, "WEBP")) return "webp";
    return std::nullopt;
}

std::optional<std::string_view> sniff_audio_in(Bytes d) noexcept {
    if (d.size() < 12) return std::nullopt;
    if (has_at(d, 0, "RIFF") && has_at(d, 8, "WAVE")) return "wav";
    if (has_at(d, 0, "fLaC")) return "flac";
    if (has_at(d, 0, "OggS")) return "ogg";
    if (has_at(d, 0, "FORM") && (has_at(d, 8, "AIFF") || has_at(d, 8, "AIFC"))) return "aiff";
    if (has_at(d, 0, "caff")) return "caf";
    if (has_at(d, 4, "ftyp")) return "m4a";
    if (has_at(d, 0, "ID3") || mpeg_sync_audioin(d)) return "mp3";
    if (has_at(d, 0, "\x1a\x45\xdf\xa3")) return "webm";
    return std::nullopt;
}

bool sniff_audio_any(Bytes d) noexcept {
    for (const auto m : {"RIFF", "ID3", "fLaC", "OggS", "\x1a\x45\xdf\xa3", "FORM", "caff"}) {
        if (has_at(d, 0, m)) return true;
    }
    if (has_at(d, 4, "ftyp")) return true;
    return d.size() > 2 && d[0] == 0xFF && (d[1] & 0xE0u) == 0xE0u;   // MPEG audio frame sync
}

std::optional<std::string_view> sniff_icon(Bytes d) noexcept {
    if (has_at(d, 0, "\x89PNG\r\n\x1a\n")) return "PNG";
    if (has_at(d, 0, "\xff\xd8\xff")) return "JPEG";
    if (has_at(d, 0, "RIFF") && has_at(d, 8, "WEBP")) return "WEBP";
    const Bytes h = text_head(d);
    if (has_at(h, 0, "<?xml") || has_at(h, 0, "<svg") || has_at(h, 0, "<!--")) {
        if (contains_svg_tag(d)) return "SVG";
    }
    return std::nullopt;
}

bool ocr_image_magic(Bytes d) noexcept {
    for (const auto m : {std::string_view("\x89PNG"), std::string_view("\xff\xd8\xff"), std::string_view("GIF8"),
                         std::string_view("II*\0", 4), std::string_view("MM\0*", 4), std::string_view("BM")}) {
        if (has_at(d, 0, m)) return true;
    }
    return has_at(d, 4, "ftypheic") || has_at(d, 4, "ftypheix") || has_at(d, 4, "ftypmif1") || has_at(d, 8, "WEBP");
}

std::string_view ollama_image_mime(Bytes h) noexcept {
    if (has_at(h, 0, "\xff\xd8")) return "image/jpeg";
    if (has_at(h, 0, "GIF8")) return "image/gif";
    if (has_at(h, 8, "WEBP")) return "image/webp";
    return "image/png";
}

}   // namespace astrala::media
