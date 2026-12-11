// Windows only, for tests: setenv / unsetenv over _putenv_s (which also updates the process environment that child
// processes and GetEnvironmentVariableW see). Included by the test folders of the db, crypto, buildtools and feature
// libraries; no effect elsewhere.
#pragma once

#if ASTRALA_WINDOWS
#include <cstdlib>
#include <string>

inline int setenv(const char* name, const char* value, int overwrite) {
    if (overwrite == 0 && std::getenv(name) != nullptr) return 0;
    return ::_putenv_s(name, value) == 0 ? 0 : -1;
}
inline int unsetenv(const char* name) { return ::_putenv_s(name, "") == 0 ? 0 : -1; }
#endif
