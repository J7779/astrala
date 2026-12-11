// XML and HTML parsing of untrusted input over the system libxml2 (2.9.13 in the macOS 27 SDK).
//
// XML (parse_xml): SAX2 parser building a small tree of our own. A document type declaration is refused outright
// (no internal subset, so no entity definitions, no parameter entities, no billion laughs); only the five predefined
// entities and character references are decoded. XML_PARSE_NONET is set, entity substitution (NOENT), DTD loading
// and XInclude are not, XML_PARSE_HUGE is not (libxml2 keeps its own 10 MB text-node and depth limits), and the
// process-wide external entity loader is replaced by one that refuses every request. Input size, depth, node count
// and attribute count are capped before or while parsing.
//
// HTML (parse_html): libxml2's lenient HTML parser (htmlCtxtReadMemory) on UTF-8 text with HTML_PARSE_NONET,
// HTML_PARSE_NODEFDTD, no error output and the document's own charset hints ignored; the tree is walked without
// recursion and reported as start / text / end events (tag names lower-case, as libxml2 and Python's HTMLParser
// report them).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::docs {

inline constexpr std::size_t kXmlMaxInputBytes = 64ull * 1024 * 1024;
inline constexpr std::size_t kXmlMaxDepth = 256;
inline constexpr std::size_t kXmlMaxNodes = 4'000'000;
inline constexpr std::size_t kXmlMaxAttributes = 512;     // per element
inline constexpr std::size_t kHtmlMaxInputBytes = 32ull * 1024 * 1024;
inline constexpr std::size_t kHtmlMaxNodes = 4'000'000;

struct XmlLimits {
    std::size_t max_input_bytes = kXmlMaxInputBytes;
    std::size_t max_depth = kXmlMaxDepth;
    std::size_t max_nodes = kXmlMaxNodes;
    std::size_t max_attributes = kXmlMaxAttributes;
};

struct XmlAttr {
    std::string ns;      // namespace URI ("" for none)
    std::string name;    // local name
    std::string value;   // decoded
};

// An element (name, namespace, attributes, children) or a text node (text). Comments and processing
// instructions are dropped; CDATA sections become text.
struct XmlNode {
    bool is_text = false;
    std::string ns;        // element: namespace URI
    std::string name;      // element: local name
    std::string text;      // text node: decoded UTF-8
    std::vector<XmlAttr> attrs;
    std::vector<XmlNode> children;

    // Value of the attribute with this local name and no namespace (ElementTree's el.get(name)).
    [[nodiscard]] std::optional<std::string_view> attr(std::string_view local) const noexcept;
    // Value of the first attribute with this local name in any namespace.
    [[nodiscard]] std::optional<std::string_view> attr_any_ns(std::string_view local) const noexcept;
    // Text before the first child element (ElementTree's el.text), "" when there is none.
    [[nodiscard]] std::string leading_text() const;
};

// Parses a whole XML document and returns its root element. Errors: "damaged" (not well-formed, or a DOCTYPE /
// entity declaration, which are refused), "limit" (input size, depth, nodes, attributes).
[[nodiscard]] Result<XmlNode> parse_xml(std::span<const std::byte> data, const XmlLimits& limits = {});

// Calls f(node) for the node and every descendant in document order (ElementTree's iter()), without recursion.
template <class F>
void xml_iter(const XmlNode& root, F&& f) {
    std::vector<const XmlNode*> todo{&root};
    while (!todo.empty()) {
        const XmlNode* n = todo.back();
        todo.pop_back();
        f(*n);
        for (auto it = n->children.rbegin(); it != n->children.rend(); ++it) todo.push_back(&*it);
    }
}

struct HtmlLimits {
    std::size_t max_input_bytes = kHtmlMaxInputBytes;
    std::size_t max_nodes = kHtmlMaxNodes;
};

// Receives the events of parse_html.
class HtmlHandler {
public:
    HtmlHandler() = default;
    HtmlHandler(const HtmlHandler&) = delete;
    HtmlHandler& operator=(const HtmlHandler&) = delete;
    virtual ~HtmlHandler() = default;
    virtual void start(std::string_view tag, std::span<const XmlAttr> attrs) = 0;
    virtual void end(std::string_view tag) = 0;
    virtual void text(std::string_view data) = 0;
};

// Parses HTML (UTF-8) leniently and reports the tree as events. Void elements (br, img, meta, ...) get no end
// event, like Python's HTMLParser for `<br>`. Errors: "limit" (input size, node count), "damaged" (libxml2 could
// not build a document at all).
[[nodiscard]] Status parse_html(std::string_view utf8, HtmlHandler& handler, const HtmlLimits& limits = {});

namespace detail {
// Times libxml2 asked the process-wide external entity loader for something (for tests; every request is refused).
[[nodiscard]] std::uint64_t xml_entity_loader_calls() noexcept;
}   // namespace detail

}   // namespace astrala::docs
