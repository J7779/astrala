// Front door and ZIP-based formats, ported from astrala/extract.py (extract, _Zip, _docx, _xlsx, _pptx, _epub, _pdf)
// and astrala/knowledge.py (extract_text, extract_doc). PDF text comes from PDFKit (astrala/platform/pdf_text.hpp)
// where Python uses pypdf.
#include "astrala/docs/extract.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <functional>
#include <set>

#include "astrala/docs/html_text.hpp"
#include "more_formats.hpp"
#include "text_util.hpp"

namespace astrala::docs {

namespace {

std::unexpected<Error> damaged(std::string m) { return fail("damaged", std::move(m), 422); }
std::unexpected<Error> unsupported(std::string m) { return fail("unsupported", std::move(m), 415); }

std::string_view view(std::span<const std::byte> d) noexcept {
    return {reinterpret_cast<const char*>(d.data()), d.size()};   // std::byte and char share a representation
}

struct Meta {
    std::optional<std::size_t> pages, slides;
    std::optional<std::vector<std::string>> sheets;
    std::string title, date;
    std::vector<std::string> tags;
    bool cut = false;
    std::vector<std::string> warnings;
};

// ------------------------------------------------------------------ names

// PurePosixPath((name or "file").replace("\\", "/")).name[:200] or "file"
std::string base_name(std::string_view hint) {
    std::string n = text::replace_all(hint.empty() ? std::string_view("file") : hint, "\\", "/");
    while (!n.empty() && n.back() == '/') n.pop_back();
    const std::size_t slash = n.rfind('/');
    std::string last = slash == std::string::npos ? n : n.substr(slash + 1);
    if (last == ".") last.clear();
    last = last.substr(0, text::prefix_bytes(last, kNameMaxChars));
    return last.empty() ? std::string("file") : last;
}

// PurePosixPath(name).suffix (Python 3.14 rule), name already a base name.
std::string suffix(std::string_view name) {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos) return {};
    const std::string_view stem = name.substr(0, dot);
    if (stem.find_first_not_of('.') == std::string_view::npos) return {};
    return std::string(name.substr(dot));
}

bool in(std::string_view x, std::initializer_list<std::string_view> set) noexcept {
    return std::ranges::find(set, x) != set.end();
}

const std::set<std::string, std::less<>>& text_ext() {
    static const std::set<std::string, std::less<>> s = {
        ".txt", ".md", ".markdown", ".rst", ".log", ".json", ".jsonl", ".ndjson", ".yaml", ".yml", ".toml", ".ini",
        ".cfg", ".conf", ".env.example", ".xml", ".html", ".htm", ".css", ".scss", ".js", ".mjs", ".cjs", ".ts", ".tsx",
        ".jsx", ".py", ".pyi", ".rb", ".go", ".rs", ".java", ".kt", ".kts", ".swift", ".c", ".h", ".cc", ".cpp", ".hpp",
        ".cs", ".php", ".pl", ".lua", ".r", ".sql", ".sh", ".bash", ".zsh", ".fish", ".ps1", ".bat", ".m", ".mm",
        ".scala", ".dart", ".vue", ".svelte", ".tex", ".bib", ".srt", ".vtt", ".diff", ".patch", ".gitignore",
        ".dockerfile", ".svg", ".graphql", ".proto", ".ipynb", ".tf", ".hcl", ".nix", ".el", ".clj", ".ex", ".exs",
        ".erl", ".hs", ".ml", ".jl"};
    return s;
}

std::string upper(std::string_view s) {
    std::string o(s);
    for (char& c : o)
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32);
    return o;
}

// ------------------------------------------------------------------ package (extract.py _Zip)

class Package {
public:
    static Result<Package> open(std::span<const std::byte> data, const ExtractLimits& lim, std::string_view ext) {
        auto z = ZipReader::open(data, lim.zip);
        if (!z) {
            const std::string label = ext.size() > 1 ? upper(ext.substr(1)) : std::string("zip");
            return damaged(std::format("The file is not a valid {} document.", label));
        }
        return Package(std::move(*z), lim, std::string(ext));
    }
    [[nodiscard]] bool has(std::string_view name) const noexcept { return z_.find(name) != nullptr; }
    [[nodiscard]] const std::vector<ZipEntry>& entries() const noexcept { return z_.entries(); }

    Result<std::string> read(std::string_view name) {
        const ZipEntry* e = z_.find(name);
        if (e == nullptr) return damaged("The file could not be read (KeyError).");
        auto r = z_.read(*e);
        if (r) return r;
        if (r.error().code == "limit") {
            if (r.error().message.starts_with("The archive is too large"))
                return damaged("The document is too large when unpacked.");
            return damaged("A part of the document is too large when unpacked.");
        }
        const std::string label = ext_.size() > 1 ? upper(std::string_view(ext_).substr(1)) : std::string("zip");
        return damaged(std::format("The file is not a valid {} document.", label));
    }

    Result<XmlNode> xml(std::string_view name) {
        auto raw = read(name);
        if (!raw) return std::unexpected(raw.error());
        // re.search(rb"<!(DOCTYPE|ENTITY)", raw[:4096], re.I) or b"<!ENTITY" in raw
        const std::string head = text::ascii_lower(std::string_view(*raw).substr(0, 4096));
        if (head.find("<!doctype") != std::string::npos || head.find("<!entity") != std::string::npos ||
            raw->find("<!ENTITY") != std::string::npos)
            return damaged("The document contains XML entity declarations, which are refused.");
        auto x = parse_xml(as_bytes(*raw), lim_.xml);
        if (!x) {
            if (x.error().message.find("entity") != std::string::npos) return damaged(x.error().message);
            return damaged("The file could not be read (ParseError).");
        }
        return x;
    }

private:
    Package(ZipReader z, const ExtractLimits& lim, std::string ext) : z_(std::move(z)), lim_(lim), ext_(std::move(ext)) {}
    ZipReader z_;
    ExtractLimits lim_;
    std::string ext_;
};

