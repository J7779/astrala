// XML / HTML hardening tests: entity attacks are refused without expansion and without any file or network access.
#if ASTRALA_WINDOWS
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <format>
#include <fstream>
#include <string>

#include "astrala/docs/xml.hpp"
#include "fixture.hpp"
#include "test.hpp"

using namespace astrala::docs;
using docs_test::bytes;

namespace {

// A loopback listener on an ephemeral port; connected() says whether anybody connected.
#if ASTRALA_WINDOWS
class Listener {
public:
    Listener() {
        WSADATA wsa{};
        (void)::WSAStartup(MAKEWORD(2, 2), &wsa);
        s_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        int len = sizeof a;
        // sockaddr casts are the BSD socket API boundary.
        (void)::bind(s_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        (void)::listen(s_, 8);
        (void)::getsockname(s_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        u_long nonblocking = 1;
        (void)::ioctlsocket(s_, static_cast<long>(FIONBIO), &nonblocking);
    }
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;
    ~Listener() {
        (void)::closesocket(s_);
        (void)::WSACleanup();
    }
    [[nodiscard]] int port() const { return port_; }
    [[nodiscard]] bool connected() const {
        const SOCKET c = ::accept(s_, nullptr, nullptr);
        if (c != INVALID_SOCKET) {
            (void)::closesocket(c);
            return true;
        }
        return false;
    }

private:
    SOCKET s_ = INVALID_SOCKET;
    int port_ = 0;
};
#else
class Listener {
public:
    Listener() {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        socklen_t len = sizeof a;
        // sockaddr casts are the BSD socket API boundary.
        (void)::bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a);
        (void)::listen(fd_, 8);
        (void)::getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        (void)::fcntl(fd_, F_SETFL, O_NONBLOCK);
    }
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;
    ~Listener() { ::close(fd_); }
    [[nodiscard]] int port() const { return port_; }
    [[nodiscard]] bool connected() const {
        const int c = ::accept(fd_, nullptr, nullptr);
        if (c >= 0) {
            ::close(c);
            return true;
        }
        return false;
    }

private:
    int fd_ = -1;
    int port_ = 0;
};
#endif

std::string secret_file() {
    auto p = docs_test::scratch() / "xxe-secret.txt";
    std::ofstream(p) << "TOP-SECRET-MARKER";
    return p.string();
}

}   // namespace

TEST(xml_tree_entities_namespaces_cdata) {
    const std::string doc =
        "<?xml version='1.0' encoding='UTF-8'?><!-- c --><r xmlns='urn:a' xmlns:x='urn:x' a='1 &amp; 2 &lt;3&gt;' x:id='7'>"
        "lead &amp; &#233;&#x20AC;<b>in</b>tail<![CDATA[<raw>&amp;]]><?pi x?><x:c/></r>";
    auto r = parse_xml(bytes(doc));
    REQUIRE(r.has_value());
    CHECK_EQ(r->name, std::string("r"));
    CHECK_EQ(r->ns, std::string("urn:a"));
    CHECK(r->attr("a") == std::optional<std::string_view>("1 & 2 <3>"));
    CHECK(!r->attr("id").has_value());
    CHECK(r->attr_any_ns("id") == std::optional<std::string_view>("7"));
    CHECK_EQ(r->leading_text(), std::string("lead & é€"));
    std::string all;
    xml_iter(*r, [&](const XmlNode& n) {
        if (n.is_text) all += n.text;
        else all += "<" + n.name + ">";
    });
    CHECK_EQ(all, std::string("<r>lead & é€<b>intail<raw>&amp;<c>"));
}

TEST(xml_refuses_doctype_entities_and_never_fetches) {
    Listener net;
    const std::string secret = secret_file();
    const std::string url = std::format("http://127.0.0.1:{}/x", net.port());
    const std::uint64_t before = detail::xml_entity_loader_calls();
    const std::string attacks[] = {
        "<?xml version='1.0'?><!DOCTYPE d [<!ENTITY a 'aaaaaaaaaa'><!ENTITY b '&a;&a;&a;&a;&a;&a;&a;&a;&a;&a;'>"
        "<!ENTITY c '&b;&b;&b;&b;&b;&b;&b;&b;&b;&b;'><!ENTITY d '&c;&c;&c;&c;&c;&c;&c;&c;&c;&c;'>]><d>&d;&d;&d;</d>",
        std::format("<!DOCTYPE d [<!ENTITY x SYSTEM 'file://{}'>]><d>&x;</d>", secret),
        std::format("<!DOCTYPE d [<!ENTITY x SYSTEM '{}'>]><d>&x;</d>", url),
        std::format("<!DOCTYPE d [<!ENTITY % p SYSTEM '{}'> %p;]><d/>", url),
        std::format("<!DOCTYPE d SYSTEM '{}'><d/>", url),
        std::format("<!DOCTYPE d PUBLIC '-//x//y' 'file://{}'><d>&undefined;</d>", secret),
        "<d>&undefined;</d>",
        std::format("<d xmlns:xi='http://www.w3.org/2001/XInclude'><xi:include href='file://{}' parse='text'/></d>", secret),
    };
    for (const auto& a : attacks) {
        auto r = parse_xml(bytes(a));
        if (a.find("XInclude") != std::string::npos) {
            REQUIRE(r.has_value());   // XInclude is never processed: the element stays an element
            std::string text;
            xml_iter(*r, [&](const XmlNode& n) { text += n.text; });
            CHECK(text.find("TOP-SECRET") == std::string::npos);
            continue;
        }
        REQUIRE(!r.has_value());
        CHECK_EQ(r.error().code, std::string("damaged"));
        CHECK(r.error().message.find("TOP-SECRET") == std::string::npos);
    }
    CHECK(!net.connected());
    CHECK_EQ(detail::xml_entity_loader_calls(), before);
}

TEST(xml_depth_nodes_attributes_size_limits) {
    std::string deep;
    for (int i = 0; i < 100000; ++i) deep += "<a>";
    auto r = parse_xml(bytes(deep));
    CHECK(!r.has_value());
    std::string ok;
    for (int i = 0; i < 200; ++i) ok += "<a>";
    ok += "x";
    for (int i = 0; i < 200; ++i) ok += "</a>";
    CHECK(parse_xml(bytes(ok)).has_value());
    CHECK(!parse_xml(bytes(ok), XmlLimits{.max_depth = 100}).has_value());
    std::string wide = "<r>";
    for (int i = 0; i < 5000; ++i) wide += "<c/>";
    wide += "</r>";
    auto w = parse_xml(bytes(wide), XmlLimits{.max_nodes = 1000});
    REQUIRE(!w.has_value());
    CHECK_EQ(w.error().code, std::string("limit"));
    std::string attrs = "<r";
    for (int i = 0; i < 600; ++i) attrs += std::format(" a{}='x'", i);
    attrs += "/>";
    CHECK(!parse_xml(bytes(attrs)).has_value());
    CHECK(!parse_xml(bytes(std::string(100, ' ')), XmlLimits{.max_input_bytes = 50}).has_value());
    CHECK(!parse_xml(bytes("")).has_value());
    CHECK(!parse_xml(bytes("<a/><b/>")).has_value());
    CHECK(!parse_xml(bytes("<a>\xff\xfe</a>")).has_value());
}

TEST(xml_truncation_and_mutation_loop) {
    const std::string seed = docs_test::fixture("report.docx").empty()
                                 ? std::string()
                                 : std::string("<?xml version='1.0'?><w:document xmlns:w='urn:w'><w:body><w:p><w:r><w:t "
                                               "xml:space='preserve'> a &amp; b</w:t><w:tab/></w:r></w:p><w:tbl><w:tr><w:tc>"
                                               "<w:p><w:r><w:t>c&#233;</w:t></w:r></w:p></w:tc></w:tr></w:tbl></w:body></w:document>");
    REQUIRE(!seed.empty());
    for (std::size_t n = 0; n <= seed.size(); ++n) (void)parse_xml(bytes(std::string_view(seed).substr(0, n)));
    docs_test::Rng rng(0x5eed0002);
    std::size_t parsed = 0;
    for (int i = 0; i < 5000; ++i) parsed += parse_xml(bytes(docs_test::mutate(seed, rng))).has_value() ? 1 : 0;
    CHECK(parsed > 0);
}

namespace {

struct Recorder final : HtmlHandler {
    std::string log;
    void start(std::string_view tag, std::span<const XmlAttr> attrs) override {
        log += "<" + std::string(tag);
        for (const auto& a : attrs) log += " " + a.name + "=" + a.value;
        log += ">";
    }
    void end(std::string_view tag) override { log += "</" + std::string(tag) + ">"; }
    void text(std::string_view t) override { log += t; }
};

}   // namespace

TEST(html_events_and_lockdown) {
    Listener net;
    const std::string secret = secret_file();
    const std::uint64_t before = detail::xml_entity_loader_calls();
    Recorder r;
    const std::string page = std::format(
        "<!DOCTYPE html SYSTEM 'http://127.0.0.1:{}/dtd'><html><head><meta charset='latin-1'><TITLE>T &amp; C</TITLE>"
        "<link rel=stylesheet href='http://127.0.0.1:{}/s.css'></head><body><P CLASS=x>a&nbsp;b<br>c &eacute; &#x1F600;"
        "<img src='file://{}'><script>if (a < b) x()</script></body></html>",
        net.port(), net.port(), secret);
    REQUIRE(parse_html(page, r).has_value());
    CHECK(r.log.find("<title>T & C</title>") != std::string::npos);
    CHECK(r.log.find("<p class=x>a b<br>c é \U0001F600<img src=") != std::string::npos);
    CHECK(r.log.find("<script>if (a < b) x()</script>") != std::string::npos);
    CHECK(r.log.find("</br>") == std::string::npos);
    CHECK(r.log.find("TOP-SECRET") == std::string::npos);
    CHECK(!net.connected());
    CHECK_EQ(detail::xml_entity_loader_calls(), before);
}

TEST(html_deep_nesting_large_and_mutation) {
    std::string deep;
    for (int i = 0; i < 200000; ++i) deep += "<div>";
    deep += "x";
    Recorder r;
    CHECK(parse_html(deep, r).has_value());
    Recorder big;
    CHECK(!parse_html(std::string(100, 'x'), big, HtmlLimits{.max_input_bytes = 10}).has_value());
    const std::string seed = "<html><head><title>t</title></head><body><nav>n</nav><main><h2>h</h2><p>p &amp; q<a href='x'>l</a>"
                             "</p><ul><li>1<li>2</ul><table><tr><td>c</table></main><script>s</script></body></html>";
    for (std::size_t n = 0; n <= seed.size(); ++n) {
        Recorder t;
        (void)parse_html(std::string_view(seed).substr(0, n), t);
    }
    docs_test::Rng rng(0x5eed0003);
    for (int i = 0; i < 5000; ++i) {
        Recorder t;
        (void)parse_html(docs_test::mutate(seed, rng), t);
    }
    CHECK(true);
}
