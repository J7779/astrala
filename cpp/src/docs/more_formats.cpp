// Shared helpers of the extra readers (pictures, UTF-16, integers), OpenDocument, iWork, SQLite, archives through
// libarchive and the strings of binary files. See more_formats.hpp.
#include "more_formats.hpp"

#include <sqlite3.h>
#include <sys/types.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <format>
#include <map>
#include <set>

#include "text_util.hpp"

// The system libarchive (/usr/lib/libarchive.2.dylib) ships without headers in the macOS SDK; these are its stable
// C entry points (libarchive 3.x, archive.h / archive_entry.h).
extern "C" {
struct archive;
struct archive_entry;
archive* archive_read_new(void);
int archive_read_support_filter_all(archive*);
int archive_read_support_format_all(archive*);
int archive_read_support_format_raw(archive*);
int archive_read_set_format_option(archive*, const char*, const char*, const char*);
int archive_read_open_memory(archive*, const void*, size_t);
int archive_read_next_header(archive*, archive_entry**);
ssize_t archive_read_data(archive*, void*, size_t);
int archive_read_data_skip(archive*);
int archive_read_free(archive*);
int archive_format(archive*);
int archive_filter_count(archive*);
int archive_filter_code(archive*, int);
const char* archive_entry_pathname_utf8(archive_entry*);
const char* archive_entry_pathname(archive_entry*);
mode_t archive_entry_filetype(archive_entry*);
int archive_entry_is_encrypted(archive_entry*);
}

namespace astrala::docs::more {

namespace {

std::unexpected<Error> damaged(std::string m) { return fail("damaged", std::move(m), 422); }

constexpr int kArchiveOk = 0, kArchiveEof = 1, kArchiveWarn = -20;
constexpr mode_t kRegular = 0100000;

std::string lower(std::string_view s) { return text::ascii_lower(s); }

std::string ext_of(std::string_view name) {
    const std::size_t slash = name.rfind('/');
    const std::string_view base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    const std::size_t dot = base.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return {};
    return lower(base.substr(dot));
}

// Natural order: "image2" before "image10".
bool natural_less(std::string_view a, std::string_view b) {
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        const bool da = a[i] >= '0' && a[i] <= '9', db = b[j] >= '0' && b[j] <= '9';
        if (da && db) {
            std::size_t ie = i, je = j;
            while (ie < a.size() && a[ie] >= '0' && a[ie] <= '9') ++ie;
            while (je < b.size() && b[je] >= '0' && b[je] <= '9') ++je;
            const std::string_view na = a.substr(i, ie - i), nb = b.substr(j, je - j);
            const std::string_view ta = na.substr(std::min(na.find_first_not_of('0'), na.size()));
            const std::string_view tb = nb.substr(std::min(nb.find_first_not_of('0'), nb.size()));
            if (ta.size() != tb.size()) return ta.size() < tb.size();
            if (ta != tb) return ta < tb;
            i = ie;
            j = je;
        } else {
            if (a[i] != b[j]) return a[i] < b[j];
            ++i;
            ++j;
        }
    }
    return a.size() - i < b.size() - j;
}

}   // namespace

// ------------------------------------------------------------------ helpers

std::uint16_t le16(std::string_view d, std::size_t at) noexcept {
    if (at > d.size() || d.size() - at < 2) return 0;
    return static_cast<std::uint16_t>(static_cast<unsigned char>(d[at]) | (static_cast<unsigned char>(d[at + 1]) << 8));
}
std::uint32_t le32(std::string_view d, std::size_t at) noexcept {
    if (at > d.size() || d.size() - at < 4) return 0;
    return static_cast<std::uint32_t>(le16(d, at)) | (static_cast<std::uint32_t>(le16(d, at + 2)) << 16);
}
std::uint64_t le64(std::string_view d, std::size_t at) noexcept {
    if (at > d.size() || d.size() - at < 8) return 0;
    return static_cast<std::uint64_t>(le32(d, at)) | (static_cast<std::uint64_t>(le32(d, at + 4)) << 32);
}

std::string utf16le(std::string_view b) {
    std::string out;
    out.reserve(b.size());
    for (std::size_t i = 0; i + 1 < b.size(); i += 2) {
        char32_t u = le16(b, i);
        if (u >= 0xD800 && u <= 0xDBFF && i + 3 < b.size()) {
            const char32_t lo = le16(b, i + 2);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            } else {
                u = text::kReplacement;
            }
        } else if (u >= 0xD800 && u <= 0xDFFF) {
            u = text::kReplacement;
        }
        if (u == 0) continue;
        text::append_utf8(out, u);
    }
    return out;
}

bool picture_name(std::string_view name) {
    static const std::set<std::string, std::less<>> kExt = {".png", ".jpg", ".jpeg", ".jpe", ".gif", ".tif", ".tiff", ".bmp",
                                                            ".heic", ".heif", ".webp", ".avif", ".jp2", ".psd", ".tga"};
    return kExt.contains(ext_of(name));
}

bool PictureSink::add(std::string name, std::string data) {
    if (full() || data.size() < kMinPictureBytes || data.size() > kMaxPictureBytes) return false;
    const std::size_t h = std::hash<std::string_view>{}(data);
    if (std::ranges::find(hashes_, h) != hashes_.end()) return false;
    hashes_.push_back(h);
    bytes_ += data.size();
    out_.push_back({std::move(name), std::move(data)});
    return true;
}

