// OLE compound files ([MS-CFB]) and the Office 97-2003 formats stored in them: Word .doc ([MS-DOC] piece table),
// Excel .xls ([MS-XLS] BIFF8 cells and shared strings, BIFF5 labels), PowerPoint .ppt ([MS-PPT] slide list text,
// slide drawings, notes) and Outlook .msg ([MS-OXMSG] properties and attachments). Every offset, length, chain and
// tree walk is bounded: the input is hostile.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <ctime>
#include <format>
#include <map>
#include <set>
#include <unordered_set>

#include "astrala/docs/html_text.hpp"
#include "more_formats.hpp"
#include "text_util.hpp"

namespace astrala::docs::more {

namespace {

std::unexpected<Error> damaged(std::string m) { return fail("damaged", std::move(m), 422); }

constexpr std::uint32_t kEnd = 0xFFFFFFFE, kFree = 0xFFFFFFFF, kNoStream = 0xFFFFFFFF;
constexpr std::size_t kMaxStream = 64u * 1024 * 1024;

// ------------------------------------------------------------------ compound file

class Cfb {
public:
    struct Entry {
        std::string name;   // UTF-8
        std::uint8_t type = 0;   // 1 storage, 2 stream, 5 root
        std::uint32_t left = kNoStream, right = kNoStream, child = kNoStream, start = 0;
        std::uint64_t size = 0;
    };

    static std::optional<Cfb> open(std::string_view d) {
        if (!is_cfb(d) || d.size() < 512) return std::nullopt;
        Cfb c;
        c.d_ = d;
        const unsigned shift = le16(d, 0x1E), mini_shift = le16(d, 0x20);
        if (shift != 9 && shift != 12) return std::nullopt;
        if (mini_shift != 6) return std::nullopt;
        c.ss_ = std::size_t{1} << shift;
        c.mini_cutoff_ = le32(d, 0x38);
        if (c.mini_cutoff_ != 4096) c.mini_cutoff_ = 4096;
        const std::size_t sectors = d.size() / c.ss_;   // upper bound on any sector id
        // FAT sector ids: 109 in the header, then the DIFAT chain.
        std::vector<std::uint32_t> fat_sectors;
        const std::uint32_t n_fat = le32(d, 0x2C);
        if (n_fat > sectors) return std::nullopt;
        for (std::size_t i = 0; i < 109 && fat_sectors.size() < n_fat; ++i) fat_sectors.push_back(le32(d, 0x4C + i * 4));
        std::uint32_t difat = le32(d, 0x44);
        std::size_t guard = 0;
        while (fat_sectors.size() < n_fat && difat < kEnd - 4 && guard++ <= sectors) {
            const std::size_t off = c.offset(difat);
            if (off == 0) return std::nullopt;
            const std::size_t per = c.ss_ / 4 - 1;
            for (std::size_t i = 0; i < per && fat_sectors.size() < n_fat; ++i) fat_sectors.push_back(le32(d, off + i * 4));
            difat = le32(d, off + per * 4);
        }
        c.fat_.reserve(fat_sectors.size() * c.ss_ / 4);
        for (const std::uint32_t s : fat_sectors) {
            const std::size_t off = c.offset(s);
            if (off == 0) return std::nullopt;
            for (std::size_t i = 0; i < c.ss_ / 4; ++i) c.fat_.push_back(le32(d, off + i * 4));
        }
        // Directory.
        auto dir = c.chain(le32(d, 0x30), SIZE_MAX);
        if (!dir) return std::nullopt;
        for (std::size_t at = 0; at + 128 <= dir->size() && c.entries_.size() < 100000; at += 128) {
            const std::string_view e(dir->data() + at, 128);
            Entry en;
            const std::size_t name_len = std::min<std::size_t>(le16(e, 0x40), 64);
            en.name = utf16le(e.substr(0, name_len >= 2 ? name_len - 2 : 0));
            en.type = static_cast<std::uint8_t>(e[0x42]);
            en.left = le32(e, 0x44);
            en.right = le32(e, 0x48);
            en.child = le32(e, 0x4C);
            en.start = le32(e, 0x74);
            en.size = shift == 9 ? le32(e, 0x78) : le64(e, 0x78);
            c.entries_.push_back(std::move(en));
        }
        if (c.entries_.empty() || c.entries_[0].type != 5) return std::nullopt;
        // Mini stream and mini FAT.
        if (auto ms = c.chain(c.entries_[0].start, static_cast<std::size_t>(std::min<std::uint64_t>(c.entries_[0].size, kMaxStream)))) c.mini_ = std::move(*ms);
        if (auto mf = c.chain(le32(d, 0x3C), SIZE_MAX)) {
            for (std::size_t i = 0; i + 4 <= mf->size(); i += 4) c.minifat_.push_back(le32(*mf, i));
        }
        return c;
    }