std::string collapse_newlines3(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        if (s[i] == '\n') {
            std::size_t j = i;
            while (j < s.size() && s[j] == '\n') ++j;
            out.append(std::min<std::size_t>(j - i, 2), '\n');
            i = j;
        } else {
            out.push_back(s[i++]);
        }
    }
    return out;
}

std::string tabs_newlines_to_spaces(std::string_view s) {
    std::string o(s);
    std::ranges::replace(o, '\t', ' ');
    std::ranges::replace(o, '\n', ' ');
    return o;
}

// ------------------------------------------------------------------ DOCX

void docx_walk(const XmlNode& el, std::string& buf) {
    for (const XmlNode& child : el.children) {
        if (child.is_text) continue;   // ElementTree's .tail text is not document text here
        const std::string& t = child.name;
        if (t == "t") {
            buf += child.leading_text();
        } else if (t == "tab") {
            buf += '\t';
        } else if (t == "br" || t == "cr") {
            buf += '\n';
        } else if (t == "p") {
            std::string inner;
            docx_walk(child, inner);
            buf += inner;
            buf += '\n';
        } else if (t == "tbl") {
            for (const XmlNode& row : child.children) {
                if (row.is_text || row.name != "tr") continue;
                std::vector<std::string> cells;
                for (const XmlNode& cell : row.children) {
                    if (cell.is_text || cell.name != "tc") continue;
                    std::string inner;
                    docx_walk(cell, inner);
                    std::string c(text::py_strip(inner));
                    std::ranges::replace(c, '\n', ' ');
                    cells.push_back(std::move(c));
                }
                buf += "| ";
                for (std::size_t i = 0; i < cells.size(); ++i) buf += (i ? " | " : "") + cells[i];
                buf += " |\n";
            }
            buf += '\n';
        } else if (t == "instrText" || t == "delText") {
            continue;   // field codes and deleted revisions are not document text
        } else {
            docx_walk(child, buf);
        }
    }
}

Result<std::string> docx_text(Package& z) {
    if (!z.has("word/document.xml")) return damaged("This is not a Word document (word/document.xml is missing).");
    auto root = z.xml("word/document.xml");
    if (!root) return std::unexpected(root.error());
    std::string out;
    docx_walk(*root, out);
    return std::string(text::py_strip(collapse_newlines3(out)));
}

// ------------------------------------------------------------------ XLSX

std::size_t col_index(std::string_view ref) noexcept {
    std::uint64_t n = 0;
    for (const char ch : ref) {
        if (ch < 'A' || ch > 'Z') break;
        n = std::min<std::uint64_t>(n * 26 + static_cast<std::uint64_t>(ch - 64), 1u << 30);   // saturate past any width
    }
    return n > 0 ? static_cast<std::size_t>(n - 1) : 0;
}

std::string all_t_text(const XmlNode& n) {
    std::string out;
    xml_iter(n, [&](const XmlNode& x) {
        if (!x.is_text && x.name == "t") out += x.leading_text();
    });
    return out;
}

