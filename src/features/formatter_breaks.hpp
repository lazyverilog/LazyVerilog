#pragma once

// Where a comment ends a line, decided once: every pass that asks about a
// comment's line breaks asks here.  The answers read only a comment's kind and
// the role SyntaxPass gave it (CommentFacts); WrapPass writes them as breaks
// (WrapMetadata), which the passes after it read.

#include "formatter_token.hpp"

namespace svfmt {

// A comment with a line of its own.
inline bool is_own_line_comment(const Tok& t) {
    return t.lex.comment_kind != CommentLexemeKind::None && t.immutable.comment.role == CommentRole::OwnLine;
}

// A comment that stays on the line of the code before it.
inline bool is_trailing_comment(const Tok& t) {
    return t.lex.comment_kind != CommentLexemeKind::None && t.immutable.comment.role == CommentRole::Trailing;
}

// A trailing `//` comment: it takes the rest of its line, so a token put after
// it on that line would become comment text.
inline bool ends_line_comment(const Tok& t) {
    return is_trailing_comment(t) && t.lex.comment_kind == CommentLexemeKind::Line;
}

// Whether a comment starts a line at `tokens[i]`: an own-line comment, or
// whatever follows a trailing `//`.
inline bool comment_must_break_before(const TokenStream& tokens, size_t i) {
    return is_own_line_comment(tokens[i]) || (i > 0 && ends_line_comment(tokens[i - 1]));
}

// Whether the line ends after the comment `t`.
inline bool comment_must_break_after(const Tok& t) {
    return is_own_line_comment(t) || ends_line_comment(t);
}

} // namespace svfmt
