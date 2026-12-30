// Test helper for the stand-in programs: their standard streams carry the bytes as they are. Windows would write "\r\n"
// for "\n" and end the input at the first 0x1A byte.
#pragma once

#if ASTRALA_WINDOWS
#include <fcntl.h>
#include <io.h>
#endif

namespace astrala::testing {

inline void binary_stdio() {
#if ASTRALA_WINDOWS
    for (const int fd : {0, 1, 2}) (void)::_setmode(fd, _O_BINARY);
#endif
}

}   // namespace astrala::testing