Result<std::string> xlsx_text(Package& z, Meta& meta) {
    if (!z.has("xl/workbook.xml")) return damaged("This is not an Excel workbook (xl/workbook.xml is missing).");
    std::vector<std::string> shared;
    if (z.has("xl/sharedStrings.xml")) {
        auto sst = z.xml("xl/sharedStrings.xml");
        if (!sst) return std::unexpected(sst.error());
        for (const XmlNode& si : sst->children)
            if (!si.is_text) shared.push_back(all_t_text(si));
    }
    // rels: Id (None allowed) -> target, later entries win (dict semantics)
    std::vector<std::pair<std::optional<std::string>, std::string>> rels;
    if (z.has("xl/_rels/workbook.xml.rels")) {
        auto rx = z.xml("xl/_rels/workbook.xml.rels");
        if (!rx) return std::unexpected(rx.error());
        for (const XmlNode& r : rx->children) {
            if (r.is_text) continue;
            std::string_view target = r.attr("Target").value_or("");
            while (target.starts_with('/')) target.remove_prefix(1);
            std::string full = target.starts_with("xl/") ? std::string(target) : "xl/" + std::string(target);
            std::optional<std::string> id;
            if (auto v = r.attr("Id")) id = std::string(*v);
            auto it = std::ranges::find_if(rels, [&](const auto& p) { return p.first == id; });
            if (it != rels.end()) it->second = std::move(full);
            else rels.emplace_back(std::move(id), std::move(full));
        }
    }
    auto wb = z.xml("xl/workbook.xml");
    if (!wb) return std::unexpected(wb.error());
    std::vector<std::pair<std::string, std::string>> sheets;
    xml_iter(*wb, [&](const XmlNode& el) {
        if (el.is_text || el.name != "sheet") return;
        std::optional<std::string> rid;
        for (const auto& a : el.attrs)
            if (a.name == "id") {
                rid = a.value;
                break;
            }
        const auto name = el.attr("name");
        std::string sheet_name = name && !name->empty() ? std::string(*name) : std::format("Sheet{}", sheets.size() + 1);
        std::string path;
        auto it = std::ranges::find_if(rels, [&](const auto& p) { return p.first == rid; });
        if (it != rels.end() && !it->second.empty()) path = it->second;
        else path = std::format("xl/worksheets/sheet{}.xml", sheets.size() + 1);
        sheets.emplace_back(std::move(sheet_name), std::move(path));
    });
    meta.sheets = std::vector<std::string>{};
    for (const auto& s : sheets) meta.sheets->push_back(s.first);
    std::string out;
    std::size_t size = 0;
    bool first_part = true;
    for (const auto& [name, path] : sheets) {
        if (!z.has(path)) continue;
        auto ws = z.xml(path);
        if (!ws) return std::unexpected(ws.error());
        std::vector<std::string> rows_out;
        bool stop = false;
        xml_iter(*ws, [&](const XmlNode& row) {
            if (stop || row.is_text || row.name != "row") return;
            std::vector<std::pair<std::size_t, std::string>> cells;   // column -> value, later cells win
            for (const XmlNode& c : row.children) {
                if (c.is_text || c.name != "c") continue;
                const std::string_view typ = c.attr("t").value_or("");
                const bool has_t = c.attr("t").has_value();
                std::optional<std::string> v;
                for (const XmlNode& x : c.children)
                    if (!x.is_text && x.name == "v") {
                        v = x.leading_text();
                        break;
                    }
                std::string val;
                const std::string vs = v ? std::string(text::py_strip(*v)) : std::string();
                const bool digits = v && !vs.empty() && std::ranges::all_of(vs, [](char ch) { return ch >= '0' && ch <= '9'; });
                if (has_t && typ == "s" && digits) {
                    const std::string_view d = std::string_view(vs).substr(std::min(vs.find_first_not_of('0'), vs.size()));
                    std::size_t i = SIZE_MAX;
                    if (d.empty()) i = 0;
                    else if (d.size() <= 12) i = std::stoull(std::string(d));
                    val = i < shared.size() ? shared[i] : std::string();
                } else if (has_t && typ == "inlineStr") {
                    val = all_t_text(c);
                } else if (has_t && typ == "b") {
                    val = (v && *v == "1") ? "TRUE" : "FALSE";
                } else {
                    val = v.value_or("");
                }
                const std::size_t col = col_index(c.attr("r").value_or(""));
                std::string clean = tabs_newlines_to_spaces(val);
                auto it = std::ranges::find_if(cells, [&](const auto& p) { return p.first == col; });
                if (it != cells.end()) it->second = std::move(clean);
                else cells.emplace_back(col, std::move(clean));
            }
            if (!cells.empty()) {
                std::size_t width = 0;
                for (const auto& p : cells) width = std::max(width, p.first + 1);
                width = std::min(width, kSheetMaxWidth);
                std::vector<const std::string*> grid(width, nullptr);
                for (const auto& p : cells)
                    if (p.first < width) grid[p.first] = &p.second;
                std::string line;
                for (std::size_t i = 0; i < width; ++i) {
                    if (i) line += '\t';
                    if (grid[i] != nullptr) line += *grid[i];
                }
                while (!line.empty() && line.back() == '\t') line.pop_back();
                rows_out.push_back(std::move(line));
            }
            if (rows_out.size() >= kSheetMaxRows) {
                meta.cut = true;
                stop = true;
            }
        });
        std::string block = "## Sheet: " + name + "\n";
        for (std::size_t i = 0; i < rows_out.size(); ++i) block += (i ? "\n" : "") + rows_out[i];
        size += text::code_points(block);
        out += (first_part ? "" : "\n\n") + block;
        first_part = false;
        if (size > kAttachMaxChars) break;
    }
    return out;
}

// ------------------------------------------------------------------ PPTX

bool digits_key_less(std::string_view a, std::string_view b) {   // int(a) < int(b) without overflow
    a = a.substr(std::min(a.find_first_not_of('0'), a.size()));
    b = b.substr(std::min(b.find_first_not_of('0'), b.size()));
    if (a.size() != b.size()) return a.size() < b.size();
    return a < b;
}

std::string last_digits(std::string_view s) {   // re.findall(r"\d+", s)[-1]
    std::size_t end = s.size();
    while (end > 0 && !(s[end - 1] >= '0' && s[end - 1] <= '9')) --end;
    std::size_t start = end;
    while (start > 0 && s[start - 1] >= '0' && s[start - 1] <= '9') --start;
    return std::string(s.substr(start, end - start));
}

bool is_slide_path(std::string_view n) {   // ppt/slides/slide\d+\.xml
    if (!n.starts_with("ppt/slides/slide") || !n.ends_with(".xml")) return false;
    const std::string_view mid = n.substr(16, n.size() - 16 - 4);
    return !mid.empty() && std::ranges::all_of(mid, [](char c) { return c >= '0' && c <= '9'; });
}

std::vector<std::string> pptx_paras(const XmlNode& root) {
    std::vector<std::string> out;
    xml_iter(root, [&](const XmlNode& p) {
        if (p.is_text || p.name != "p") return;
        std::string t;
        xml_iter(p, [&](const XmlNode& x) {
            if (x.is_text) return;
            if (x.name == "t") t += x.leading_text();
            else if (x.name == "br") t += '\n';
        });
        const std::string_view s = text::py_strip(t);
        if (!s.empty()) out.emplace_back(s);
    });
    return out;
}