namespace {

// The end of the JPEG that starts at `at` (segments walked, so thumbnails inside APP1 do not end it early), or 0.
std::size_t jpeg_end(std::string_view s, std::size_t at) {
    std::size_t p = at + 2;
    while (p + 4 <= s.size()) {
        if (static_cast<unsigned char>(s[p]) != 0xFF) return 0;
        const auto marker = static_cast<unsigned char>(s[p + 1]);
        if (marker == 0xFF) {
            ++p;
            continue;
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            p += 2;
            continue;
        }
        if (marker == 0xD9) return p + 2;
        const std::size_t len = (static_cast<std::size_t>(static_cast<unsigned char>(s[p + 2])) << 8) | static_cast<unsigned char>(s[p + 3]);
        if (len < 2) return 0;
        p += 2 + len;
        if (marker == 0xDA) {   // entropy-coded data: ends at the first FF that is not 00 or a restart marker
            while (p + 1 < s.size()) {
                if (static_cast<unsigned char>(s[p]) == 0xFF) {
                    const auto n = static_cast<unsigned char>(s[p + 1]);
                    if (n != 0x00 && !(n >= 0xD0 && n <= 0xD7)) break;
                }
                ++p;
            }
        }
    }
    return 0;
}

}   // namespace

void carve_pictures(std::string_view s, std::string_view label, PictureSink& sink) {
    using namespace std::string_view_literals;
    std::size_t p = 0, n = 0;
    while (p < s.size() && !sink.full()) {
        const std::size_t png = s.find("\x89PNG\r\n\x1a\n"sv, p);
        const std::size_t jpg = s.find("\xff\xd8\xff"sv, p);
        const std::size_t at = std::min(png, jpg);
        if (at == std::string_view::npos) break;
        std::size_t end = 0;
        if (at == png) {
            const std::size_t iend = s.find("IEND"sv, at);
            if (iend != std::string_view::npos && iend + 8 <= s.size()) end = iend + 8;
        } else {
            end = jpeg_end(s, at);
        }
        if (end > at) {
            sink.add(std::format("{} picture {}", label, ++n), std::string(s.substr(at, end - at)));
            p = end;
        } else {
            p = at + 3;
        }
    }
}

void zip_pictures(ZipReader& z, std::initializer_list<std::string_view> prefixes, PictureSink& sink) {
    std::vector<const ZipEntry*> list;
    for (const auto& e : z.entries()) {
        if (e.is_dir || !picture_name(e.name) || e.uncompressed_size < kMinPictureBytes || e.uncompressed_size > kMaxPictureBytes) continue;
        bool ok = prefixes.size() == 0;
        for (const auto pre : prefixes) ok = ok || e.name.starts_with(pre);
        if (ok) list.push_back(&e);
    }
    std::ranges::sort(list, [](const ZipEntry* a, const ZipEntry* b) { return natural_less(a->name, b->name); });
    for (const ZipEntry* e : list) {
        if (sink.full()) break;
        if (auto data = z.read(*e)) sink.add(e->name, std::move(*data));
    }
}

// ------------------------------------------------------------------ OpenDocument

bool is_odf(const ZipReader& z) {
    return z.find("content.xml") != nullptr && (z.find("mimetype") != nullptr || z.find("META-INF/manifest.xml") != nullptr);
}

namespace {

void odf_walk(const XmlNode& n, std::string& out, Doc& doc, std::vector<std::string>& sheets, int depth) {
    if (depth > 200) return;
    if (n.is_text) {
        out += n.text;
        return;
    }
    const std::string_view name = n.name;
    if (name == "s") {
        const std::size_t c = std::min<std::size_t>(n.attr_any_ns("c") ? std::strtoul(std::string(*n.attr_any_ns("c")).c_str(), nullptr, 10) : 1, 100);
        out.append(std::max<std::size_t>(c, 1), ' ');
        return;
    }
    if (name == "tab") { out.push_back('\t'); return; }
    if (name == "line-break") { out.push_back('\n'); return; }
    if (name == "annotation" || name == "tracked-changes" || name == "forms" || name == "sequence-decls") return;
    if (name == "page") {   // a drawing / presentation page
        doc.slides = doc.slides.value_or(0) + 1;
        out += std::format("{}[slide {}]\n", out.empty() ? "" : "\n\n", *doc.slides);
    }
    if (name == "table" && n.ns.find("table") != std::string::npos && doc.kind == "ods") {
        const std::string sheet(n.attr_any_ns("name").value_or("Table"));
        sheets.push_back(sheet);
        out += std::format("{}[Sheet: {}]\n", out.empty() || out.ends_with('\n') ? "" : "\n", sheet);
    }
    if (name == "table-row") {
        std::string row;
        std::size_t pending_tabs = 0;
        for (const auto& cell : n.children) {
            if (cell.is_text || (cell.name != "table-cell" && cell.name != "covered-table-cell")) continue;
            std::string v;
            for (const auto& ch : cell.children) {
                if (!v.empty() && !ch.is_text && ch.name == "p") v.push_back(' ');
                std::string part;
                odf_walk(ch, part, doc, sheets, depth + 1);
                v += part;
            }
            const std::size_t rep = std::min<std::size_t>(
                cell.attr_any_ns("number-columns-repeated") ? std::strtoul(std::string(*cell.attr_any_ns("number-columns-repeated")).c_str(), nullptr, 10) : 1, 64);
            for (std::size_t k = 0; k < std::max<std::size_t>(rep, 1); ++k) {
                if (v.empty()) {
                    ++pending_tabs;
                    continue;
                }
                if (!row.empty() || pending_tabs > 0) row.append(pending_tabs + (row.empty() ? 0 : 1), '\t');
                pending_tabs = 0;
                row += std::string(text::py_strip(text::replace_all(v, "\n", " ")));
            }
        }
        if (row.empty()) return;
        const std::size_t rep = std::min<std::size_t>(
            n.attr_any_ns("number-rows-repeated") ? std::strtoul(std::string(*n.attr_any_ns("number-rows-repeated")).c_str(), nullptr, 10) : 1, 100);
        for (std::size_t k = 0; k < std::max<std::size_t>(rep, 1); ++k) out += row + "\n";
        return;
    }
    for (const auto& c : n.children) odf_walk(c, out, doc, sheets, depth + 1);
    if (name == "p" || name == "h" || name == "list-item") {
        if (!out.ends_with('\n')) out.push_back('\n');
    }
}

}   // namespace

