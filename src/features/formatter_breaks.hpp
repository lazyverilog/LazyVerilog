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

// The breaks above, written for every comment: once, before any other break,
// since the list rules read them.  After this no rule takes back a comment's
// own break (drop_break_after(), drop_break_before()).
inline void write_comment_breaks(TokenStream& tokens) {
    for (size_t i = 0; i < tokens.size(); ++i) {
        // In a macro argument kept as written, only the `//` breaks its line.
        if (is_own_line_comment(tokens[i]) ||
            (!tokens[i].mutable_.macro.suppress_wrapping && comment_must_break_before(tokens, i)))
            tokens[i].mutable_.wrap.must_break_before = true;
        if (comment_must_break_after(tokens[i]))
            tokens[i].mutable_.wrap.must_break_after = true;
    }
}

// Takes back a break after / before one token, but not a comment's own.
inline void drop_break_after(Tok& t) { t.mutable_.wrap.must_break_after = comment_must_break_after(t); }
inline void drop_break_before(Tok& t) { t.mutable_.wrap.must_break_before = is_own_line_comment(t); }

// Where the line of the code token `a` ends when it ends after `a`: the last
// of the comments that trail it.  `end /* p_next */ // combinational` is one
// line.
inline size_t line_break_slot(const TokenStream& tokens, size_t a) {
    size_t slot = a;
    for (size_t j = a + 1; j < tokens.size(); ++j) {
        if (is_passthrough(tokens[j]))
            continue;
        if (!is_trailing_comment(tokens[j]))
            break;
        slot = j;
    }
    return slot;
}

// Ends the line of the code token `a` after it, at its line_break_slot().
inline void request_break_after(TokenStream& tokens, size_t a) {
    const size_t slot = line_break_slot(tokens, a);
    for (size_t k = a; k < slot; ++k)
        if (k == a || is_trailing_comment(tokens[k]))
            drop_break_after(tokens[k]);
    tokens[slot].mutable_.wrap.must_break_after = true;
}

// Takes back a break requested after the code token `a`, whichever of the
// comments up to the next code token it went after.
inline void clear_break_after(TokenStream& tokens, size_t a) {
    drop_break_after(tokens[a]);
    for (size_t k = a + 1; k < tokens.size() && !is_code_token(tokens[k]); ++k)
        if (is_trailing_comment(tokens[k]))
            drop_break_after(tokens[k]);
}

} // namespace svfmt