Result<std::string> pptx_text(Package& z, Meta& meta) {
    if (!z.has("ppt/presentation.xml"))
        return unsupported("This is not a PowerPoint presentation (ppt/presentation.xml is missing).");
    std::vector<std::string> slides;
    for (const auto& e : z.entries())
        if (is_slide_path(e.name)) slides.push_back(e.name);
    std::ranges::stable_sort(slides, [](const std::string& a, const std::string& b) {
        return digits_key_less(last_digits(a), last_digits(b));
    });
    meta.slides = slides.size();
    std::string out;
    std::size_t size = 0;
    for (std::size_t n = 0; n < slides.size(); ++n) {
        auto sx = z.xml(slides[n]);
        if (!sx) return std::unexpected(sx.error());
        std::string body;
        const auto paras = pptx_paras(*sx);
        for (std::size_t i = 0; i < paras.size(); ++i) body += (i ? "\n" : "") + paras[i];
        const std::string notes = "ppt/notesSlides/notesSlide" + last_digits(slides[n]) + ".xml";
        if (z.has(notes)) {
            auto nx = z.xml(notes);
            if (!nx) return std::unexpected(nx.error());
            std::string note;
            for (const auto& x : pptx_paras(*nx)) {
                if (text::py_isdigit(x)) continue;
                note += (note.empty() ? "" : "\n") + x;
            }
            if (!note.empty()) body += "\n\nNotes: " + note;
        }
        const std::string block(text::py_strip(std::format("## Slide {}\n{}", n + 1, body)));
        out += (n ? "\n\n" : "") + block;
        size += text::code_points(block);
        if (size > kAttachMaxChars * 25) {
            meta.cut = true;
            break;
        }
    }
    return out;
}

// ------------------------------------------------------------------ EPUB

std::string posix_normpath(std::string_view p) {
    if (p.empty()) return ".";
    const bool abs = p.starts_with('/');
    const std::size_t lead = abs ? ((p.starts_with("//") && !p.starts_with("///")) ? 2 : 1) : 0;
    std::vector<std::string_view> parts;
    std::size_t i = 0;
    while (i <= p.size()) {
        const std::size_t s = p.find('/', i);
        const std::string_view comp = p.substr(i, s == std::string_view::npos ? std::string_view::npos : s - i);
        if (comp.empty() || comp == ".") {
        } else if (comp != ".." || (!abs && parts.empty()) || (!parts.empty() && parts.back() == "..")) {
            parts.push_back(comp);
        } else if (!parts.empty()) {
            parts.pop_back();
        }
        if (s == std::string_view::npos) break;
        i = s + 1;
    }
    std::string out(lead, '/');
    for (std::size_t k = 0; k < parts.size(); ++k) out += std::string(k ? "/" : "") + std::string(parts[k]);
    return out.empty() ? "." : out;
}

std::string posix_join(std::string_view base, std::string_view rel) {
    if (rel.starts_with('/')) return std::string(rel);
    if (base.empty() || base.ends_with('/')) return std::string(base) + std::string(rel);
    return std::string(base) + "/" + std::string(rel);
}

Result<std::string> epub_text(Package& z, Meta& meta, const ExtractLimits& lim) {
    if (!z.has("META-INF/container.xml")) return damaged("This is not an EPUB book (META-INF/container.xml is missing).");
    auto c = z.xml("META-INF/container.xml");
    if (!c) return std::unexpected(c.error());
    std::optional<std::string> opf;
    bool seen = false;
    xml_iter(*c, [&](const XmlNode& el) {
        if (seen || el.is_text || el.name != "rootfile") return;
        seen = true;
        if (auto v = el.attr("full-path")) opf = std::string(*v);
    });
    if (!opf || opf->empty() || !z.has(*opf)) return damaged("The EPUB package file is missing.");
    auto root = z.xml(*opf);
    if (!root) return std::unexpected(root.error());
    const std::size_t slash = opf->rfind('/');
    const std::string base = slash == std::string::npos ? std::string() : opf->substr(0, slash);
    std::vector<std::pair<std::optional<std::string>, std::string>> items;
    std::vector<std::optional<std::string>> spine;
    xml_iter(*root, [&](const XmlNode& el) {
        if (el.is_text) return;
        if (el.name == "item") {
            std::optional<std::string> id;
            if (auto v = el.attr("id")) id = std::string(*v);
            std::string path = posix_normpath(posix_join(base, el.attr("href").value_or("")));
            auto it = std::ranges::find_if(items, [&](const auto& p) { return p.first == id; });
            if (it != items.end()) it->second = std::move(path);
            else items.emplace_back(std::move(id), std::move(path));
        } else if (el.name == "itemref") {
            std::optional<std::string> ref;
            if (auto v = el.attr("idref")) ref = std::string(*v);
            spine.push_back(std::move(ref));
        } else if (el.name == "title" && meta.title.empty() && !el.leading_text().empty()) {
            const std::string t(text::py_strip(el.leading_text()));
            meta.title = t.substr(0, text::prefix_bytes(t, 300));
        } else if (el.name == "date" && meta.date.empty() && !el.leading_text().empty()) {
            const std::string t(text::py_strip(el.leading_text()));
            meta.date = t.substr(0, text::prefix_bytes(t, 40));
        }
    });
    std::string out;
    std::size_t size = 0;
    for (const auto& ref : spine) {
        auto it = std::ranges::find_if(items, [&](const auto& p) { return p.first == ref; });
        if (it == items.end() || it->second.empty() || !z.has(it->second)) continue;
        auto raw = z.read(it->second);
        if (!raw) return std::unexpected(raw.error());
        auto r = readable_html(text::utf8_replace(*raw), lim.html);
        if (!r) return damaged("A chapter of the book is too large.");
        if (!r->text.empty()) {
            out += (out.empty() ? "" : "\n\n") + r->text;
            size += text::code_points(r->text);
        }
        if (size > kAttachMaxChars * 25) {
            meta.cut = true;
            break;
        }
    }
    return out;
}