Result<Doc> odf_document(ZipReader& z, std::string_view ext, const XmlLimits& xml, PictureSink& pictures) {
    const ZipEntry* e = z.find("content.xml");
    if (e == nullptr) return damaged("The OpenDocument file has no content.");
    auto raw = z.read(*e);
    if (!raw) return damaged("The OpenDocument file could not be unpacked.");
    auto root = parse_xml(as_bytes(*raw), xml);
    if (!root) return damaged("The OpenDocument file could not be read (ParseError).");
    Doc doc;
    std::string mime;
    if (const ZipEntry* m = z.find("mimetype")) {
        if (auto mt = z.read(*m)) mime = *mt;
    }
    doc.kind = mime.find("spreadsheet") != std::string::npos    ? "ods"
               : mime.find("presentation") != std::string::npos ? "odp"
               : mime.find("graphics") != std::string::npos     ? "odg"
               : mime.find("text") != std::string::npos         ? "odt"
               : ext.size() > 1                                 ? std::string(ext.substr(1))
                                                                : "odt";
    std::vector<std::string> sheets;
    const XmlNode* body = &*root;
    xml_iter(*root, [&](const XmlNode& n) {
        if (!n.is_text && n.name == "body" && body == &*root) body = &n;
    });
    odf_walk(*body, doc.text, doc, sheets, 0);
    if (doc.kind == "ods") doc.sheets = std::move(sheets);
    if (const ZipEntry* m = z.find("meta.xml")) {
        if (auto mr = z.read(*m)) {
            if (auto mx = parse_xml(as_bytes(*mr), xml)) {
                xml_iter(*mx, [&](const XmlNode& n) {
                    if (!n.is_text && n.name == "title" && doc.title.empty()) {
                        for (const auto& c : n.children)
                            if (c.is_text) doc.title += c.text;
                    }
                });
            }
        }
    }
    zip_pictures(z, {"Pictures/", "media/"}, pictures);
    return doc;
}

// ------------------------------------------------------------------ iWork

bool is_iwork(const ZipReader& z) {
    if (z.find("Index/Document.iwa") != nullptr || z.find("Index.zip") != nullptr) return true;
    return z.find("index.xml") != nullptr || z.find("index.apxl") != nullptr || z.find("index.xml.gz") != nullptr;
}

namespace {

constexpr std::size_t kMaxIwaBytes = 120u * 1024 * 1024;

// Raw Snappy block (no framing), appended to out within the cap.
bool snappy(std::string_view in, std::string& out, std::size_t cap) {
    std::size_t p = 0, ulen = 0;
    for (unsigned shift = 0; p < in.size() && shift < 35; shift += 7) {
        const auto b = static_cast<unsigned char>(in[p++]);
        ulen |= static_cast<std::size_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) break;
    }
    if (ulen > cap || out.size() + ulen > cap) return false;
    const std::size_t base = out.size(), target = base + ulen;
    while (p < in.size() && out.size() < target) {
        const auto tag = static_cast<unsigned char>(in[p++]);
        const unsigned type = tag & 3u;
        if (type == 0) {
            std::size_t len = (tag >> 2) + 1u;
            if ((tag >> 2) >= 60) {
                const std::size_t nb = (tag >> 2) - 59u;
                if (p + nb > in.size()) return false;
                len = 0;
                for (std::size_t k = 0; k < nb; ++k) len |= static_cast<std::size_t>(static_cast<unsigned char>(in[p + k])) << (8 * k);
                len += 1;
                p += nb;
            }
            if (p + len > in.size() || out.size() + len > target) return false;
            out.append(in.substr(p, len));
            p += len;
            continue;
        }
        std::size_t len = 0, off = 0;
        if (type == 1) {
            if (p >= in.size()) return false;
            len = ((tag >> 2) & 7u) + 4u;
            off = (static_cast<std::size_t>(tag >> 5) << 8) | static_cast<unsigned char>(in[p++]);
        } else if (type == 2) {
            if (p + 2 > in.size()) return false;
            len = (tag >> 2) + 1u;
            off = le16(in, p);
            p += 2;
        } else {
            if (p + 4 > in.size()) return false;
            len = (tag >> 2) + 1u;
            off = le32(in, p);
            p += 4;
        }
        if (off == 0 || off > out.size() - base || out.size() + len > target) return false;
        const std::size_t from = out.size() - off;
        for (std::size_t k = 0; k < len; ++k) out.push_back(out[from + k]);
    }
    return out.size() == target;
}

bool iwa_decompress(std::string_view in, std::string& out, std::size_t cap) {
    std::size_t p = 0;
    while (p + 4 <= in.size()) {
        if (in[p] != 0) return false;
        const std::size_t len = static_cast<std::size_t>(static_cast<unsigned char>(in[p + 1])) |
                                (static_cast<std::size_t>(static_cast<unsigned char>(in[p + 2])) << 8) |
                                (static_cast<std::size_t>(static_cast<unsigned char>(in[p + 3])) << 16);
        p += 4;
        if (p + len > in.size()) return false;
        if (!snappy(in.substr(p, len), out, cap)) return false;
        p += len;
    }
    return true;
}

struct PbField {
    std::uint32_t num = 0;
    unsigned wire = 0;
    std::uint64_t value = 0;
    std::string_view bytes;
};

