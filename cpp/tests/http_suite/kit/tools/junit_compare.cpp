// astrala-junit-compare: compare two JUnit XML reports test by test (a pytest --junitxml run of the Python original
// and a kit --junit run of the C++ port). Prints one line per test name: both outcomes and "agree" / "DIFFER".
// Exit 0 when every test is in both reports with the same outcome, 1 otherwise, 2 on a bad file.
//   astrala-junit-compare python.xml cpp.xml
#include <libxml/parser.h>
#include <libxml/tree.h>

#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace {

struct DocFree {
    void operator()(xmlDoc* d) const { xmlFreeDoc(d); }
};

std::string attr(xmlNode* n, const char* name) {
    xmlChar* v = xmlGetProp(n, reinterpret_cast<const xmlChar*>(name));
    if (v == nullptr) return {};
    std::string s(reinterpret_cast<const char*>(v));
    xmlFree(v);
    return s;
}

void walk(xmlNode* n, std::map<std::string, std::string>& out) {
    for (; n != nullptr; n = n->next) {
        if (n->type != XML_ELEMENT_NODE) continue;
        const std::string_view tag = reinterpret_cast<const char*>(n->name);
        if (tag == "testcase") {
            std::string outcome = "passed";
            for (xmlNode* c = n->children; c != nullptr; c = c->next) {
                if (c->type != XML_ELEMENT_NODE) continue;
                const std::string_view ct = reinterpret_cast<const char*>(c->name);
                if (ct == "failure" || ct == "error") outcome = "failed";
                else if (ct == "skipped" && outcome == "passed") outcome = "skipped";
            }
            std::string name = attr(n, "name");
            out[name] = outcome;
        } else {
            walk(n->children, out);
        }
    }
}

bool load(const char* path, std::map<std::string, std::string>& out) {
    std::unique_ptr<xmlDoc, DocFree> doc(xmlReadFile(path, nullptr, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING));
    if (!doc) return false;
    walk(xmlDocGetRootElement(doc.get()), out);
    return true;
}

}   // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s python.xml cpp.xml\n", argv[0]);
        return 2;
    }
    std::map<std::string, std::string> py, cc;
    if (!load(argv[1], py) || !load(argv[2], cc)) {
        std::fprintf(stderr, "cannot read a report\n");
        return 2;
    }
    std::set<std::string> names;
    for (const auto& [k, v] : py) names.insert(k);
    for (const auto& [k, v] : cc) names.insert(k);
    int differ = 0;
    for (const auto& n : names) {
        const std::string a = py.contains(n) ? py[n] : "missing", b = cc.contains(n) ? cc[n] : "missing";
        const bool same = a == b;
        differ += same ? 0 : 1;
        std::printf("%-6s %-8s %-8s %s\n", same ? "agree" : "DIFFER", a.c_str(), b.c_str(), n.c_str());
    }
    std::printf("%zu tests, %d differ\n", names.size(), differ);
    return differ == 0 ? 0 : 1;
}