// ------------------------------------------------------------------ PDF

Result<platform::PdfText> pdf_open(std::span<const std::byte> data, platform::PdfLimits pl) {
    auto r = platform::pdf_extract(data, pl);
    if (r) return r;
    if (r.error().code == "locked") return damaged("The PDF is password protected.");
    if (r.error().code == "limit") return std::unexpected(r.error());
    return damaged("The file could not be read (PDF).");
}

Result<std::string> pdf_attachment(std::span<const std::byte> data, Meta& meta, const ExtractLimits& lim) {
    platform::PdfLimits pl = lim.pdf;
    pl.max_text_bytes = std::max<std::size_t>(pl.max_text_bytes, kAttachMaxChars * 4 + 4096);
    auto r = pdf_open(data, pl);
    if (!r) return std::unexpected(r.error());
    meta.pages = r->page_count;
    std::string out;
    std::size_t size = 0;
    // A PDF without a text layer (a scan) gives "" rather than only "[page N]" headers, so that callers can tell.
    bool any_text = false;
    for (const auto& p : r->pages)
        if (!text::py_strip(p).empty()) any_text = true;
    if (!any_text) return std::string();
    for (std::size_t i = 0; i < r->pages.size(); ++i) {
        const std::string_view t = text::py_strip(r->pages[i]);
        out += std::format("{}[page {}]\n{}", i ? "\n\n" : "", i + 1, t);
        size += text::code_points(t);
        if (size > kAttachMaxChars) {
            meta.cut = i + 1 < r->page_count;
            break;
        }
    }
    return out;
}

Result<std::string> pdf_index(std::span<const std::byte> data, Meta& meta, const ExtractLimits& lim) {
    auto r = pdf_open(data, lim.pdf);
    if (!r) return std::unexpected(r.error());
    if (r->pages.size() < r->page_count) meta.warnings.emplace_back("pdf_text_cut_at_max_text_bytes");
    std::string out;
    for (std::size_t i = 0; i < r->pages.size(); ++i)
        out += std::format("{}[page {}]\n{}", i ? "\n\n" : "", i + 1, text::py_strip(r->pages[i]));
    return out;
}

// ------------------------------------------------------------------ CSV

Result<std::string> csv_text(std::span<const std::byte> data, std::optional<char> delimiter) {
    auto text = decode_text(data);
    if (!text) return unsupported("This looks like binary data, not CSV.");
    if (!delimiter) {
        const std::string_view sample = std::string_view(*text).substr(0, text::prefix_bytes(*text, kCsvSniffChars));
        delimiter = sniff_csv_delimiter(sample).value_or(',');
    }
    // Rows are produced lazily in Python and the loop stops once the text passes MAX_CHARS; read in batches.
    auto rows = read_csv(*text, *delimiter);
    if (!rows) return std::unexpected(rows.error());
    std::string out;
    std::size_t size = 0;
    bool first = true;
    for (const auto& row : *rows) {
        std::string line;
        for (std::size_t i = 0; i < row.size(); ++i) line += (i ? "\t" : "") + tabs_newlines_to_spaces(row[i]);
        size += text::code_points(line) + 1;
        out += (first ? "" : "\n") + line;
        first = false;
        if (size > kAttachMaxChars) break;
    }
    return out;
}

// ------------------------------------------------------------------ dispatch

enum class ZipKind { none, docx, xlsx, pptx, epub };

ZipKind zip_kind_of_ext(std::string_view ext) {
    if (in(ext, {".docx", ".docm", ".dotx"})) return ZipKind::docx;
    if (in(ext, {".xlsx", ".xlsm", ".xltx"})) return ZipKind::xlsx;
    if (in(ext, {".pptx", ".pptm", ".potx"})) return ZipKind::pptx;
    if (ext == ".epub") return ZipKind::epub;
    return ZipKind::none;
}

Result<std::pair<std::string, std::string>> zip_document(std::span<const std::byte> data, ZipKind kind,
                                                          std::string_view ext, Meta& meta, const ExtractLimits& lim) {
    auto pkg = Package::open(data, lim, ext);
    if (!pkg) return std::unexpected(pkg.error());
    if (kind == ZipKind::none) {   // content sniffing: what does the archive hold?
        if (pkg->has("word/document.xml")) kind = ZipKind::docx;
        else if (pkg->has("xl/workbook.xml")) kind = ZipKind::xlsx;
        else if (pkg->has("ppt/presentation.xml")) kind = ZipKind::pptx;
        else if (pkg->has("META-INF/container.xml")) kind = ZipKind::epub;
        else return unsupported("This kind of archive or document is not supported.");
        meta.warnings.emplace_back("format_sniffed_from_content");
    }
    Result<std::string> t = std::string();
    std::string k;
    switch (kind) {
    case ZipKind::docx: t = docx_text(*pkg); k = "docx"; break;
    case ZipKind::xlsx: t = xlsx_text(*pkg, meta); k = "xlsx"; break;
    case ZipKind::pptx: t = pptx_text(*pkg, meta); k = "pptx"; break;
    case ZipKind::epub: t = epub_text(*pkg, meta, lim); k = "epub"; break;
    case ZipKind::none: break;
    }
    if (!t) return std::unexpected(t.error());
    return std::pair{k, std::move(*t)};
}