bool varint(std::string_view d, std::size_t& p, std::uint64_t& v) {
    v = 0;
    for (unsigned shift = 0; shift < 64; shift += 7) {
        if (p >= d.size()) return false;
        const auto b = static_cast<unsigned char>(d[p++]);
        v |= static_cast<std::uint64_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return true;
    }
    return false;
}

std::optional<std::vector<PbField>> pb_fields(std::string_view d) {
    std::vector<PbField> out;
    std::size_t p = 0;
    while (p < d.size()) {
        std::uint64_t key = 0;
        if (!varint(d, p, key)) return std::nullopt;
        PbField f;
        f.num = static_cast<std::uint32_t>(key >> 3);
        f.wire = static_cast<unsigned>(key & 7);
        if (f.num == 0) return std::nullopt;
        switch (f.wire) {
        case 0: if (!varint(d, p, f.value)) return std::nullopt; break;
        case 1: if (p + 8 > d.size()) return std::nullopt; p += 8; break;
        case 5: if (p + 4 > d.size()) return std::nullopt; p += 4; break;
        case 2: {
            std::uint64_t len = 0;
            if (!varint(d, p, len) || len > d.size() - p) return std::nullopt;
            f.bytes = d.substr(p, static_cast<std::size_t>(len));
            p += static_cast<std::size_t>(len);
            break;
        }
        default: return std::nullopt;
        }
        out.push_back(f);
    }
    return out;
}

// Text of an IWA object stream: TSWP storages (types 2001 and 2005, field 3) and Numbers' string lists
// (TST.TableDataList 6005: entries field 3, their string field 3, when the list holds strings).
void iwa_text(std::string_view d, std::vector<std::string>& out) {
    std::size_t p = 0;
    while (p < d.size() && out.size() < 500'000) {
        std::uint64_t info_len = 0;
        if (!varint(d, p, info_len) || info_len > d.size() - p) return;
        auto info = pb_fields(d.substr(p, static_cast<std::size_t>(info_len)));
        p += static_cast<std::size_t>(info_len);
        if (!info) return;
        for (const auto& f : *info) {
            if (f.num != 2 || f.wire != 2) continue;   // MessageInfo
            auto mi = pb_fields(f.bytes);
            if (!mi) return;
            std::uint64_t type = 0, length = 0;
            for (const auto& g : *mi) {
                if (g.num == 1 && g.wire == 0) type = g.value;
                if (g.num == 3 && g.wire == 0) length = g.value;
            }
            if (length > d.size() - p) return;
            const std::string_view payload = d.substr(p, static_cast<std::size_t>(length));
            p += static_cast<std::size_t>(length);
            if (type == 2001 || type == 2005) {
                if (auto msg = pb_fields(payload)) {
                    for (const auto& g : *msg)
                        if (g.num == 3 && g.wire == 2 && !g.bytes.empty()) out.emplace_back(g.bytes);
                }
            } else if (type == 6005) {
                if (auto msg = pb_fields(payload)) {
                    std::uint64_t list_type = 0;
                    for (const auto& g : *msg)
                        if (g.num == 1 && g.wire == 0) list_type = g.value;
                    if (list_type != 1) continue;
                    for (const auto& g : *msg) {
                        if (g.num != 3 || g.wire != 2) continue;
                        if (auto entry = pb_fields(g.bytes)) {
                            for (const auto& h : *entry)
                                if (h.num == 3 && h.wire == 2 && !h.bytes.empty()) out.emplace_back(h.bytes);
                        }
                    }
                }
            }
        }
    }
}

std::string clean_iwork_text(std::string_view s) {
    std::string out;
    std::size_t i = 0;
    while (i < s.size()) {
        const char32_t cp = text::next_code_point(s, i);
        if (cp == 0xFFFC || cp == 0xFFFD) continue;   // object anchors
        if (cp == 0x2028 || cp == 0x2029 || cp == 0x0B || cp == '\r') {
            out.push_back('\n');
            continue;
        }
        if (cp < 0x20 && cp != '\n' && cp != '\t') continue;
        text::append_utf8(out, cp);
    }
    return out;
}

}   // namespace

