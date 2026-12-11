// Portable pieces of the sandbox (see sandbox.hpp): the private profile file.
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <format>

#include "astrala/proc/sandbox.hpp"
#include "platform.hpp"

namespace astrala::proc::detail {

Status write_new_private_file(const std::filesystem::path& path, std::string_view bytes) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return fail("io", std::format("cannot create the sandbox profile: {}", std::strerror(errno)));
    UniqueFd owned(fd);
    std::string_view rest = bytes;
    while (!rest.empty()) {
        const auto n = ::write(owned.get(), rest.data(), rest.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail("io", "cannot write the sandbox profile");
        rest.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
}

}   // namespace astrala::proc::detail