    [[nodiscard]] const std::vector<Entry>& entries() const noexcept { return entries_; }

    // Indexes of the children of a storage (red-black tree walk, cycles cut).
    [[nodiscard]] std::vector<std::uint32_t> children(std::uint32_t storage) const {
        std::vector<std::uint32_t> out;
        if (storage >= entries_.size()) return out;
        std::vector<std::uint32_t> todo{entries_[storage].child};
        std::unordered_set<std::uint32_t> seen;
        while (!todo.empty() && out.size() < entries_.size()) {
            const std::uint32_t i = todo.back();
            todo.pop_back();
            if (i >= entries_.size() || !seen.insert(i).second) continue;
            out.push_back(i);
            todo.push_back(entries_[i].left);
            todo.push_back(entries_[i].right);
        }
        std::ranges::sort(out, [&](std::uint32_t a, std::uint32_t b) { return entries_[a].name < entries_[b].name; });
        return out;
    }

    // The child of `storage` with this name (case-insensitive ASCII), or nullopt.
    [[nodiscard]] std::optional<std::uint32_t> child(std::uint32_t storage, std::string_view name) const {
        const std::string want = text::ascii_lower(name);
        for (const std::uint32_t i : children(storage))
            if (text::ascii_lower(entries_[i].name) == want) return i;
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::string> stream(std::uint32_t i) const {
        if (i >= entries_.size() || entries_[i].type != 2) return std::nullopt;
        const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(entries_[i].size, kMaxStream));
        if (entries_[i].size < mini_cutoff_) return mini_chain(entries_[i].start, size);
        return chain(entries_[i].start, size);
    }
    [[nodiscard]] std::optional<std::string> stream(std::string_view name) const {
        auto i = child(0, name);
        return i ? stream(*i) : std::nullopt;
    }

private:
    [[nodiscard]] std::size_t offset(std::uint32_t sector) const noexcept {
        const std::size_t off = (static_cast<std::size_t>(sector) + 1) * ss_;
        if (sector >= kEnd - 4 || off + ss_ > d_.size()) return 0;
        return off;
    }
    [[nodiscard]] std::optional<std::string> chain(std::uint32_t start, std::size_t size) const {
        std::string out;
        std::uint32_t s = start;
        std::size_t guard = 0;
        while (s != kEnd && s != kFree && out.size() < size) {
            if (guard++ > fat_.size()) return std::nullopt;   // a loop
            const std::size_t off = offset(s);
            if (off == 0 || s >= fat_.size()) {
                if (off != 0 && s >= fat_.size()) {   // the last sector of a short FAT
                    out.append(d_.substr(off, ss_));
                    break;
                }
                return std::nullopt;
            }
            out.append(d_.substr(off, ss_));
            s = fat_[s];
        }
        if (out.size() > size) out.resize(size);
        return out;
    }
    [[nodiscard]] std::optional<std::string> mini_chain(std::uint32_t start, std::size_t size) const {
        std::string out;
        std::uint32_t s = start;
        std::size_t guard = 0;
        while (s != kEnd && s != kFree && out.size() < size) {
            if (guard++ > minifat_.size() || s >= minifat_.size()) return std::nullopt;
            const std::size_t off = static_cast<std::size_t>(s) * 64;
            if (off + 64 > mini_.size()) return std::nullopt;
            out.append(mini_, off, 64);
            s = minifat_[s];
        }
        if (out.size() > size) out.resize(size);
        return out;
    }