bool starts(std::span<const std::byte> d, std::string_view magic) noexcept { return view(d).starts_with(magic); }

bool looks_picture(std::string_view d) noexcept {
    using namespace std::string_view_literals;
    return d.starts_with("\x89PNG\r\n\x1a\n"sv) || d.starts_with("\xff\xd8\xff"sv) || d.starts_with("GIF8"sv) ||
           d.starts_with("II*\0"sv) || d.starts_with("MM\0*"sv) || d.starts_with("8BPS"sv) ||
           (d.starts_with("RIFF"sv) && d.size() > 12 && d.substr(8, 4) == "WEBP"sv) ||
           (d.size() > 12 && (d.substr(4, 8) == "ftypheic"sv || d.substr(4, 8) == "ftypheix"sv || d.substr(4, 8) == "ftypmif1"sv ||
                              d.substr(4, 8) == "ftypavif"sv));
}

constexpr int kMaxNesting = 3;   // archive in archive in archive

Result<Extracted> attachment(std::span<const std::byte> data, std::string_view hint, bool for_index, std::size_t max_chars,
                             const ExtractLimits& lim, int depth = 0);

// The members of an archive (or the attachments of a message), each read like an upload: documents give text under
// "=== name ===" headings, pictures are kept as pictures, anything unreadable is listed with the reason.
struct MemberReader {
    bool for_index;
    std::size_t max_chars;
    const ExtractLimits& lim;
    int depth;
    more::PictureSink& pics;
    std::string body;
    std::vector<std::string> names;
    std::vector<more::MemberSkip> skipped;
    std::size_t pictures = 0;

    std::string last_kind;

    bool operator()(std::string_view raw_name, std::string&& bytes) {
        std::string_view name = raw_name;
        while (name.starts_with("./")) name.remove_prefix(2);
        names.emplace_back(name);
        if (bytes.empty()) return true;
        if (more::picture_name(name) || looks_picture(bytes)) {
            if (pics.add(std::string(name), std::move(bytes))) ++pictures;
            return true;
        }
        if (depth + 1 > kMaxNesting) {
            skipped.push_back({std::string(name), "nested too deeply"});
            return true;
        }
        const std::size_t used = text::code_points(body);
        if (used >= max_chars) {
            skipped.push_back({std::string(name), "not read: the text limit was reached"});
            return true;
        }
        auto r = attachment(as_bytes(bytes), name, for_index, max_chars - used, lim, depth + 1);
        if (!r) {
            skipped.push_back({std::string(name), r.error().message});
            return true;
        }
        if (r->kind == "binary") {
            skipped.push_back({std::string(name), "a program or other binary file"});
            return true;
        }
        last_kind = r->kind;
        for (auto& p : r->pictures) {
            if (pics.add(std::string(name) + ": " + p.name, std::move(p.data))) ++pictures;
        }
        if (!text::py_strip(r->text).empty()) body += std::format("{}=== {} ===\n{}\n", body.empty() ? "" : "\n", name, text::py_strip(r->text));
        return true;
    }

    [[nodiscard]] std::string text(std::string_view what, std::string_view archive_name) const {
        std::string out = std::format("{} {}: {} file{}", what, archive_name, names.size(), names.size() == 1 ? "" : "s");
        if (pictures > 0) out += std::format(", {} picture{}", pictures, pictures == 1 ? "" : "s");
        out += ".\n";
        if (names.size() > 1) {
            out += "Contents:\n";
            std::size_t shown = 0;
            for (const auto& n : names) {
                if (++shown > 300) {
                    out += std::format("  … and {} more\n", names.size() - 300);
                    break;
                }
                out += "  " + n + "\n";
            }
        }
        if (!body.empty()) out += "\n" + body;
        if (!skipped.empty()) {
            out += "\nNot read:\n";
            for (const auto& s : skipped) out += std::format("  {}: {}\n", s.name, s.why);
        }
        return out;
    }
};

