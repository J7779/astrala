// Minimal test framework for the Astrala C++ core (no third-party code).
//
//   #include "test.hpp"
//   TEST(json_parses_numbers) { CHECK(x == 1); CHECK_EQ(a, b); REQUIRE(ptr != nullptr); }
//   ASTRALA_TEST_MAIN            // in exactly one .cpp of the test executable
//
// Run one test: ./test_<lib> <substring of its name>.  Exit code 0 only if every check passed.
#pragma once

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <functional>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

#if ASTRALA_WINDOWS
#include "db/win_posix.hpp"   // setenv / unsetenv for the tests (POSIX names over _putenv_s)
#endif

namespace astrala::test {

struct Case {
    std::string_view name;
    std::function<void()> run;
};

inline std::vector<Case>& cases() {
    static std::vector<Case> all;
    return all;
}

inline int& failures() {
    static int n = 0;
    return n;
}

inline std::string& running() {   // the test now running, for the message when the program aborts
    static std::string name;
    return name;
}
extern "C" inline void astrala_test_aborted(int) {   // e.g. a libc++ hardening check
    std::fputs("ABORTED in ", stderr);
    std::fputs(running().c_str(), stderr);
    std::fputs("\n", stderr);
    std::signal(SIGABRT, SIG_DFL);   // and end as without this handler
    std::raise(SIGABRT);
}

struct Abort {};   // thrown by REQUIRE to leave the current test

struct Registrar {
    Registrar(std::string_view name, std::function<void()> run) { cases().push_back({name, std::move(run)}); }
};

inline void report(std::string_view what, std::string_view detail, const std::source_location& at) {
    ++failures();
    std::fputs(std::format("  FAILED {}:{}: {} {}\n", at.file_name(), at.line(), what, detail).c_str(), stderr);
}

template <class T>
std::string show(const T& v) {
    if constexpr (std::formattable<T, char>) {
        return std::format("{}", v);
    } else {
        return "<value>";
    }
}

inline int run_all(int argc, char** argv) {
    const std::string_view filter = argc > 1 ? std::string_view(argv[1]) : std::string_view();
    int ran = 0;
    std::signal(SIGABRT, astrala_test_aborted);
    for (const auto& c : cases()) {
        if (!filter.empty() && c.name.find(filter) == std::string_view::npos) continue;
        const int before = failures();
        ++ran;
        running() = c.name;
        try {
            c.run();
        } catch (const Abort&) {
        } catch (const std::exception& e) {
            report("unexpected exception:", e.what(), std::source_location::current());
        } catch (...) {
            report("unexpected exception", "(unknown type)", std::source_location::current());
        }
        if (failures() != before) std::fputs(std::format("FAIL {}\n", c.name).c_str(), stderr);
    }
    std::fputs(std::format("{} tests, {} failed checks\n", ran, failures()).c_str(), stderr);
    return failures() == 0 && ran > 0 ? 0 : 1;
}

}   // namespace astrala::test

#define TEST(name)                                                                              \
    static void astrala_test_##name();                                                          \
    static const ::astrala::test::Registrar astrala_registrar_##name{#name, astrala_test_##name}; \
    static void astrala_test_##name()

#define CHECK(expr)                                                                                   \
    do {                                                                                              \
        if (!(expr)) ::astrala::test::report("CHECK", #expr, std::source_location::current());        \
    } while (false)

#define CHECK_EQ(a, b)                                                                                \
    do {                                                                                              \
        /* copies: a reference would dangle when an operand is a member of a temporary */          \
        const auto astrala_a = (a);                                                                   \
        const auto astrala_b = (b);                                                                   \
        if (!(astrala_a == astrala_b))                                                                \
            ::astrala::test::report("CHECK_EQ " #a " == " #b,                                         \
                                    std::format("(got {} vs {})", ::astrala::test::show(astrala_a),   \
                                                ::astrala::test::show(astrala_b)),                    \
                                    std::source_location::current());                                 \
    } while (false)

#define REQUIRE(expr)                                                                                 \
    do {                                                                                              \
        if (!(expr)) {                                                                                \
            ::astrala::test::report("REQUIRE", #expr, std::source_location::current());               \
            throw ::astrala::test::Abort{};                                                           \
        }                                                                                             \
    } while (false)

#define ASTRALA_TEST_MAIN \
    int main(int argc, char** argv) { return ::astrala::test::run_all(argc, argv); }
