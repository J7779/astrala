// Test kit (NP-08): a pytest-like runner on top of cpp/tests/test.hpp.
//
//   #include "kit/kit.hpp"
//   TEST(test_rules_crud_and_isolation) { ... CHECK / CHECK_EQ / REQUIRE / ASSERT_MSG ... }
//   PARAM_TEST(test_limits, int, {{"1", 1}, {"7", 7}}) { CHECK(param > 0); }     // test_limits[1], test_limits[7]
//   KIT_MAIN                                                                       // instead of ASTRALA_TEST_MAIN
//
// What it adds to test.hpp:
// - one line per test: "PASSED name", "FAILED name", "SKIPPED name: reason" (pytest -rA style) and a summary;
// - kit::skip(reason) (pytest.skip): the test counts as skipped, not passed;
// - module fixtures (pytest scope="module"): kit::fixture<T>("name", factory) builds T once on first use, every
//   later test gets the same object; if building it failed, every test that asks for it fails ("ERROR" in pytest);
//   fixtures are destroyed in reverse order after the last test (the yield / finally part = T's destructor);
// - PARAM_TEST (pytest.mark.parametrize) with pytest-style ids "name[id]";
// - command line: test_x [substring] | -k <substring> | --list | --junit <file.xml>;
// - exit code 0 when nothing failed, 77 when every selected test was skipped (ctest SKIP_RETURN_CODE), 1 otherwise.
#pragma once

#include <format>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "test.hpp"

namespace astrala::kit {

// Thrown by skip(); the runner reports the test as skipped. Not a std::exception on purpose.
struct Skipped {
    std::string reason;
};

// pytest.skip(reason): leaves the current test as skipped.
[[noreturn]] void skip(std::string_view reason);

// pytest.fail(message): fails the current test with a message and leaves it.
[[noreturn]] void fail(std::string_view message);

// The name of the test that is running (empty outside a test).
[[nodiscard]] std::string_view current_test_name();

// Runs every registered test with the rules above. Call from main (KIT_MAIN does).
int run_main(int argc, char** argv);

namespace detail {
struct FixtureSlot {
    std::string name;
    std::shared_ptr<void> object;   // type-erased; destroyed in reverse order of creation by run_main
    std::string error;              // non-empty: building it failed with this message
    bool built = false;
};
// The slot for `name` (created on first use). Slots are never removed before the end of run_main.
FixtureSlot& fixture_slot(std::string_view name);
std::recursive_mutex& fixture_mutex();
void fixture_built(std::string_view name);   // records creation order for teardown
// Keeps a test name alive for test.hpp's registry (which stores string_views).
std::string_view intern(std::string name);
}   // namespace detail

// The module fixture `name` of type T, built by `make` on first use (pytest scope="module").
template <class T, class Make>
T& fixture(std::string_view name, Make&& make) {
    std::scoped_lock lock(detail::fixture_mutex());
    auto& slot = detail::fixture_slot(name);
    if (slot.built) {
        if (!slot.error.empty()) throw std::runtime_error(std::format("fixture {} failed earlier: {}", name, slot.error));
        return *static_cast<T*>(slot.object.get());
    }
    slot.built = true;
    slot.error = "(failed while being built)";
    try {
        std::shared_ptr<T> made = make();
        if (!made) throw std::runtime_error("fixture factory returned nothing");
        slot.object = made;
        slot.error.clear();
        detail::fixture_built(name);
        return *made;
    } catch (const std::exception& e) {
        slot.error = e.what();
        throw;
    } catch (const Skipped& s) {
        slot.error = "skipped: " + s.reason;
        slot.built = false;   // a skipped fixture skips every user again
        throw;
    }
}

// Registers parametrized cases "name[id]" (see PARAM_TEST).
template <class P>
struct ParamRegistrar {
    ParamRegistrar(std::string_view name, std::initializer_list<std::pair<std::string, P>> cases, void (*fn)(const P&)) {
        for (const auto& [id, value] : cases) {
            const std::string_view full = detail::intern(std::format("{}[{}]", name, id));
            ::astrala::test::cases().push_back({full, [fn, value] { fn(value); }});
        }
    }
};

}   // namespace astrala::kit

// Python `assert expr, message`: fails and leaves the test, printing the message (any std::format-able value).
#define ASSERT_MSG(expr, msg)                                                                                  \
    do {                                                                                                      \
        if (!(expr)) {                                                                                        \
            ::astrala::test::report("ASSERT " #expr, ::astrala::test::show(msg), std::source_location::current()); \
            throw ::astrala::test::Abort{};                                                                   \
        }                                                                                                     \
    } while (false)

// pytest.mark.parametrize: PARAM_TEST(test_name, Type, {{"id", value}, ...}) { ... uses `param` ... }
#define PARAM_TEST(name, P, ...)                                                                              \
    static void kit_param_test_##name(const P& param);                                                       \
    static const ::astrala::kit::ParamRegistrar<P> kit_param_reg_##name{#name, __VA_ARGS__, kit_param_test_##name}; \
    static void kit_param_test_##name([[maybe_unused]] const P& param)

#define KIT_MAIN \
    int main(int argc, char** argv) { return ::astrala::kit::run_main(argc, argv); }
