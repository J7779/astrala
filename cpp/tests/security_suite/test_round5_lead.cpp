// Port of tests/security/test_round5_lead.py (slice X3).
// Round 5, lead fixes after the review: the rule engine sees a command the way the shell will run it (EXEC-8).
// In process, as the Python file: rules.evaluate -> feat_studiotest::rules::evaluate, tools.command_blocked ->
// feat_studiotest::rules::command_blocked. Python `None` effect = "" here.
#include <string>

#include "astrala/feat_studiotest/rules.hpp"
#include "kit/kit.hpp"

using namespace astrala::kit;
namespace R = astrala::feat_studiotest::rules;

namespace {
const astrala::Json DENY_RM = J(R"([{"tool": "run_command", "effect": "deny", "pattern": "rm *"}])");

std::string effect_of(const std::string& cmd) {
    return R::evaluate(DENY_RM, "run_command", obj({{"command", astrala::Json(cmd)}}), "/tmp").effect;
}
}   // namespace

PARAM_TEST(test_exec8_deny_rule_matches_the_resolved_command, std::string,
           {{"rm -rf x", "rm -rf x"},
            {"/bin/rm -rf x", "/bin/rm -rf x"},
            {"\\rm -rf x", "\\rm -rf x"},
            {"'r'm -rf x", "'r'm -rf x"},
            {"command rm -rf x", "command rm -rf x"},
            {"env A=1 rm -rf x", "env A=1 rm -rf x"},
            {"X=rm; $X -rf x", "X=rm; $X -rf x"},
            {"=rm -rf x", "=rm -rf x"},
            {"noglob rm -rf x", "noglob rm -rf x"},
            {"ls && /bin/rm -rf x", "ls && /bin/rm -rf x"},
            {"echo $(/bin/rm -rf x)", "echo $(/bin/rm -rf x)"}}) {
    ASSERT_MSG(effect_of(param) == "deny", param);
}

PARAM_TEST(test_exec8_other_commands_are_not_denied, std::string,
           {{"ls -la", "ls -la"}, {"echo rm", "echo rm"}, {"git status", "git status"}, {"grep -r rm .", "grep -r rm ."}}) {
    ASSERT_MSG(effect_of(param).empty(), param);   // `is None`
}

TEST(test_exec8_brace_expansion_is_not_let_through) {
    // The program of `{rm,-rf,x}` is decided by the shell: the rule engine may not show it as allowed, and
    // run_command refuses it when deny rules exist (test_round5_exec covers the refusal).
    const auto verdict = R::command_blocked("{rm,-rf,x}", {"rm *"}).first;
    ASSERT_MSG(verdict == "deny" || verdict == "unresolved", verdict);
}

KIT_MAIN
