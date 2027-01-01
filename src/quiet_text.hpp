#pragma once

#include <algorithm>
#include <string>
#include <string_view>

/// Where the comments and strings of SystemVerilog text end, for what has to
/// read the text itself: a `define's body, a file not parsed yet, a line being
/// typed.  What has a syntax tree asks the tree.  The formatter has a lexer of
/// its own.
///
/// Each function answers @p at when nothing of its kind starts there, and the
/// end of the text when it is not closed.

/// Past the comment at @p at: at the end of its line for a `//` one.
inline size_t past_comment(std::string_view text, size_t at) {
    if (at >= text.size() || text[at] != '/')
        return at;
    if (text.compare(at, 2, "//") == 0)
        return std::min(text.find('\n', at), text.size());
    if (text.compare(at, 2, "/*") == 0) {
        const auto end = text.find("*/", at + 2);
        return end == std::string_view::npos ? text.size() : end + 2;
    }
    return at;
}

/// Past the string at @p at.  A `"` one that is not closed ends with its line,
/// unless a backslash carries that on; a `"""` one (1800-2023) holds lines.
inline size_t past_string(std::string_view text, size_t at) {
    if (at >= text.size() || text[at] != '"')
        return at;
    constexpr std::string_view kTriple = "\"\"\"";
    if (text.compare(at, 3, kTriple) == 0) {
        for (at += 3; at < text.size() && text.compare(at, 3, kTriple) != 0; ++at)
            at += text[at] == '\\';
        return std::min(at + 3, text.size());
    }
    for (++at; at < text.size() && text[at] != '"' && text[at] != '\n'; ++at)
        if (text[at] == '\\')
            at += text.compare(at + 1, 2, "\r\n") == 0 ? 2 : 1;
    return std::min(at + 1, text.size());
}

/// Past the comment or string at @p at.
inline size_t past_quiet(std::string_view text, size_t at) {
    // Asked at every character of a file.
    if (text[at] == '/')
        return past_comment(text, at);
    return text[at] == '"' ? past_string(text, at) : at;
}

/// Past the `"...`" of a `define's body at @p at.  Not quiet: the parameters
/// and macros in it are replaced.
inline size_t past_macro_string(std::string_view text, size_t at) {
    if (text.compare(std::min(at, text.size()), 2, "`\"") != 0)
        return at;
    for (at += 2; at < text.size() && text[at] != '\n';) {
        if (text.compare(at, 2, "`\"") == 0)
            return at + 2;
        if (text.compare(at, 4, "`\\`\"") == 0)
            at += 4;
        else if (text[at] == '\\')
            at += text.compare(at + 1, 2, "\r\n") == 0 ? 3 : 2;
        else
            ++at;
    }
    return std::min(at, text.size());
}

/// @p source with its comments and strings turned into spaces, so that nothing in
/// them reads as code.  Every offset and line stays.
inline std::string only_code(std::string_view source) {
    std::string text(source);
    for (size_t at = 0; at < text.size();) {
        const auto past = std::max(past_quiet(text, at), past_macro_string(text, at));
        if (past == at) {
            // The quote of an escaped name opens no string.
            at += text[at] == '\\' ? 2 : 1;
            continue;
        }
        for (; at < past; ++at)
            if (text[at] != '\n')
                text[at] = ' ';
    }
    return text;
}