Result<Doc> iwork_document(ZipReader& z, std::string_view ext, const XmlLimits& xml, PictureSink& pictures) {
    Doc doc;
    doc.kind = ext == ".numbers" || ext == ".key" || ext == ".pages" ? std::string(ext.substr(1)) : "pages";
    // Some iWork versions keep the IWA files in an inner Index.zip.
    std::optional<std::string> inner_data;
    std::optional<ZipReader> inner;
    if (const ZipEntry* iz = z.find("Index.zip")) {
        inner_data = z.read(*iz).value_or("");
        if (auto r = ZipReader::open(as_bytes(*inner_data))) inner = std::move(*r);
    }
    ZipReader& idx = inner ? *inner : z;
    std::vector<const ZipEntry*> iwa;
    for (const auto& e : idx.entries()) {
        if (e.is_dir || !e.name.ends_with(".iwa")) continue;
        const std::string_view n = e.name;
        if (n.find("Stylesheet") != std::string_view::npos || n.find("MasterSlide") != std::string_view::npos ||
            n.find("Theme") != std::string_view::npos || n.find("ViewState") != std::string_view::npos ||
            n.find("Metadata") != std::string_view::npos || n.find("CalculationEngine") != std::string_view::npos)
            continue;
        iwa.push_back(&e);
    }
    std::ranges::sort(iwa, [](const ZipEntry* a, const ZipEntry* b) {
        const bool da = a->name.ends_with("/Document.iwa"), db = b->name.ends_with("/Document.iwa");
        if (da != db) return da;
        return natural_less(a->name, b->name);
    });
    std::vector<std::string> parts;
    std::size_t total = 0;
    for (const ZipEntry* e : iwa) {
        auto raw = idx.read(*e);
        if (!raw) continue;
        std::string plain;
        if (!iwa_decompress(*raw, plain, kMaxIwaBytes - std::min(total, kMaxIwaBytes))) continue;
        total += plain.size();
        iwa_text(plain, parts);
    }
    std::set<std::string> seen;
    for (const auto& p : parts) {
        std::string t = clean_iwork_text(p);
        const std::string_view v = text::py_strip(t);
        if (v.empty()) continue;
        if (doc.kind == "numbers" && !seen.insert(std::string(v)).second) continue;
        doc.text.append(v);
        doc.text += doc.kind == "pages" ? "\n\n" : "\n";
    }
    if (iwa.empty()) {   // iWork '09: an XML index (possibly gzipped is not read here)
        for (const std::string_view n : {"index.xml", "index.apxl"}) {
            const ZipEntry* e = z.find(n);
            if (e == nullptr) continue;
            auto raw = z.read(*e);
            if (!raw) continue;
            auto root = parse_xml(as_bytes(*raw), xml);
            if (!root) continue;
            xml_iter(*root, [&](const XmlNode& node) {
                if (node.is_text) doc.text += node.text;
                else if (node.name == "p" || node.name == "br" || node.name == "cell" || node.name == "t") doc.text.push_back('\n');
            });
        }
    }
    // The first page as a picture (what the document looks like; Numbers' numbers live there for a model that sees),
    // then the pictures placed in the document.
    for (const std::string_view n : {"preview.jpg", "QuickLook/Thumbnail.jpg", "QuickLook/Preview.jpg"}) {
        if (const ZipEntry* e = z.find(n)) {
            if (auto data = z.read(*e)) {
                pictures.add(std::format("{} (first page preview)", n), std::move(*data));
                break;
            }
        }
    }
    zip_pictures(z, {"Data/"}, pictures);
    return doc;
}

// ------------------------------------------------------------------ SQLite

bool is_sqlite(std::string_view data) noexcept { return data.starts_with(std::string_view("SQLite format 3\0", 16)); }

Result<Doc> sqlite_document(std::string_view data, std::size_t max_chars) {
    if (data.size() < 512) return damaged("The database file is too short to be a SQLite database.");
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return damaged("The database could not be opened.");
    }
    struct Closer {
        sqlite3* db;
        ~Closer() { sqlite3_close(db); }
    } closer{db};
    sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
    sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_TRIGGER, 0, nullptr);
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_VIEW, 0, nullptr);
    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 1'000'000);
    // sqlite3_deserialize wants a mutable buffer even read-only; it gets its own copy, freed by SQLite.
    auto* buf = static_cast<unsigned char*>(sqlite3_malloc64(data.size()));
    if (buf == nullptr) return damaged("The database is too large.");
    std::memcpy(buf, data.data(), data.size());
    if (sqlite3_deserialize(db, "main", buf, static_cast<sqlite3_int64>(data.size()), static_cast<sqlite3_int64>(data.size()),
                            SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_READONLY) != SQLITE_OK)
        return damaged("The database could not be opened.");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    sqlite3_progress_handler(db, 10000, [](void* p) -> int {
        return std::chrono::steady_clock::now() > *static_cast<const std::chrono::steady_clock::time_point*>(p) ? 1 : 0;
    }, const_cast<std::chrono::steady_clock::time_point*>(&deadline));
    auto rows_of = [&](const std::string& sql, const std::function<bool(sqlite3_stmt*)>& each) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
            sqlite3_finalize(st);
            return false;
        }
        while (sqlite3_step(st) == SQLITE_ROW)
            if (!each(st)) break;
        sqlite3_finalize(st);
        return true;
    };
    auto col_text = [](sqlite3_stmt* st, int i) -> std::string {
        switch (sqlite3_column_type(st, i)) {
        case SQLITE_NULL: return "";
        case SQLITE_BLOB: return std::format("<{} bytes of binary data>", sqlite3_column_bytes(st, i));
        default: {
            const auto* t = reinterpret_cast<const char*>(sqlite3_column_text(st, i));
            std::string v = t != nullptr ? text::utf8_replace(std::string_view(t, static_cast<std::size_t>(sqlite3_column_bytes(st, i)))) : "";
            if (text::code_points(v) > 500) v = v.substr(0, text::prefix_bytes(v, 500)) + "…";
            return text::replace_all(text::replace_all(v, "\t", " "), "\n", " ");
        }
        }
    };
    struct Table {
        std::string name, sql;
    };
    std::vector<Table> tables;
    if (!rows_of("SELECT name, sql FROM sqlite_schema WHERE type='table' AND name NOT LIKE 'sqlite_%' ORDER BY rowid", [&](sqlite3_stmt* st) {
            Table t{col_text(st, 0), sqlite3_column_text(st, 1) != nullptr ? reinterpret_cast<const char*>(sqlite3_column_text(st, 1)) : ""};
            if (!text::ascii_lower(t.sql).starts_with("create virtual")) tables.push_back(std::move(t));
            return tables.size() < 500;
        }))
        return damaged("The database could not be read (it may be damaged or encrypted).");
    Doc doc;
    doc.kind = "sqlite";
    doc.text = std::format("SQLite database with {} table{}.\n", tables.size(), tables.size() == 1 ? "" : "s");
    std::vector<std::string> names;
    for (const auto& t : tables) {
        if (text::code_points(doc.text) > max_chars) break;
        names.push_back(t.name);
        const std::string quoted = "\"" + text::replace_all(t.name, "\"", "\"\"") + "\"";
        long long count = -1;
        rows_of("SELECT count(*) FROM " + quoted, [&](sqlite3_stmt* st) {
            count = sqlite3_column_int64(st, 0);
            return false;
        });
        doc.text += std::format("\n[Table: {}]{}\n{}\n", t.name, count >= 0 ? std::format(" {} rows", count) : "", t.sql);
        bool header = false;
        std::size_t shown = 0;
        rows_of("SELECT * FROM " + quoted + " LIMIT 200", [&](sqlite3_stmt* st) {
            const int n = sqlite3_column_count(st);
            if (!header) {
                for (int i = 0; i < n; ++i) {
                    const char* c = sqlite3_column_name(st, i);
                    doc.text += std::format("{}{}", i ? "\t" : "", c != nullptr ? c : "");
                }
                doc.text.push_back('\n');
                header = true;
            }
            for (int i = 0; i < n; ++i) doc.text += (i ? "\t" : "") + col_text(st, i);
            doc.text.push_back('\n');
            ++shown;
            return text::code_points(doc.text) <= max_chars;
        });
        if (count > static_cast<long long>(shown) && shown > 0) doc.text += std::format("(first {} of {} rows)\n", shown, count);
    }
    doc.sheets = std::move(names);
    return doc;
}