    std::string_view d_;
    std::size_t ss_ = 512;
    std::uint32_t mini_cutoff_ = 4096;
    std::vector<std::uint32_t> fat_, minifat_;
    std::vector<Entry> entries_;
    std::string mini_;
};

// cp1252 for the "compressed" (8-bit) pieces of Word and the 8-bit strings of Excel.
std::string cp1252(std::string_view s) { return text::cp1252_to_utf8(s); }

// Control characters of Word text: paragraph and cell marks to line breaks and tabs, field codes dropped (their
// results kept), special characters dropped.
std::string clean_word_text(std::string_view utf8) {
    std::string out;
    out.reserve(utf8.size());
    std::vector<bool> fields;   // per nesting level: still in the field code
    std::size_t i = 0;
    while (i < utf8.size()) {
        const char32_t cp = text::next_code_point(utf8, i);
        if (cp == 0x13) {
            if (fields.size() < 64) fields.push_back(true);
            continue;
        }
        if (cp == 0x14) {
            if (!fields.empty()) fields.back() = false;
            continue;
        }
        if (cp == 0x15) {
            if (!fields.empty()) fields.pop_back();
            continue;
        }
        if (std::ranges::find(fields, true) != fields.end()) continue;
        switch (cp) {
        case 0x0D: case 0x0B: out.push_back('\n'); break;
        case 0x0C: out += "\n\n"; break;
        case 0x07: out.push_back('\t'); break;
        case 0x09: out.push_back('\t'); break;
        case 0x1E: out.push_back('-'); break;
        case 0xA0: out.push_back(' '); break;
        case 0xFFFC: break;   // an object anchor (picture)
        default:
            if (cp >= 0x20) text::append_utf8(out, cp);
        }
    }
    // Rows end with a cell mark followed by a row mark: "\t\t\n" -> "\n".
    out = text::replace_all(out, "\t\t", "\n");
    return out;
}

// ------------------------------------------------------------------ Word

Result<std::string> word_text(const Cfb& c) {
    auto wd = c.stream("WordDocument");
    if (!wd || wd->size() < 0x200) return damaged("The Word document could not be read.");
    const std::string_view w = *wd;
    if (le16(w, 0) != 0xA5EC && le16(w, 0) != 0xA5DC) return damaged("The Word document could not be read.");
    const std::uint16_t flags = le16(w, 0x0A);
    if ((flags & 0x0100) != 0) return fail("locked", "This Word document is password-protected. Remove the password in Word and attach it again.", 422);
    const bool table1 = (flags & 0x0200) != 0;
    auto table = c.stream(table1 ? "1Table" : "0Table");
    std::string raw;
    // The FibRgFcLcb97 position: 32-byte base, csw shorts, cslw longs.
    const std::size_t csw = le16(w, 32);
    const std::size_t after_w = 34 + csw * 2;
    const std::size_t cslw = le16(w, after_w);
    const std::size_t rg = after_w + 2 + cslw * 4 + 2;
    const std::uint32_t fc_clx = le32(w, rg + 33 * 8), lcb_clx = le32(w, rg + 33 * 8 + 4);
    if (table && lcb_clx > 0 && static_cast<std::size_t>(fc_clx) + lcb_clx <= table->size()) {
        const std::string_view clx = std::string_view(*table).substr(fc_clx, lcb_clx);
        std::size_t p = 0;
        while (p < clx.size() && clx[p] == 0x01) {   // Prc: skip property modifiers
            const std::size_t cb = le16(clx, p + 1);
            p += 3 + cb;
        }
        if (p + 5 <= clx.size() && clx[p] == 0x02) {
            const std::size_t lcb = le32(clx, p + 1);
            const std::string_view plc = clx.substr(p + 5, std::min(lcb, clx.size() - p - 5));
            if (plc.size() >= 16) {
                const std::size_t n = (plc.size() - 4) / 12;
                for (std::size_t k = 0; k < n && raw.size() < kMaxStream; ++k) {
                    const std::uint32_t cp0 = le32(plc, k * 4), cp1 = le32(plc, (k + 1) * 4);
                    if (cp1 <= cp0) continue;
                    const std::size_t count = std::min<std::size_t>(cp1 - cp0, kMaxStream);
                    const std::string_view pcd = plc.substr((n + 1) * 4 + k * 8, 8);
                    const std::uint32_t fc_raw = le32(pcd, 2);
                    const bool compressed = (fc_raw & 0x40000000u) != 0;
                    const std::size_t fc = fc_raw & 0x3FFFFFFFu;
                    if (compressed) {
                        const std::size_t at = fc / 2;
                        if (at >= w.size()) continue;
                        raw += cp1252(w.substr(at, std::min(count, w.size() - at)));
                    } else {
                        if (fc >= w.size()) continue;
                        raw += utf16le(w.substr(fc, std::min(count * 2, w.size() - fc)));
                    }
                }
            }
        }
    }
    if (raw.empty()) {   // Word 6/95: text between fcMin and fcMac, 8-bit
        const std::uint32_t fc_min = le32(w, 0x18), fc_mac = le32(w, 0x1C);
        if (fc_min < fc_mac && fc_mac <= w.size()) raw = cp1252(w.substr(fc_min, fc_mac - fc_min));
    }
    return clean_word_text(raw);
}

// ------------------------------------------------------------------ Excel

std::string number_text(double v) {
    if (!std::isfinite(v)) return {};
    if (std::floor(v) == v && std::fabs(v) < 1e15) return std::format("{}", static_cast<long long>(v));
    return std::format("{}", v);
}

double rk_value(std::uint32_t rk) {
    double v = 0;
    if ((rk & 0x02) != 0) {
        v = static_cast<double>(static_cast<std::int32_t>(rk) >> 2);
    } else {
        const std::uint64_t bits = static_cast<std::uint64_t>(rk & 0xFFFFFFFCu) << 32;
        v = std::bit_cast<double>(bits);
    }
    if ((rk & 0x01) != 0) v /= 100;
    return v;
}

// A record stream with CONTINUE records glued on, remembering where each piece starts (a string that crosses into a
// CONTINUE record restarts with a fresh option byte there).
struct Glued {
    std::string data;
    std::vector<std::size_t> breaks;   // offsets in data where a CONTINUE piece starts
    [[nodiscard]] bool is_break(std::size_t at) const { return std::ranges::binary_search(breaks, at); }
    [[nodiscard]] std::size_t next_break(std::size_t at) const {
        auto it = std::ranges::upper_bound(breaks, at);
        return it == breaks.end() ? data.size() : *it;
    }
};

// XLUnicodeRichExtendedString at data[p] (BIFF8 SST entry); advances p.
std::string read_xl_string(const Glued& g, std::size_t& p, bool long_count) {
    const std::string_view d = g.data;
    std::size_t cch = long_count ? le16(d, p) : static_cast<unsigned char>(p < d.size() ? d[p] : 0);
    p += long_count ? 2 : 1;
    if (p >= d.size()) return {};
    std::uint8_t opt = static_cast<std::uint8_t>(d[p++]);
    std::size_t runs = 0, ext = 0;
    if ((opt & 0x08) != 0) { runs = le16(d, p); p += 2; }
    if ((opt & 0x04) != 0) { ext = le32(d, p); p += 4; }
    std::string out;
    while (cch > 0 && p < d.size()) {
        const bool wide = (opt & 0x01) != 0;
        const std::size_t limit = g.next_break(p);
        const std::size_t avail = (limit - p) / (wide ? 2 : 1);
        const std::size_t take = std::min(cch, avail);
        if (take == 0) {
            if (limit >= d.size()) break;
            p = limit;
            opt = static_cast<std::uint8_t>(d[p++]);   // the continued part's own option byte
            continue;
        }
        out += wide ? utf16le(d.substr(p, take * 2)) : text::latin1_to_utf8(d.substr(p, take));
        p += take * (wide ? 2 : 1);
        cch -= take;
        if (cch > 0 && p < d.size() && g.is_break(p)) opt = static_cast<std::uint8_t>(d[p++]);
    }
    p += runs * 4 + ext;
    return out;
}

// XLUnicodeString inside one record (LABEL, STRING, BOUNDSHEET name).
std::string record_string(std::string_view r, std::size_t p, bool long_count, bool biff8) {
    std::size_t cch = long_count ? le16(r, p) : static_cast<unsigned char>(p < r.size() ? r[p] : 0);
    p += long_count ? 2 : 1;
    if (!biff8) return cp1252(r.substr(std::min(p, r.size()), cch));
    if (p >= r.size()) return {};
    const bool wide = (static_cast<std::uint8_t>(r[p]) & 0x01) != 0;
    ++p;
    if (p > r.size()) return {};
    return wide ? utf16le(r.substr(p, cch * 2)) : text::latin1_to_utf8(r.substr(p, cch));
}

Result<std::string> excel_text(const Cfb& c, Doc& doc) {
    auto wb = c.stream("Workbook");
    if (!wb) wb = c.stream("Book");
    if (!wb) return damaged("The Excel workbook could not be read.");
    const std::string_view s = *wb;
    struct Sheet {
        std::string name;
        std::uint32_t offset = 0;
    };
    std::vector<Sheet> sheets;
    std::vector<std::string> sst;
    bool biff8 = true;
    // Globals: BOF version, sheets, shared strings.
    std::size_t p = 0;
    bool in_globals = true;
    while (p + 4 <= s.size() && in_globals) {
        const std::uint16_t type = le16(s, p), len = le16(s, p + 2);
        const std::string_view r = s.substr(p + 4, std::min<std::size_t>(len, s.size() - p - 4));
        const std::size_t next = p + 4 + len;
        if (type == 0x0809 && p == 0) biff8 = le16(r, 0) == 0x0600;
        else if (type == 0x002F) return fail("locked", "This Excel workbook is password-protected. Remove the password in Excel and attach it again.", 422);
        else if (type == 0x0085) sheets.push_back({record_string(r, 6, false, biff8), le32(r, 0)});
        else if (type == 0x00FC) {
            Glued g;
            g.data.assign(r.substr(std::min<std::size_t>(8, r.size())));
            std::size_t q = next;
            while (q + 4 <= s.size() && le16(s, q) == 0x003C) {
                const std::uint16_t cl = le16(s, q + 2);
                g.breaks.push_back(g.data.size());
                g.data.append(s.substr(q + 4, std::min<std::size_t>(cl, s.size() - q - 4)));
                q += 4 + cl;
            }
            const std::size_t unique = std::min<std::size_t>(le32(r, 4), 2'000'000);
            std::size_t at = 0;
            while (sst.size() < unique && at < g.data.size()) sst.push_back(read_xl_string(g, at, true));
            p = q;
            continue;
        } else if (type == 0x000A) in_globals = false;
        p = next;
    }
    std::string out;
    std::vector<std::string> names;
    for (std::size_t si = 0; si < sheets.size() && si < 1000; ++si) {
        const Sheet& sh = sheets[si];
        names.push_back(sh.name);
        std::map<std::size_t, std::map<std::size_t, std::string>> cells;
        std::size_t q = sh.offset;
        if (q + 4 > s.size() || le16(s, q) != 0x0809) continue;
        if (le16(s, q + 6) != 0x0010) continue;   // charts and macro sheets hold no cells
        std::optional<std::pair<std::size_t, std::size_t>> pending_formula;
        std::size_t guard = 0;
        q += 4 + le16(s, q + 2);
        while (q + 4 <= s.size() && guard++ < 5'000'000) {
            const std::uint16_t type = le16(s, q), len = le16(s, q + 2);
            const std::string_view r = s.substr(q + 4, std::min<std::size_t>(len, s.size() - q - 4));
            q += 4 + len;
            if (type == 0x000A) break;
            const std::size_t row = le16(r, 0), col = le16(r, 2);
            if (row >= kSheetMaxRows || col >= kSheetMaxWidth) {
                if (type != 0x0207) continue;
            }
            switch (type) {
            case 0x00FD: {   // LABELSST
                const std::uint32_t i = le32(r, 6);
                if (i < sst.size()) cells[row][col] = sst[i];
                break;
            }
            case 0x0204: case 0x0004: cells[row][col] = record_string(r, 6, true, biff8 && type == 0x0204); break;   // LABEL
            case 0x00D6: cells[row][col] = record_string(r, 6, true, biff8); break;                                  // RSTRING
            case 0x0203: cells[row][col] = number_text(std::bit_cast<double>(le64(r, 6))); break;                   // NUMBER
            case 0x027E: cells[row][col] = number_text(rk_value(le32(r, 6))); break;                                // RK
            case 0x00BD: {   // MULRK
                for (std::size_t k = 0; 4 + k * 6 + 6 <= r.size() && col + k < kSheetMaxWidth; ++k)
                    cells[row][col + k] = number_text(rk_value(le32(r, 4 + k * 6 + 2)));
                break;
            }
            case 0x0205: {   // BOOLERR
                if (r.size() >= 8 && r[7] == 0) cells[row][col] = r[6] != 0 ? "TRUE" : "FALSE";
                break;
            }
            case 0x0006: {   // FORMULA: the cached result
                if (r.size() < 14) break;
                if (le16(r, 12) == 0xFFFF) {
                    const auto kind = static_cast<unsigned char>(r[6]);
                    if (kind == 0) pending_formula = std::pair{row, col};
                    else if (kind == 1) cells[row][col] = r[8] != 0 ? "TRUE" : "FALSE";
                } else {
                    cells[row][col] = number_text(std::bit_cast<double>(le64(r, 6)));
                }
                break;
            }
            case 0x0207: {   // STRING: the text result of the formula before it
                if (pending_formula) cells[pending_formula->first][pending_formula->second] = record_string(r, 0, true, biff8);
                pending_formula.reset();
                break;
            }
            default: break;
            }
        }
        out += std::format("{}[Sheet: {}]\n", out.empty() ? "" : "\n", sh.name);
        for (const auto& [row, cols] : cells) {
            std::string line;
            std::size_t at = 0;
            for (const auto& [col, v] : cols) {
                while (at < col) {
                    line.push_back('\t');
                    ++at;
                }
                line += text::replace_all(text::replace_all(v, "\n", " "), "\t", " ");
            }
            out += line;
            out.push_back('\n');
        }
    }
    doc.sheets = std::move(names);
    return out;
}

// ------------------------------------------------------------------ PowerPoint

struct PptRecord {
    std::uint16_t ver_inst = 0, type = 0;
    std::size_t body = 0, len = 0;   // body offset and length in the stream
};

std::optional<PptRecord> ppt_record(std::string_view s, std::size_t at) {
    if (at + 8 > s.size()) return std::nullopt;
    PptRecord r{le16(s, at), le16(s, at + 2), at + 8, le32(s, at + 4)};
    if (r.len > s.size() - r.body) r.len = s.size() - r.body;
    return r;
}

std::string ppt_atom_text(std::string_view s, const PptRecord& r) {
    const std::string_view b = s.substr(r.body, r.len);
    std::string t = r.type == 0x0FA0 ? utf16le(b) : cp1252(b);
    for (char& ch : t)
        if (ch == '\r' || ch == 0x0B) ch = '\n';
    return t;
}

// Text atoms in a record's subtree, document order (iterative, depth-bounded).
void ppt_texts(std::string_view s, std::size_t at, std::size_t end, std::vector<std::string>& out, int depth = 0) {
    std::size_t guard = 0;
    while (at + 8 <= end && guard++ < 1'000'000) {
        auto r = ppt_record(s, at);
        if (!r) return;
        const std::size_t stop = std::min(r->body + r->len, end);
        if ((r->ver_inst & 0x0F) == 0x0F) {
            if (depth < 32) ppt_texts(s, r->body, stop, out, depth + 1);
        } else if (r->type == 0x0FA0 || r->type == 0x0FA8) {
            std::string t = ppt_atom_text(s, *r);
            if (text::py_strip(t).size() > 0 && out.size() < 200'000) out.push_back(std::move(t));
        }
        if (r->len == 0 && (r->ver_inst & 0x0F) != 0x0F) at = r->body;
        else at = r->body + r->len;
    }
}

Result<std::string> powerpoint_text(const Cfb& c, Doc& doc) {
    auto ps = c.stream("PowerPoint Document");
    if (!ps) return damaged("The PowerPoint presentation could not be read.");
    const std::string_view s = *ps;
    if (c.stream("EncryptedSummary")) return fail("locked", "This PowerPoint presentation is password-protected. Remove the password in PowerPoint and attach it again.", 422);
    // Persist directory: persist id -> stream offset (later edits win), and the slide list text.
    std::map<std::uint32_t, std::uint32_t> persist;
    struct SlideText {
        std::uint32_t persist_ref = 0, slide_id = 0;
        std::vector<std::string> texts;
    };
    std::vector<SlideText> slides, notes;
    std::size_t at = 0, guard = 0;
    while (at + 8 <= s.size() && guard++ < 1'000'000) {
        auto r = ppt_record(s, at);
        if (!r) break;
        if (r->type == 0x1772) {   // PersistDirectoryAtom
            std::size_t q = r->body;
            const std::size_t end = r->body + r->len;
            while (q + 4 <= end) {
                const std::uint32_t head = le32(s, q);
                const std::uint32_t first = head & 0xFFFFF, count = head >> 20;
                q += 4;
                for (std::uint32_t k = 0; k < count && q + 4 <= end; ++k, q += 4) persist[first + k] = le32(s, q);
            }
        } else if (r->type == 0x03E8) {   // DocumentContainer: the SlideListWithText records
            std::size_t q = r->body;
            const std::size_t end = r->body + r->len;
            std::size_t g2 = 0;
            while (q + 8 <= end && g2++ < 1'000'000) {
                auto c2 = ppt_record(s, q);
                if (!c2) break;
                if (c2->type == 0x0FF0) {
                    const unsigned inst = c2->ver_inst >> 4;
                    auto& list = inst == 2 ? notes : slides;
                    if (inst == 0 || inst == 2) {
                        std::size_t k = c2->body;
                        const std::size_t kend = c2->body + c2->len;
                        while (k + 8 <= kend) {
                            auto a = ppt_record(s, k);
                            if (!a) break;
                            if (a->type == 0x03F3) list.push_back({le32(s, a->body), le32(s, a->body + 12), {}});
                            else if ((a->type == 0x0FA0 || a->type == 0x0FA8) && !list.empty()) list.back().texts.push_back(ppt_atom_text(s, *a));
                            k = a->body + a->len;
                            if (a->len == 0) k = a->body;
                        }
                    }
                }
                q = c2->body + c2->len;
            }
        }
        at = r->body + r->len;
    }
    // Drawings of each slide (text boxes that are not placeholders) and its notes.
    std::map<std::uint32_t, std::vector<std::string>> notes_by_id;
    for (auto& n : notes) {
        if (auto it = persist.find(n.persist_ref); it != persist.end()) {
            if (auto r = ppt_record(s, it->second); r && r->type == 0x03F0) ppt_texts(s, r->body, r->body + r->len, n.texts);
        }
        notes_by_id[n.slide_id] = n.texts;
    }
    std::string out;
    std::size_t number = 0;
    for (auto& sl : slides) {
        ++number;
        std::uint32_t notes_id = 0;
        if (auto it = persist.find(sl.persist_ref); it != persist.end()) {
            if (auto r = ppt_record(s, it->second); r && r->type == 0x03EE) {
                if (auto atom = ppt_record(s, r->body); atom && atom->type == 0x03EF) notes_id = le32(s, atom->body + 16);
                ppt_texts(s, r->body, r->body + r->len, sl.texts);
            }
        }
        out += std::format("{}[slide {}]\n", out.empty() ? "" : "\n\n", number);
        for (const auto& t : sl.texts) {
            const std::string_view v = text::py_strip(t);
            if (v.empty()) continue;
            out.append(v);
            out.push_back('\n');
        }
        if (auto it = notes_by_id.find(notes_id); notes_id != 0 && it != notes_by_id.end()) {
            std::string n;
            for (const auto& t : it->second) {
                const std::string_view v = text::py_strip(t);
                if (v.empty() || v == "*") continue;
                n.append(v);
                n.push_back('\n');
            }
            if (!n.empty()) out += "Notes:\n" + n;
        }
    }
    if (slides.empty()) {   // no slide list: every text atom in stream order
        std::vector<std::string> all;
        ppt_texts(s, 0, s.size(), all);
        for (const auto& t : all) {
            out.append(text::py_strip(t));
            out.push_back('\n');
        }
    }
    doc.slides = number;
    return out;
}

// ------------------------------------------------------------------ Outlook

std::optional<std::string> msg_prop(const Cfb& c, std::uint32_t storage, std::string_view id) {
    for (const std::string_view type : {"001F", "001E"}) {
        if (auto i = c.child(storage, std::format("__substg1.0_{}{}", id, type))) {
            auto s = c.stream(*i);
            if (!s) continue;
            std::string v = type == "001F" ? utf16le(*s) : cp1252(*s);
            while (!v.empty() && v.back() == '\0') v.pop_back();
            return v;
        }
    }
    return std::nullopt;
}

std::string filetime_text(std::uint64_t ft) {
    if (ft < 116444736000000000ull) return {};
    const auto secs = static_cast<std::time_t>((ft - 116444736000000000ull) / 10000000ull);
    std::tm tm{};
#if ASTRALA_WINDOWS
    if (gmtime_s(&tm, &secs) != 0) return {};
#else
    if (gmtime_r(&secs, &tm) == nullptr) return {};
#endif
    return std::format("{:04}-{:02}-{:02} {:02}:{:02} UTC", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
}

Result<std::string> outlook_text(const Cfb& c, Doc& doc) {
    std::string out;
    const std::string subject = msg_prop(c, 0, "0037").value_or("");
    auto add = [&](std::string_view label, std::optional<std::string> v) {
        if (v && !v->empty()) out += std::format("{}: {}\n", label, *v);
    };
    add("Subject", subject);
    std::string from = msg_prop(c, 0, "0C1A").value_or("");
    if (auto email = msg_prop(c, 0, "5D01"); email && !email->empty()) from += (from.empty() ? "" : " <") + *email + (from.empty() ? "" : ">");
    add("From", from);
    add("To", msg_prop(c, 0, "0E04"));
    add("Cc", msg_prop(c, 0, "0E03"));
    if (auto props = c.stream("__properties_version1.0")) {
        for (std::size_t p = 32; p + 16 <= props->size(); p += 16) {
            const std::uint32_t tag = le32(*props, p);
            if (tag == 0x00390040 || tag == 0x0E060040) {
                doc.date = filetime_text(le64(*props, p + 8));
                if (!doc.date.empty()) break;
            }
        }
    }
    add("Date", doc.date);
    doc.title = subject.substr(0, text::prefix_bytes(subject, 300));
    std::string body = msg_prop(c, 0, "1000").value_or("");
    if (text::py_strip(body).empty()) {
        if (auto i = c.child(0, "__substg1.0_10130102")) {
            if (auto html = c.stream(*i)) {
                if (auto rh = fetch_html_text(text::utf8_replace(*html))) body = rh->text;
            }
        }
    }
    out += "\n" + body;
    std::vector<std::string> names;
    for (const std::uint32_t i : c.children(0)) {
        if (!c.entries()[i].name.starts_with("__attach_version1.0_")) continue;
        std::string name = msg_prop(c, i, "3707").value_or("");
        if (name.empty()) name = msg_prop(c, i, "3704").value_or("");
        if (name.empty()) name = msg_prop(c, i, "3001").value_or("attachment");
        names.push_back(name);
        if (auto d = c.child(i, "__substg1.0_37010102")) {
            if (auto data = c.stream(*d); data && !data->empty()) doc.members.push_back({name, std::move(*data)});
        }
    }
    if (!names.empty()) {
        out += "\n\nAttachments: ";
        for (std::size_t k = 0; k < names.size(); ++k) out += (k ? ", " : "") + names[k];
    }
    return out;
}

}   // namespace

bool is_cfb(std::string_view data) noexcept { return data.starts_with(std::string_view("\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1", 8)); }

Result<Doc> cfb_document(std::string_view data, std::string_view ext, PictureSink& pictures) {
    auto c = Cfb::open(data);
    if (!c) return damaged("The file is not a valid Office 97-2003 document.");
    if (c->stream("EncryptedPackage") || c->stream("EncryptionInfo"))
        return fail("locked", "This Office file is password-protected. Remove the password (in the Office app: File > "
                              "Passwords, or Protect Document) and attach it again.", 422);
    Doc doc;
    Result<std::string> t = std::string();
    if (c->child(0, "WordDocument") && ext != ".xls" && ext != ".ppt") {
        doc.kind = "doc";
        t = word_text(*c);
    } else if (c->child(0, "Workbook") || c->child(0, "Book")) {
        doc.kind = "xls";
        t = excel_text(*c, doc);
    } else if (c->child(0, "PowerPoint Document")) {
        doc.kind = "ppt";
        t = powerpoint_text(*c, doc);
    } else if (c->child(0, "__properties_version1.0") || c->child(0, "__substg1.0_0037001F") || ext == ".msg") {
        doc.kind = "msg";
        t = outlook_text(*c, doc);
    } else {
        // Another OLE file (Visio, Publisher, Works, an MSI ...): the readable text of all its streams.
        doc.kind = "ole";
        std::string all;
        for (std::uint32_t i = 0; i < c->entries().size() && all.size() < 4u * 1024 * 1024; ++i) {
            if (auto s = c->stream(i)) all += *s;
        }
        auto b = binary_strings(all, ext, 200'000);
        if (!b) return fail("unsupported", "This Office 97-2003 file holds no text that can be read.", 415);
        t = std::move(b->text);
    }
    if (!t) return std::unexpected(t.error());
    doc.text = std::move(*t);
    // Pictures: every stream (Word "Data", PowerPoint "Pictures", Excel drawing records, embedded objects).
    for (std::uint32_t i = 0; i < c->entries().size() && !pictures.full(); ++i) {
        if (c->entries()[i].type != 2 || c->entries()[i].size < kMinPictureBytes) continue;
        if (auto s = c->stream(i)) carve_pictures(*s, c->entries()[i].name, pictures);
    }
    return doc;
}

}   // namespace astrala::docs::more