// astrala/extract.py extract(); for_index as there. Beyond extract.py: old Office, OpenDocument, iWork, SQLite,
// archives (members read in turn), binary strings, and the pictures inside documents.
Result<Extracted> attachment(std::span<const std::byte> data, std::string_view hint, bool for_index, std::size_t max_chars,
                             const ExtractLimits& lim, int depth) {
    Extracted r;
    r.name = base_name(hint);
    const std::string ext = suffix(text::ascii_lower(r.name));
    Meta meta;
    std::string kind;
    std::string body;
    more::PictureSink pics(r.pictures);
    const std::string_view raw = view(data);
    const bool zip_magic = starts(data, "PK\x03\x04") || starts(data, std::string_view("PK\x05\x06", 4));
    auto take_doc = [&](more::Doc&& d) {
        kind = std::move(d.kind);
        body = std::move(d.text);
        meta.pages = d.pages;
        meta.slides = d.slides;
        meta.sheets = std::move(d.sheets);
        meta.title = std::move(d.title);
        meta.date = std::move(d.date);
    };
    if (ext == ".pdf" || starts(data, "%PDF-")) {
        auto t = pdf_attachment(data, meta, lim);
        if (!t) return std::unexpected(t.error());
        kind = "pdf";
        body = std::move(*t);
    } else if (starts(data, "{\\rtf")) {
        kind = "rtf";
        body = rtf_to_text(data);
        more::rtf_pictures(raw, pics);
    } else if (more::is_cfb(raw)) {
        auto d = more::cfb_document(raw, ext, pics);
        if (!d) return std::unexpected(d.error());
        auto members = std::move(d->members);
        take_doc(std::move(*d));
        if (!members.empty()) {
            MemberReader mr{for_index, max_chars, lim, depth, pics, {}, {}, {}, 0, {}};
            for (auto& m : members) mr(m.name, std::move(m.data));
            if (!mr.body.empty()) body += "\n\n" + mr.body;
            for (const auto& s : mr.skipped) body += std::format("\n(attachment {} not read: {})", s.name, s.why);
        }
    } else if (zip_kind_of_ext(ext) != ZipKind::none || zip_magic) {
        auto z = ZipReader::open(data, lim.zip);
        const bool ooxml = zip_kind_of_ext(ext) != ZipKind::none ||
                           (z && (z->find("word/document.xml") || z->find("xl/workbook.xml") || z->find("ppt/presentation.xml") ||
                                  z->find("META-INF/container.xml")));
        if (ooxml || !z) {
            auto t = zip_document(data, zip_kind_of_ext(ext), ext, meta, lim);
            if (!t) return std::unexpected(t.error());
            kind = t->first;
            body = std::move(t->second);
            if (z) {
                if (kind == "epub") more::zip_pictures(*z, {}, pics);
                else more::zip_pictures(*z, {"word/media/", "xl/media/", "ppt/media/"}, pics);
            }
        } else if (more::is_odf(*z)) {
            auto d = more::odf_document(*z, ext, lim.xml, pics);
            if (!d) return std::unexpected(d.error());
            take_doc(std::move(*d));
        } else if (more::is_iwork(*z)) {
            auto d = more::iwork_document(*z, ext, lim.xml, pics);
            if (!d) return std::unexpected(d.error());
            take_doc(std::move(*d));
        } else {
            MemberReader mr{for_index, max_chars, lim, depth, pics, {}, {}, {}, 0, {}};
            if (auto st = more::for_each_zip_member(*z, std::ref(mr), mr.skipped); !st) return std::unexpected(st.error());
            kind = "archive";
            body = mr.text("Archive", r.name);
        }
    } else if (more::is_sqlite(raw)) {
        auto d = more::sqlite_document(raw, max_chars);
        if (!d) return std::unexpected(d.error());
        take_doc(std::move(*d));
    } else if (more::is_archive(raw, ext)) {
        MemberReader mr{for_index, max_chars, lim, depth, pics, {}, {}, {}, 0, {}};
        std::size_t total = 0;
        auto st = more::for_each_member(raw, r.name, std::ref(mr), mr.skipped, total);
        if (!st) return std::unexpected(st.error());
        kind = "archive";
        // One compressed file (notes.txt.gz): its own text, not an archive listing.
        if (mr.names.size() == 1 && mr.skipped.empty() && !mr.body.empty() && mr.body.starts_with("=== ")) {
            const std::size_t nl = mr.body.find('\n');
            body = mr.body.substr(nl == std::string::npos ? mr.body.size() : nl + 1);
            kind = mr.last_kind.empty() ? kind : mr.last_kind;
        } else {
            body = mr.text("Archive", r.name);
        }
    } else if (ext == ".csv" || ext == ".tsv") {
        auto t = csv_text(data, ext == ".tsv" ? std::optional<char>('\t') : std::nullopt);
        if (!t) return std::unexpected(t.error());
        kind = ext.substr(1);
        body = std::move(*t);
    } else if (ext == ".eml") {
        auto m = email_text(data);
        if (!m) return std::unexpected(m.error());
        kind = "email";
        body = std::move(m->text);
        meta.title = std::move(m->title);
        meta.date = std::move(m->date);
    } else if (ext == ".rtf" || starts(data, "{\\rtf")) {
        kind = "rtf";
        body = rtf_to_text(data);
        more::rtf_pictures(raw, pics);
    } else if (!for_index && looks_picture(raw)) {
        kind = "image";
        pics.add(r.name, std::string(raw));
    } else {
        auto t = decode_text(data);
        if (!t) {
            if (for_index) return unsupported("This looks like binary data, which cannot be read as text.");
            auto b = more::binary_strings(raw, ext, max_chars);
            if (!b) {
                const std::string what = more::binary_kind(raw, ext);
                return unsupported(what.empty() ? std::string("This looks like binary data, which cannot be read as text.")
                                                : std::format("This is {}, which holds no readable text.", what));
            }
            take_doc(std::move(*b));
        } else {
            body = std::move(*t);
            kind = in(ext, {".md", ".markdown"})                      ? "markdown"
                   : in(ext, {".json", ".jsonl", ".ndjson", ".ipynb"}) ? "json"
                   : in(ext, {".html", ".htm"})                       ? "html"
                   : (text_ext().contains(ext) && ext != ".txt" && ext != ".log") ? "code"
                                                                                  : "text";
            if (kind == "html" || kind == "markdown" || kind == "text") {
                more::html_pictures(body, pics);
                if (!r.pictures.empty()) body = more::strip_data_uris(body);
            }
            if (for_index && kind == "html") {
                auto rh = readable_html(body, lim.html);
                if (!rh) return damaged("The page is too large.");
                body = std::move(rh->text);
                meta.title = std::move(rh->title);
            } else if (for_index && kind == "json") {
                body = json_lines_text(body, ext != ".json" && ext != ".ipynb", max_chars);
            } else if (for_index && kind == "markdown") {
                FrontMatter fm = strip_front_matter(body);
                body = std::move(fm.body);
                meta.title = std::move(fm.title);
                meta.date = std::move(fm.date);
                meta.tags = std::move(fm.tags);
            }
        }
    }
    body = text::replace_all(text::replace_all(body, "\r\n", "\n"), std::string_view("\0", 1), "");
    const std::size_t n = text::code_points(body);
    r.truncated = n > max_chars || meta.cut;
    if (n > max_chars) body.resize(text::prefix_bytes(body, max_chars));
    r.chars = std::min(n, max_chars);
    r.text = std::move(body);
    r.kind = std::move(kind);
    r.pages = meta.pages;
    r.slides = meta.slides;
    r.sheets = std::move(meta.sheets);
    r.title = std::move(meta.title);
    r.date = std::move(meta.date);
    r.tags = std::move(meta.tags);
    r.warnings = std::move(meta.warnings);
    return r;
}

