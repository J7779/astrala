// WP-16 feat_devtools tests. The trampoline mode first: the interpreter's rlimits are applied by this binary.
#include "astrala/proc/guardian.hpp"
#include "test.hpp"

int main(int argc, char** argv) {
    if (auto code = astrala::proc::run_builtin_mode(argc, argv)) return *code;
    return ::astrala::test::run_all(argc, argv);
}
