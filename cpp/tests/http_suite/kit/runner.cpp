// Test kit: the pytest-like runner (one result line per test, skips, module fixtures, JUnit XML).
#include "kit/runner.hpp"

#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>

#include "kit/env.hpp"
#include "kit/lifecycle.hpp"

namespace astrala::kit {

namespace {

thread_local std::string g_current;   // name of the running test (runner thread)

struct Outcome {
    std::string name, status, message;   // status: passed | failed | skipped
    double seconds = 0;
};

std::string xml_escape(std::string_view s) {
    std::string out;
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20 && c != '\n' && c != '\t') out += ' ';
                else out.push_back(c);
        }
    }
    return out;
}

struct Fixtures {
    std::recursive_mutex mu;
    std::map<std::string, detail::FixtureSlot, std::less<>> slots;   // guarded by mu
    std::vector<std::string> order;                                  // creation order (guarded by mu)
    std::deque<std::string> names;                                   // interned test names (stable addresses)
};

Fixtures& fixtures() {
    static Fixtures f;
    return f;
}

void teardown_fixtures() {
    auto& f = fixtures();
    std::scoped_lock lock(f.mu);
    for (auto it = f.order.rbegin(); it != f.order.rend(); ++it) {
        auto s = f.slots.find(*it);
        if (s != f.slots.end()) s->second.object.reset();
    }
    f.order.clear();
}

}   // namespace

void skip(std::string_view reason) { throw Skipped{std::string(reason)}; }

void fail(std::string_view message) {
    ::astrala::test::report("fail:", message, std::source_location::current());
    throw ::astrala::test::Abort{};
}

std::string_view current_test_name() { return g_current; }

namespace detail {
FixtureSlot& fixture_slot(std::string_view name) {
    auto& f = fixtures();
    auto it = f.slots.find(name);
    if (it == f.slots.end()) it = f.slots.emplace(std::string(name), FixtureSlot{std::string(name), {}, {}, false}).first;
    return it->second;
}
std::recursive_mutex& fixture_mutex() { return fixtures().mu; }
void fixture_built(std::string_view name) { fixtures().order.emplace_back(name); }
std::string_view intern(std::string name) {
    auto& f = fixtures();
    std::scoped_lock lock(f.mu);
    f.names.push_back(std::move(name));
    return f.names.back();
}
}   // namespace detail

int run_main(int argc, char** argv) {
    std::string filter, junit;
    bool list = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--list") list = true;
        else if (a == "-k" && i + 1 < argc) filter = argv[++i];
        else if (a == "--junit" && i + 1 < argc) junit = argv[++i];
        else if (!a.starts_with("-")) filter = std::string(a);
        else {
            std::fputs(std::format("usage: {} [substring] [-k substring] [--list] [--junit file.xml]\n", argv[0]).c_str(), stderr);
            return 2;
        }
    }
    auto& all = ::astrala::test::cases();
    if (list) {
        for (const auto& c : all) std::puts(std::string(c.name).c_str());
        return 0;
    }
    std::vector<Outcome> outcomes;
    int failed = 0, skipped = 0, passed = 0;
    for (const auto& c : all) {
        if (!filter.empty() && c.name.find(filter) == std::string_view::npos) continue;
        g_current = std::string(c.name);
        const int before = ::astrala::test::failures();
        const auto t0 = std::chrono::steady_clock::now();
        Outcome o{std::string(c.name), "passed", {}, 0};
        try {
            c.run();
        } catch (const Skipped& s) {
            o.status = "skipped";
            o.message = s.reason;
        } catch (const ::astrala::test::Abort&) {
        } catch (const std::exception& e) {
            ::astrala::test::report("unexpected exception:", e.what(), std::source_location::current());
            o.message = e.what();
        } catch (...) {
            ::astrala::test::report("unexpected exception", "(unknown type)", std::source_location::current());
        }
        if (::astrala::test::failures() != before) {
            o.status = "failed";
            if (o.message.empty()) o.message = "assertion failed (see the FAILED lines above)";
        }
        o.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (o.status == "passed") ++passed;
        else if (o.status == "skipped") ++skipped;
        else ++failed;
        if (o.status == "skipped") std::fprintf(stderr, "SKIPPED %s: %s\n", o.name.c_str(), o.message.c_str());
        else std::fprintf(stderr, "%s %s (%.1fs)\n", o.status == "passed" ? "PASSED" : "FAILED", o.name.c_str(), o.seconds);
        outcomes.push_back(std::move(o));
        g_current.clear();
    }
    teardown_fixtures();
    // Nothing a test started may outlive the run (servers, fakes, child processes).
    const auto left = lifecycle_leftovers();
    for (const auto& l : left) {
        std::fprintf(stderr, "LEFT BEHIND %s\n", l.c_str());
        ++failed;
        outcomes.push_back({"<teardown>", "failed", "left behind: " + l, 0});
    }
    std::fprintf(stderr, "%d passed, %d failed, %d skipped\n", passed, failed, skipped);
    if (!junit.empty()) {
        std::ofstream out(junit, std::ios::trunc);
        out << std::format("<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<testsuites><testsuite name=\"{}\" tests=\"{}\" "
                           "failures=\"{}\" skipped=\"{}\">\n",
                           xml_escape(argv[0]), outcomes.size(), failed, skipped);
        for (const auto& o : outcomes) {
            out << std::format("<testcase classname=\"cpp\" name=\"{}\" time=\"{:.3f}\">", xml_escape(o.name), o.seconds);
            if (o.status == "failed") out << std::format("<failure message=\"{}\"/>", xml_escape(o.message));
            if (o.status == "skipped") out << std::format("<skipped message=\"{}\"/>", xml_escape(o.message));
            out << "</testcase>\n";
        }
        out << "</testsuite></testsuites>\n";
    }
    // $ASTRALA_KIT_RESULTS_DIR: one line per test ("passed|failed|skipped<TAB>name<TAB>message") in
    // <dir>/<program name>.tsv, so a ctest run leaves per-test results without --junit on every command line.
    if (const auto dir = getenv_str("ASTRALA_KIT_RESULTS_DIR"); dir && !dir->empty()) {
        std::ofstream out(std::filesystem::path(*dir) / (std::filesystem::path(argc > 0 ? argv[0] : "run").filename().string() + ".tsv"),
                          std::ios::trunc);
        for (const auto& o : outcomes) {
            std::string msg = o.message.substr(0, 600);
            for (char& ch : msg)
                if (ch == '\n' || ch == '\t' || ch == '\r') ch = ' ';
            out << o.status << '\t' << o.name << '\t' << msg << '\n';
        }
    }
    if (failed > 0) return 1;
    if (passed == 0 && skipped > 0) return 77;
    return passed > 0 ? 0 : 1;
}

}   // namespace astrala::kit
