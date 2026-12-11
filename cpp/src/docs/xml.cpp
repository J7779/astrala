// Hardened XML / HTML parsing over libxml2 2.9.13. XML follows what astrala/extract.py (_Zip.xml: DOCTYPE and
// ENTITY refused, ElementTree semantics for .text / .get / iter) needs; HTML events follow what Python's
// html.parser.HTMLParser reports to astrala/extract.py Readable and astrala/tools.py _TextExtractor.
#include "astrala/docs/xml.hpp"

#include <libxml/HTMLparser.h>
#include <libxml/parser.h>
#include <libxml/parserInternals.h>
#include <libxml/xmlerror.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <mutex>

#include "text_util.hpp"

namespace astrala::docs {

namespace {

std::atomic<std::uint64_t> g_loader_calls{0};

// Every external entity, DTD or XInclude request from any libxml2 parser in this process is refused.
xmlParserInputPtr refuse_loader(const char* /*url*/, const char* /*id*/, xmlParserCtxtPtr /*ctxt*/) {
    g_loader_calls.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

void init_libxml() {
    static std::once_flag once;
    std::call_once(once, [] {
        xmlInitParser();
        xmlSetExternalEntityLoader(refuse_loader);
    });
}

// libxml2's strings are unsigned char (documented C API boundary).
std::string_view sv(const xmlChar* s) noexcept {
    if (s == nullptr) return {};
    const char* c = reinterpret_cast<const char*>(s);
    return {c, std::char_traits<char>::length(c)};
}
std::string_view sv(const xmlChar* s, int len) noexcept {
    if (s == nullptr || len <= 0) return {};
    return {reinterpret_cast<const char*>(s), static_cast<std::size_t>(len)};
}
std::string_view sv(const xmlChar* begin, const xmlChar* end) noexcept {
    if (begin == nullptr || end == nullptr || end < begin) return {};
    return {reinterpret_cast<const char*>(begin), static_cast<std::size_t>(end - begin)};
}

struct SaxState {
    XmlLimits limits;
    XmlNode doc;                    // holds the root element as its only element child
    std::vector<XmlNode*> stack;    // open elements; each points into its parent's children (stable while open)
    std::size_t nodes = 0;
    std::optional<Error> error;
    xmlParserCtxtPtr ctxt = nullptr;

    void stop(std::string code, std::string message) {
        if (!error) error = Error{std::move(code), std::move(message), code == "limit" ? 413 : 422};
        if (ctxt != nullptr) xmlStopParser(ctxt);
    }
    XmlNode& top() noexcept { return stack.empty() ? doc : *stack.back(); }
};

SaxState& state(void* ctx) noexcept { return *static_cast<SaxState*>(ctx); }

void on_start(void* ctx, const xmlChar* localname, const xmlChar* /*prefix*/, const xmlChar* uri, int /*nb_ns*/,
              const xmlChar** /*namespaces*/, int nb_attributes, int /*nb_defaulted*/, const xmlChar** attributes) {
    SaxState& s = state(ctx);
    if (s.error) return;
    if (s.stack.size() >= s.limits.max_depth) return s.stop("limit", "The XML is nested too deeply.");
    if (++s.nodes > s.limits.max_nodes) return s.stop("limit", "The XML has too many nodes.");
    if (nb_attributes < 0 || static_cast<std::size_t>(nb_attributes) > s.limits.max_attributes)
        return s.stop("limit", "An XML element has too many attributes.");
    XmlNode el;
    el.name = std::string(sv(localname));
    el.ns = std::string(sv(uri));
    const auto n = static_cast<std::size_t>(nb_attributes);
    const std::span<const xmlChar*> a(attributes, attributes == nullptr ? 0 : n * 5);
    el.attrs.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        // (localname, prefix, URI, value, end). Without entity substitution libxml2 hands '&' over as "&#38;".
        el.attrs.push_back(XmlAttr{std::string(sv(a[i * 5 + 2])), std::string(sv(a[i * 5])),
                                   text::replace_all(sv(a[i * 5 + 3], a[i * 5 + 4]), "&#38;", "&")});
    }
    XmlNode& parent = s.top();
    if (s.stack.empty() && std::ranges::any_of(parent.children, [](const XmlNode& c) { return !c.is_text; }))
        return s.stop("damaged", "The XML has more than one root element.");
    parent.children.push_back(std::move(el));
    s.stack.push_back(&parent.children.back());
}

void on_end(void* ctx, const xmlChar* /*localname*/, const xmlChar* /*prefix*/, const xmlChar* /*uri*/) {
    SaxState& s = state(ctx);
    if (s.error || s.stack.empty()) return;
    s.stack.pop_back();
}

void on_text(void* ctx, const xmlChar* ch, int len) {
    SaxState& s = state(ctx);
    if (s.error || s.stack.empty()) return;   // text outside the root element is whitespace only
    XmlNode& t = s.top();
    if (!t.children.empty() && t.children.back().is_text) {
        t.children.back().text.append(sv(ch, len));
        return;
    }
    if (++s.nodes > s.limits.max_nodes) return s.stop("limit", "The XML has too many nodes.");
    XmlNode n;
    n.is_text = true;
    n.text = std::string(sv(ch, len));
    t.children.push_back(std::move(n));
}

void on_dtd(void* ctx, const xmlChar* /*name*/, const xmlChar* /*external_id*/, const xmlChar* /*system_id*/) {
    state(ctx).stop("damaged", "The document contains XML entity declarations, which are refused.");
}

void on_entity_decl(void* ctx, const xmlChar* /*name*/, int /*type*/, const xmlChar* /*public_id*/,
                    const xmlChar* /*system_id*/, xmlChar* /*content*/) {
    state(ctx).stop("damaged", "The document contains XML entity declarations, which are refused.");
}

xmlEntityPtr on_get_entity(void* /*ctx*/, const xmlChar* name) { return xmlGetPredefinedEntity(name); }
xmlEntityPtr on_get_parameter_entity(void* ctx, const xmlChar* /*name*/) {
    state(ctx).stop("damaged", "The document contains XML entity declarations, which are refused.");
    return nullptr;
}
xmlParserInputPtr on_resolve(void* ctx, const xmlChar* /*public_id*/, const xmlChar* /*system_id*/) {
    g_loader_calls.fetch_add(1, std::memory_order_relaxed);
    state(ctx).stop("damaged", "The document refers to an external resource, which is refused.");
    return nullptr;
}
// libxml2 2.12 made the error argument const (the macOS SDK ships an older libxml2).
#if LIBXML_VERSION >= 21200
void on_error(void* /*ctx*/, const xmlError* /*err*/) {}
#else
void on_error(void* /*ctx*/, xmlErrorPtr /*err*/) {}
#endif

// Owns a libxml2 parser context.
class XmlCtxt {
public:
    explicit XmlCtxt(xmlParserCtxtPtr c) noexcept : c_(c) {}
    XmlCtxt(const XmlCtxt&) = delete;
    XmlCtxt& operator=(const XmlCtxt&) = delete;
    ~XmlCtxt() {
        if (c_ != nullptr) xmlFreeParserCtxt(c_);
    }
    [[nodiscard]] xmlParserCtxtPtr get() const noexcept { return c_; }

private:
    xmlParserCtxtPtr c_;
};

class HtmlCtxt {
public:
    HtmlCtxt() noexcept : c_(htmlNewParserCtxt()) {}
    HtmlCtxt(const HtmlCtxt&) = delete;
    HtmlCtxt& operator=(const HtmlCtxt&) = delete;
    ~HtmlCtxt() {
        if (c_ != nullptr) htmlFreeParserCtxt(c_);
    }
    [[nodiscard]] htmlParserCtxtPtr get() const noexcept { return c_; }

private:
    htmlParserCtxtPtr c_;
};

class XmlDoc {
public:
    explicit XmlDoc(xmlDocPtr d) noexcept : d_(d) {}
    XmlDoc(const XmlDoc&) = delete;
    XmlDoc& operator=(const XmlDoc&) = delete;
    ~XmlDoc() {
        if (d_ != nullptr) xmlFreeDoc(d_);
    }
    [[nodiscard]] xmlDocPtr get() const noexcept { return d_; }

private:
    xmlDocPtr d_;
};

constexpr std::array<std::string_view, 14> kVoid = {"area", "base", "br", "col", "embed", "hr", "img", "input",
                                                     "link", "meta", "param", "source", "track", "wbr"};

bool is_void(std::string_view tag) noexcept { return std::ranges::find(kVoid, tag) != kVoid.end(); }

}   // namespace

std::optional<std::string_view> XmlNode::attr(std::string_view local) const noexcept {
    for (const auto& a : attrs)
        if (a.ns.empty() && a.name == local) return std::string_view(a.value);
    return std::nullopt;
}

std::optional<std::string_view> XmlNode::attr_any_ns(std::string_view local) const noexcept {
    for (const auto& a : attrs)
        if (a.name == local) return std::string_view(a.value);
    return std::nullopt;
}

std::string XmlNode::leading_text() const {
    std::string out;
    for (const auto& c : children) {
        if (!c.is_text) break;
        out += c.text;
    }
    return out;
}

Result<XmlNode> parse_xml(std::span<const std::byte> data, const XmlLimits& limits) {
    init_libxml();
    if (data.size() > limits.max_input_bytes) return fail("limit", "The XML document is too large.", 413);
    if (!std::in_range<int>(data.size())) return fail("limit", "The XML document is too large.", 413);
    xmlSAXHandler sax{};
    sax.initialized = XML_SAX2_MAGIC;
    sax.startElementNs = on_start;
    sax.endElementNs = on_end;
    sax.characters = on_text;
    sax.ignorableWhitespace = on_text;
    sax.cdataBlock = on_text;
    sax.internalSubset = on_dtd;
    sax.externalSubset = on_dtd;
    sax.entityDecl = on_entity_decl;
    sax.getEntity = on_get_entity;
    sax.getParameterEntity = on_get_parameter_entity;
    sax.resolveEntity = on_resolve;
    sax.serror = on_error;

    SaxState st;
    st.limits = limits;
    const char* bytes = reinterpret_cast<const char*>(data.data());   // libxml2 takes char (C API boundary)
    const int head = static_cast<int>(std::min<std::size_t>(data.size(), 4));
    XmlCtxt ctxt(xmlCreatePushParserCtxt(&sax, &st, bytes, head, nullptr));
    if (ctxt.get() == nullptr) return fail("internal", "libxml2 could not start.", 500);
    st.ctxt = ctxt.get();
    xmlCtxtUseOptions(ctxt.get(), XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NOCDATA);
    // xmlCtxtUseOptions may reset handlers for NOCDATA; keep ours.
    ctxt.get()->sax->cdataBlock = on_text;
    ctxt.get()->sax->serror = on_error;
    const int rest = static_cast<int>(data.size()) - head;
    const int rc = xmlParseChunk(ctxt.get(), bytes + head, rest, 1);
    if (st.error) return std::unexpected(*st.error);
    if (rc != 0 || ctxt.get()->wellFormed == 0) {
        const xmlError* e = xmlCtxtGetLastError(ctxt.get());
        const std::string why = e != nullptr && e->message != nullptr ? std::string(text::py_strip(e->message)) : "not well-formed";
        if (e != nullptr && (e->code == XML_ERR_UNDECLARED_ENTITY || e->code == XML_WAR_UNDECLARED_ENTITY))
            return fail("damaged", "The document uses an undefined XML entity.", 422);
        return fail("damaged", std::format("The XML is not well-formed ({}).", why.substr(0, 120)), 422);
    }
    for (auto& c : st.doc.children)
        if (!c.is_text) return std::move(c);
    return fail("damaged", "The XML has no root element.", 422);
}

Status parse_html(std::string_view utf8, HtmlHandler& handler, const HtmlLimits& limits) {
    init_libxml();
    if (utf8.size() > limits.max_input_bytes || !std::in_range<int>(utf8.size()))
        return fail("limit", "The HTML document is too large.", 413);
    if (utf8.empty()) return {};
    HtmlCtxt ctxt;
    if (ctxt.get() == nullptr) return fail("internal", "libxml2 could not start.", 500);
    ctxt.get()->sax->serror = on_error;
    const int opts = HTML_PARSE_RECOVER | HTML_PARSE_NONET | HTML_PARSE_NODEFDTD | HTML_PARSE_NOERROR |
                     HTML_PARSE_NOWARNING | HTML_PARSE_IGNORE_ENC;
    XmlDoc doc(htmlCtxtReadMemory(ctxt.get(), utf8.data(), static_cast<int>(utf8.size()), nullptr, "UTF-8", opts));
    if (doc.get() == nullptr) return fail("damaged", "The HTML could not be parsed.", 422);

    // Iterative walk: enter a node (start event / text), descend to children, then leave (end event).
    std::size_t nodes = 0;
    xmlNodePtr root = doc.get()->children;
    xmlNodePtr cur = root;
    std::vector<XmlAttr> attrs;
    while (cur != nullptr) {
        if (++nodes > limits.max_nodes) return fail("limit", "The HTML has too many nodes.", 413);
        bool descend = false;
        if (cur->type == XML_ELEMENT_NODE) {
            attrs.clear();
            for (xmlAttrPtr a = cur->properties; a != nullptr; a = a->next) {
                std::string value;
                for (xmlNodePtr t = a->children; t != nullptr; t = t->next)
                    if (t->type == XML_TEXT_NODE || t->type == XML_CDATA_SECTION_NODE) value += sv(t->content);
                attrs.push_back(XmlAttr{"", text::ascii_lower(sv(a->name)), std::move(value)});
            }
            const std::string tag = text::ascii_lower(sv(cur->name));
            handler.start(tag, attrs);
            if (cur->children != nullptr) descend = true;
            else if (!is_void(tag)) handler.end(tag);
        } else if (cur->type == XML_TEXT_NODE || cur->type == XML_CDATA_SECTION_NODE) {
            handler.text(sv(cur->content));
        }
        if (descend) {
            cur = cur->children;
            continue;
        }
        // Leave: move to the next sibling, closing finished ancestors on the way up.
        while (cur != nullptr && cur->next == nullptr) {
            cur = cur->parent;
            if (cur == nullptr || cur->type == XML_DOCUMENT_NODE || cur->type == XML_HTML_DOCUMENT_NODE) {
                cur = nullptr;
                break;
            }
            const std::string tag = text::ascii_lower(sv(cur->name));
            if (!is_void(tag)) handler.end(tag);
        }
        if (cur != nullptr) cur = cur->next;
    }
    return {};
}

namespace detail {
std::uint64_t xml_entity_loader_calls() noexcept { return g_loader_calls.load(std::memory_order_relaxed); }
}   // namespace detail

}   // namespace astrala::docs