// ------------------------------------------------------------------ archives

namespace {

struct Archive {
    archive* a = nullptr;
    explicit Archive(bool raw) : a(archive_read_new()) {
        if (a == nullptr) return;
        archive_read_support_filter_all(a);
        if (raw) archive_read_support_format_raw(a);
        else archive_read_support_format_all(a);
        // AppleDouble "._name" members (what macOS tar writes for extended attributes) are folded into their file's
        // metadata, as the macOS libarchive does by default, so they are not listed as files of their own.
        if (!raw) (void)archive_read_set_format_option(a, "tar", "mac-ext", "1");
    }
    ~Archive() {
        if (a != nullptr) archive_read_free(a);
    }
    Archive(const Archive&) = delete;
    Archive& operator=(const Archive&) = delete;
};

}   // namespace

bool is_archive(std::string_view data, std::string_view ext) noexcept {
    using namespace std::string_view_literals;
    if (data.starts_with("PK\x03\x04"sv) || data.starts_with("%PDF-"sv) || is_cfb(data)) return false;
    const bool magic = data.starts_with("7z\xbc\xaf\x27\x1c"sv) || data.starts_with("Rar!"sv) || data.starts_with("\x1f\x8b"sv) ||
                       data.starts_with("BZh"sv) || data.starts_with("\xfd" "7zXZ\0"sv) || data.starts_with("xar!"sv) ||
                       data.starts_with("MSCF"sv) || data.starts_with("\x28\xb5\x2f\xfd"sv) || data.starts_with("070707"sv) ||
                       data.starts_with("070701"sv) || data.starts_with("070702"sv) || data.starts_with("\x5d\0\0"sv) ||
                       (data.size() > 262 && data.substr(257, 5) == "ustar"sv) ||
                       (data.size() > 0x8006 && data.substr(0x8001, 5) == "CD001"sv);
    if (magic) return true;
    static constexpr std::string_view kExt[] = {".7z", ".rar", ".tar", ".gz", ".tgz", ".bz2", ".tbz", ".tbz2", ".xz", ".txz",
                                                ".zst", ".lzma", ".iso", ".xar", ".pkg", ".cpio", ".cab", ".lha", ".lzh"};
    return std::ranges::find(kExt, ext) != std::end(kExt);
}

Status for_each_member(std::string_view data, std::string_view archive_name,
                       const std::function<bool(std::string_view, std::string&&)>& each, std::vector<MemberSkip>& skipped,
                       std::size_t& total) {
    for (const bool raw : {false, true}) {
        Archive ar(raw);
        if (ar.a == nullptr) return fail("damaged", "The archive could not be opened.", 422);
        if (archive_read_open_memory(ar.a, data.data(), data.size()) != kArchiveOk) continue;
        std::size_t seen = 0;
        bool any = false;
        for (;;) {
            archive_entry* entry = nullptr;
            const int rc = archive_read_next_header(ar.a, &entry);
            if (rc == kArchiveEof) break;
            if (rc != kArchiveOk && rc != kArchiveWarn) {
                if (!any && !raw) break;   // not an archive of a known layout: try it as one compressed file
                if (!any) return fail("damaged", "The archive could not be read (it may be damaged or encrypted).", 422);
                skipped.push_back({"(rest of the archive)", "damaged"});
                return {};
            }
            if (raw && archive_filter_count(ar.a) <= 1) return fail("unsupported", "not an archive", 415);   // no compression either
            any = true;
            if (++seen > kMaxMembers) {
                skipped.push_back({"(more files)", std::format("only the first {} files are looked at", kMaxMembers)});
                return {};
            }
            const char* p = archive_entry_pathname_utf8(entry);
            if (p == nullptr) p = archive_entry_pathname(entry);
            std::string name = p != nullptr ? text::utf8_replace(p) : std::string("file");
            if (raw && (name.empty() || name == "data")) {   // one compressed file: its name without the compression suffix
                std::string base(archive_name);
                for (const std::string_view sfx : {".gz", ".bz2", ".xz", ".zst", ".lzma", ".z"}) {
                    if (lower(base).ends_with(sfx)) {
                        base.resize(base.size() - sfx.size());
                        break;
                    }
                }
                if (lower(base).ends_with(".tgz")) base = base.substr(0, base.size() - 4) + ".tar";
                name = base.empty() ? std::string("file") : base;
            }
            if (archive_entry_filetype(entry) != kRegular && !raw) {
                archive_read_data_skip(ar.a);
                continue;
            }
            if (archive_entry_is_encrypted(entry) > 0) {
                skipped.push_back({name, "password-protected"});
                archive_read_data_skip(ar.a);
                continue;
            }
            std::string bytes;
            char buf[65536];
            bool too_big = false, broken = false;
            for (;;) {
                const ssize_t n = archive_read_data(ar.a, buf, sizeof buf);
                if (n == 0) break;
                if (n < 0) {
                    broken = true;
                    break;
                }
                if (bytes.size() + static_cast<std::size_t>(n) > kMaxMemberBytes || total + static_cast<std::size_t>(n) > kMaxArchiveBytes) {
                    too_big = true;
                    break;
                }
                bytes.append(buf, static_cast<std::size_t>(n));
                total += static_cast<std::size_t>(n);
            }
            if (too_big) {
                skipped.push_back({name, "too large when unpacked"});
                if (total >= kMaxArchiveBytes) return {};
                archive_read_data_skip(ar.a);
                continue;
            }
            if (broken) {
                skipped.push_back({name, "damaged or password-protected"});
                continue;
            }
            if (!each(name, std::move(bytes))) return {};
        }
        if (any) return {};
    }
    return fail("damaged", "The archive could not be read (it may be damaged, encrypted or of an unknown kind).", 422);
}