// astrala/knowledge.py extract_doc().
Result<Extracted> knowledge(std::span<const std::byte> data, std::string_view hint, std::size_t max_chars,
                            const ExtractLimits& lim) {
    std::string norm = text::replace_all(hint, "\\", "/");
    const std::size_t slash = norm.rfind('/');
    const std::string last = slash == std::string::npos ? norm : norm.substr(slash + 1);
    const std::string ext = text::ascii_lower(suffix(last));
    Extracted r;
    r.name = base_name(hint);
    r.kind = doc_type(hint);
    if (in(ext, {".png", ".jpg", ".jpeg", ".tif", ".tiff", ".heic", ".bmp", ".gif", ".webp"}))
        return unsupported("NOT IMPLEMENTED: text recognition in images (macOS Vision) is not available in the C++ core yet.");
    const bool rich = in(ext, {".pptx", ".xlsx", ".epub", ".eml", ".rtf", ".jsonl", ".ndjson", ".json", ".md", ".markdown",
                                 ".doc", ".xls", ".ppt", ".msg", ".odt", ".ods", ".odp", ".pages", ".numbers", ".key"});
    if (rich || ext == ".html" || ext == ".htm") {
        auto a = attachment(data, hint, true, max_chars, lim);
        if (!a) {
            if (a.error().code == "unsupported" && !a.error().message.starts_with("NOT IMPLEMENTED"))
                return unsupported("binary file");
            return std::unexpected(a.error());
        }
        r.text = std::string(text::py_strip(a->text));
        r.title = std::move(a->title);
        r.date = std::move(a->date);
        r.tags = std::move(a->tags);
        r.pages = a->pages;
        r.slides = a->slides;
        r.sheets = std::move(a->sheets);
        r.warnings = std::move(a->warnings);
        if (ext == ".html" || ext == ".htm") r.kind = "html";
    } else if (ext == ".pdf" || starts(data, "%PDF-")) {
        Meta meta;
        if (ext != ".pdf") meta.warnings.emplace_back("format_sniffed_from_content");
        auto t = pdf_index(data, meta, lim);
        if (!t) return std::unexpected(t.error());
        r.text = std::move(*t);   // knowledge.py joins the stripped pages and does not strip the result
        r.warnings = std::move(meta.warnings);
    } else if (ext == ".docx") {
        auto z = ZipReader::open(data, lim.zip);
        if (!z) return damaged("The file is not a valid DOCX document.");
        const ZipEntry* e = z->find("word/document.xml");
        if (e == nullptr) return damaged("There is no item named 'word/document.xml' in the archive");
        auto raw = z->read(*e);
        if (!raw) return damaged("A part of the document could not be unpacked.");
        // re.sub(r"<[^>]+>", "", re.sub(r"</w:p>", "\n", xml))
        const std::string xml = text::replace_all(text::utf8_replace(*raw), "</w:p>", "\n");
        std::string out;
        out.reserve(xml.size() / 2);
        std::size_t i = 0;
        while (i < xml.size()) {
            if (xml[i] == '<') {
                const std::size_t gt = xml.find('>', i + 1);
                if (gt == std::string::npos) {
                    out.append(xml, i, std::string::npos);
                    break;
                }
                if (gt > i + 1) {
                    i = gt + 1;
                    continue;
                }
            }
            out.push_back(xml[i++]);
        }
        r.text = std::move(out);   // knowledge.py returns the DOCX text without stripping it
    } else {
        const std::string_view raw = view(data);
        if (raw.substr(0, kDecodeProbeBytes).find('\0') != std::string_view::npos) return unsupported("binary file");
        std::string t = text::utf8_replace(raw);
        const std::string_view lead = text::py_strip(t);   // lstrip: leading whitespace only matters here
        const std::size_t lead_at = static_cast<std::size_t>(lead.data() - t.data());
        const std::string head = text::ascii_lower(std::string_view(t).substr(lead_at, text::prefix_bytes(std::string_view(t).substr(lead_at), 15)));
        if (head.starts_with("<!doctype") || head.starts_with("<html")) {
            auto f = fetch_html_text(t, lim.html);
            if (!f) return std::unexpected(f.error());
            t = std::move(f->text);
        }
        r.text = std::string(text::py_strip(t));
    }
    r.chars = text::code_points(r.text);
    return r;
}

}   // namespace

Result<Extracted> extract_text(std::span<const std::byte> data, std::string_view filename_hint, Purpose purpose,
                               const ExtractLimits& limits) {
    if (data.size() > limits.max_input_bytes) return fail("limit", "The file is too large to read.", 413);
    if (purpose == Purpose::knowledge) return knowledge(data, filename_hint, limits.max_chars.value_or(kIndexMaxChars), limits);
    return attachment(data, filename_hint, false, limits.max_chars.value_or(kAttachMaxChars), limits);
}

}   // namespace astrala::docs
