// Matches: Python 3.14 shlex.shlex.read_token in posix mode with whitespace_split=True and no punctuation_chars
// (what shlex.split builds), shlex.quote, shlex.join. Used by astrala/terminal.py, workspace.py, dataops.py,
// features/devtools.py.
#include "astrala/textlib/shlex.hpp"

namespace astrala::textlib {

Result<std::vector<std::string>> shlex_split(std::string_view s, bool comments) {
    if (s.size() > kShlexMaxInputBytes) return fail("limit", "the command line is too long", 400);
    auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    std::vector<std::string> out;
    std::string token;
    bool quoted = false;
    char state = ' ';          // ' ' whitespace, 'a' word, '\'' or '"' in quotes, '\\' escape
    char escapedstate = ' ';
    std::size_t i = 0;
    auto emit = [&] {
        if (!token.empty() || quoted) out.push_back(token);
        token.clear();
        quoted = false;
    };
    auto skip_line = [&] {
        while (i < s.size() && s[i] != '\n') ++i;
        if (i < s.size()) ++i;
    };
    for (;;) {
        const bool eof = i >= s.size();
        const char c = eof ? '\0' : s[i];
        if (!eof) ++i;
        if (state == ' ') {
            if (eof) break;
            if (ws(c)) {
                if (!token.empty() || quoted) emit();
                continue;
            }
            if (comments && c == '#') {
                skip_line();
                continue;
            }
            if (c == '\\') {
                escapedstate = 'a';
                state = '\\';
            } else if (c == '\'' || c == '"') {
                state = c;
            } else {
                token.push_back(c);
                state = 'a';
            }
        } else if (state == '\'' || state == '"') {
            quoted = true;
            if (eof) return fail("invalid", "No closing quotation", 400);
            if (c == state) {
                state = 'a';
            } else if (c == '\\' && state == '"') {
                escapedstate = state;
                state = '\\';
            } else {
                token.push_back(c);
            }
        } else if (state == '\\') {
            if (eof) return fail("invalid", "No escaped character", 400);
            if ((escapedstate == '\'' || escapedstate == '"') && c != '\\' && c != escapedstate) token.push_back('\\');
            token.push_back(c);
            state = escapedstate;
        } else {   // 'a'
            if (eof) {
                emit();
                break;
            }
            if (ws(c)) {
                state = ' ';
                emit();
                continue;
            }
            if (comments && c == '#') {
                skip_line();
                state = ' ';
                emit();
                continue;
            }
            if (c == '\'' || c == '"') state = c;
            else if (c == '\\') escapedstate = 'a', state = '\\';
            else token.push_back(c);
        }
    }
    return out;
}

std::string shlex_quote(std::string_view s) {
    if (s.empty()) return "''";
    constexpr std::string_view safe = "%+,-./0123456789:=@ABCDEFGHIJKLMNOPQRSTUVWXYZ_abcdefghijklmnopqrstuvwxyz";
    if (s.find_first_not_of(safe) == std::string_view::npos) return std::string(s);
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'') out += "'\"'\"'";
        else out.push_back(c);
    }
    return out + "'";
}

std::string shlex_join(std::span<const std::string> words) {
    std::string out;
    for (std::size_t i = 0; i < words.size(); ++i) out += (i ? " " : "") + shlex_quote(words[i]);
    return out;
}

}   // namespace astrala::textlib