Status for_each_zip_member(ZipReader& z, const std::function<bool(std::string_view, std::string&&)>& each,
                           std::vector<MemberSkip>& skipped) {
    std::size_t seen = 0;
    for (const auto& e : z.entries()) {
        if (e.is_dir) continue;
        if (e.name.starts_with("__MACOSX/") || e.name.ends_with("/.DS_Store") || e.name == ".DS_Store") continue;
        if (++seen > kMaxMembers) {
            skipped.push_back({"(more files)", std::format("only the first {} files are looked at", kMaxMembers)});
            return {};
        }
        auto data = z.read(e);
        if (!data) {
            const std::string why = data.error().code == "unsupported" ? "password-protected or compressed in an unsupported way"
                                    : data.error().code == "limit"      ? "too large when unpacked"
                                                                         : "damaged";
            skipped.push_back({e.name, why});
            if (data.error().code == "limit" && data.error().message.starts_with("The archive is too large")) return {};
            continue;
        }
        if (!each(e.name, std::move(*data))) return {};
    }
    return {};
}

// ------------------------------------------------------------------ binaries

std::string binary_kind(std::string_view d, std::string_view ext) {
    using namespace std::string_view_literals;
    if (d.starts_with("\xcf\xfa\xed\xfe"sv)) return "a 64-bit Mach-O program or library (macOS)";
    if (d.starts_with("\xce\xfa\xed\xfe"sv)) return "a 32-bit Mach-O program or library (macOS)";
    if (d.starts_with("\xca\xfe\xba\xbe"sv)) {
        const std::uint16_t major = static_cast<std::uint16_t>((static_cast<unsigned char>(d.size() > 7 ? d[6] : 0) << 8) |
                                                               static_cast<unsigned char>(d.size() > 7 ? d[7] : 0));
        return major >= 45 && major < 100 ? "a compiled Java class" : "a universal Mach-O program or library (macOS)";
    }
    if (d.starts_with("\x7f" "ELF"sv)) return "an ELF program or library (Linux)";
    if (d.starts_with("MZ"sv)) return "a Windows program or library (PE)";
    if (d.starts_with("\0asm"sv)) return "a WebAssembly module";
    if (d.starts_with("\0\x01\0\0"sv) || d.starts_with("true"sv)) return "a TrueType font";
    if (d.starts_with("OTTO"sv)) return "an OpenType font";
    if (d.starts_with("wOFF"sv) || d.starts_with("wOF2"sv)) return "a web font";
    if (d.starts_with("dex\n"sv)) return "an Android program (DEX)";
    if (d.starts_with("bplist"sv)) return "a binary property list (macOS)";
    if ((d.size() > 19 && d.substr(4, 15) == "Standard Jet DB"sv) || ext == ".mdb") return "a Microsoft Access database";
    if ((d.size() > 19 && d.substr(4, 15) == "Standard ACE DB"sv) || ext == ".accdb") return "a Microsoft Access database";
    if (d.starts_with("koly"sv) || ext == ".dmg") return "a disk image";
    if (d.starts_with("8BPS"sv)) return "a Photoshop document";
    if (d.starts_with("%!PS"sv)) return "a PostScript document";
    if (d.starts_with("fLaC"sv) || d.starts_with("ID3"sv) || d.starts_with("OggS"sv)) return "an audio file";
    if (d.size() > 12 && d.substr(4, 4) == "ftyp"sv) return "a video or audio file (MP4 / QuickTime)";
    if (d.starts_with("\x1a\x45\xdf\xa3"sv)) return "a video (Matroska / WebM)";
    if (d.starts_with("RIFF"sv) && d.size() > 12 && d.substr(8, 4) == "AVI "sv) return "a video (AVI)";
    return "";
}

