// Internal: the Unicode steps of the IDNA nameprep (RFC 3491) that need system Unicode data: full case folding, then
// NFKC. macOS: CoreFoundation (unicode_apple.cpp); elsewhere: ICU (unicode_icu.cpp). Same inputs, same results.
#pragma once

#include <string>
#include <string_view>

#include "astrala/base/result.hpp"

namespace astrala::netclient::detail {

// Case-folds and NFKC-normalises UTF-8 text; returns the code points. Errors ("invalid"): input that is not valid
// UTF-8 ("The host name is not valid UTF-8."), a conversion failure.
[[nodiscard]] Result<std::u32string> fold_nfkc(std::string_view utf8);

}   // namespace astrala::netclient::detail