std::optional<Doc> binary_strings(std::string_view d, std::string_view ext, std::size_t max_chars) {
    std::vector<std::string> found;
    std::size_t chars = 0;
    std::string run;
    auto flush = [&] {
        if (run.size() >= 6) {
            if (found.empty() || found.back() != run) {
                chars += run.size() + 1;
                found.push_back(run);
            }
        }
        run.clear();
    };
    auto printable = [](unsigned char c) { return (c >= 0x20 && c < 0x7F) || c == '\t'; };
    for (std::size_t i = 0; i < d.size() && chars < max_chars; ++i) {
        const auto c = static_cast<unsigned char>(d[i]);
        if (printable(c)) run.push_back(static_cast<char>(c));
        else flush();
    }
    flush();
    // UTF-16LE runs (Windows programs, fonts, Office streams).
    for (std::size_t start = 0; start < 2 && chars < max_chars; ++start) {
        for (std::size_t i = start; i + 1 < d.size() && chars < max_chars; i += 2) {
            const auto c = static_cast<unsigned char>(d[i]);
            if (d[i + 1] == 0 && printable(c)) run.push_back(static_cast<char>(c));
            else flush();
        }
        flush();
    }
    // Mostly noise when the "strings" are short random runs: require some words.
    std::size_t wordy = 0;
    for (const auto& s : found)
        if (s.find(' ') != std::string::npos || s.size() >= 10) ++wordy;
    if (found.size() < 3 || wordy < 2) return std::nullopt;
    Doc doc;
    doc.kind = "binary";
    std::string kind = binary_kind(d, ext);
    doc.text = std::format("This is {} ({} bytes), not a document. It cannot be read as text; the readable text strings "
                           "found in it are listed below.\n\n",
                           kind.empty() ? std::string("a binary file") : kind, d.size());
    for (const auto& s : found) {
        doc.text += s;
        doc.text.push_back('\n');
    }
    return doc;
}

}   // namespace astrala::docs::more

namespace astrala::docs::more {

namespace {

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

}   // namespace

int b64_value(char c) noexcept;

namespace {

int b64_value_impl(char c) noexcept {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

}   // namespace

int b64_value(char c) noexcept { return b64_value_impl(c); }

void rtf_pictures(std::string_view s, PictureSink& sink) {
    std::size_t p = 0, n = 0;
    while (!sink.full()) {
        const std::size_t at = s.find("\\pict", p);
        if (at == std::string_view::npos) break;
        p = at + 5;
        if (p < s.size() && std::isalpha(static_cast<unsigned char>(s[p])) != 0) continue;   // \picture..., \pictprop
        int depth = 1;
        std::string blip, hex, bin;
        std::size_t i = p;
        while (i < s.size() && depth > 0 && hex.size() < 2 * kMaxPictureBytes) {
            const char c = s[i];
            if (c == '{') {
                ++depth;
                ++i;
            } else if (c == '}') {
                --depth;
                ++i;
            } else if (c == '\\') {
                ++i;
                std::size_t w = i;
                while (w < s.size() && std::isalpha(static_cast<unsigned char>(s[w])) != 0) ++w;
                const std::string_view word = s.substr(i, w - i);
                std::size_t q = w;
                if (q < s.size() && s[q] == '-') ++q;
                std::size_t param = 0;
                while (q < s.size() && std::isdigit(static_cast<unsigned char>(s[q])) != 0) param = param * 10 + static_cast<std::size_t>(s[q++] - '0');
                if (q < s.size() && s[q] == ' ') ++q;
                if (word.empty()) q = std::min(i + 1, s.size());   // a control symbol such as \* or \'
                if (depth == 1 && (word == "pngblip" || word == "jpegblip")) blip = std::string(word);
                if (depth == 1 && word == "bin" && param > 0 && param <= kMaxPictureBytes && q + param <= s.size()) {
                    bin.assign(s.substr(q, param));
                    q += param;
                }
                i = q;
            } else {
                if (depth == 1 && hex_value(c) >= 0) hex.push_back(c);
                ++i;
            }
        }
        p = i;
        if (blip.empty()) continue;
        std::string data = bin;
        if (data.empty()) {
            data.reserve(hex.size() / 2);
            for (std::size_t k = 0; k + 1 < hex.size(); k += 2)
                data.push_back(static_cast<char>((hex_value(hex[k]) << 4) | hex_value(hex[k + 1])));
        }
        sink.add(std::format("RTF picture {}", ++n), std::move(data));
    }
}

void html_pictures(std::string_view s, PictureSink& sink) {
    std::size_t p = 0, n = 0;
    while (!sink.full()) {
        const std::size_t at = s.find("data:image/", p);
        if (at == std::string_view::npos) break;
        p = at + 11;
        const std::size_t semi = s.find(";base64,", p);
        if (semi == std::string_view::npos || semi - p > 20) continue;
        const std::string mime = lower(s.substr(p, semi - p));
        if (mime != "png" && mime != "jpeg" && mime != "jpg" && mime != "gif" && mime != "webp" && mime != "bmp" && mime != "tiff") continue;
        std::size_t i = semi + 8;
        std::string data;
        unsigned acc = 0;
        int bits = 0;
        while (i < s.size() && data.size() <= kMaxPictureBytes) {
            const char c = s[i];
            if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
                ++i;
                continue;
            }
            const int v = b64_value(c);
            if (v < 0) break;
            acc = (acc << 6) | static_cast<unsigned>(v);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                data.push_back(static_cast<char>((acc >> bits) & 0xFF));
            }
            ++i;
        }
        p = i;
        sink.add(std::format("embedded picture {}", ++n), std::move(data));
    }
}

}   // namespace astrala::docs::more

namespace astrala::docs::more {

std::string strip_data_uris(std::string_view s) {
    std::string out;
    std::size_t p = 0;
    for (;;) {
        const std::size_t at = s.find("data:", p);
        if (at == std::string_view::npos) break;
        const std::size_t b64 = s.find(";base64,", at);
        if (b64 == std::string_view::npos || b64 - at > 64) {
            out.append(s.substr(p, at + 5 - p));
            p = at + 5;
            continue;
        }
        std::size_t e = b64 + 8;
        while (e < s.size() && (b64_value(s[e]) >= 0 || s[e] == '=' || s[e] == '\n' || s[e] == '\r')) ++e;
        out.append(s.substr(p, at - p));
        out += e - b64 > 200 ? std::string(s.substr(at, b64 + 8 - at)) + "…" : std::string(s.substr(at, e - at));
        p = e;
    }
    out.append(s.substr(p));
    return out;
}

}   // namespace astrala::docs::more
