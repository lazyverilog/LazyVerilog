#pragma once

// Where a comment ends a line, decided once: every formatter pass that asks what
// a comment is or where the lines around it break asks here.  The answers read
// only a comment's kind and the role SyntaxPass gave it (CommentFacts); WrapPass
// writes them as breaks (WrapMetadata), which the passes after it read.  Guard:
// invariant "only the break API reads a comment's kind and role".

#include "formatter_token.hpp"

namespace svfmt {

inline bool is_comment(const Tok& t) { return t.lex.comment_kind != CommentLexemeKind::None; }
inline bool is_block_comment(const Tok& t) { return t.lex.comment_kind == CommentLexemeKind::Block; }

// What a comment is: the role SyntaxPass gave it, or the one it has since the
// search ended the line after it.
inline CommentRole comment_role(const Tok& t) {
    const CommentRole wrapped = t.mutable_.wrap.comment_role;
    return wrapped != CommentRole::None ? wrapped : t.immutable.comment.role;
}

// A comment with a line of its own.
inline bool is_own_line_comment(const Tok& t) {
    return is_comment(t) && comment_role(t) == CommentRole::OwnLine;
}

// A trailing comment that ends its line, a `//` or not.
inline bool is_line_end_comment(const Tok& t) {
    return is_comment(t) && comment_role(t) == CommentRole::LineEnd;
}

// A comment that stays on the line of the code before it.
inline bool is_trailing_comment(const Tok& t) {
    return is_line_end_comment(t) || (is_comment(t) && comment_role(t) == CommentRole::Trailing);
}

// A block comment that goes with the code after it.
inline bool is_leading_comment(const Tok& t) {
    return is_comment(t) && comment_role(t) == CommentRole::Leading;
}

// Where the line that starts with the code token `code` starts: at the
// comments that lead it, else at `code` itself.  A rule that starts a line at
// an item starts it here.
inline size_t line_first(const TokenStream& tokens, size_t code) {
    while (code > 0 && is_leading_comment(tokens[code - 1]))
        --code;
    return code;
}

// A `//` comment, with a line of its own or not.
inline bool is_line_comment(const Tok& t) { return t.lex.comment_kind == CommentLexemeKind::Line; }

// Whether the line ends after the comment `t`.
inline bool comment_must_break_after(const Tok& t) { return is_own_line_comment(t) || is_line_end_comment(t); }

// Whether a comment starts a line at `tokens[i]`: an own-line comment, or
// whatever follows a trailing `//`.  (A block comment that ends its line only
// ends it: a rule may have put that break there, and code after it is placed by
// that rule.)
inline bool comment_must_break_before(const TokenStream& tokens, size_t i) {
    return is_own_line_comment(tokens[i]) ||
           (i > 0 && is_line_end_comment(tokens[i - 1]) && is_line_comment(tokens[i - 1]));
}

// The breaks above, written for every comment: once, before any other break,
// since the list rules read them.  After this no rule joins a comment to a line
// it must not share: a list rule may clear must_break_before on the token after
// a `//`, whose own must_break_after still ends the line.
inline void write_comment_breaks(TokenStream& tokens, size_t i) {
    // In a macro argument kept as written, code after a `//` keeps the line
    // of the argument; the `//` itself ends it.
    if (is_own_line_comment(tokens[i]) ||
        (!tokens[i].mutable_.macro.suppress_wrapping && comment_must_break_before(tokens, i)))
        tokens[i].mutable_.wrap.must_break_before = true;
    if (comment_must_break_after(tokens[i]))
        tokens[i].mutable_.wrap.must_break_after = true;
}
inline void write_comment_breaks(TokenStream& tokens) {
    for (size_t i = 0; i < tokens.size(); ++i)
        write_comment_breaks(tokens, i);
}

// Gives the comment `i` the role `role`, and the breaks of it.
inline void set_comment_role(TokenStream& tokens, size_t i, CommentRole role) {
    tokens[i].mutable_.wrap.comment_role = role;
    write_comment_breaks(tokens, i);
}

// The search ends the line after the run of block comments `i` is in, which
// starts that line or not; `last`: `i` is the last of them.  The comment is laid
// out from here on as the output reads back.  Returns whether that changed.
inline bool end_line_after_comment(TokenStream& tokens, size_t i, bool starts_line, bool last) {
    const CommentRole role = starts_line ? CommentRole::OwnLine
                             : last      ? CommentRole::LineEnd
                                         : CommentRole::Trailing;
    if (comment_role(tokens[i]) == role)
        return false;
    set_comment_role(tokens, i, role);
    return true;
}

// Gives the tokens from `first` on the breaks in `before` again, but keeps the
// roles `comments` took since (end_line_after_comment()).
inline void restore_breaks(TokenStream& tokens, size_t first, const std::vector<WrapMetadata>& before,
                           const std::vector<size_t>& comments) {
    std::vector<CommentRole> roles;
    for (const size_t c : comments)
        roles.push_back(comment_role(tokens[c]));
    for (size_t n = 0; n < before.size(); ++n)
        tokens[first + n].mutable_.wrap = before[n];
    for (size_t n = 0; n < comments.size(); ++n)
        set_comment_role(tokens, comments[n], roles[n]);
}

// Takes back a break after / before one token, but not one the token has for
// being a comment.  (The token after a `//` loses its must_break_before; the
// `//` keeps its must_break_after.)
inline void drop_break_after(Tok& t) { t.mutable_.wrap.must_break_after = comment_must_break_after(t); }
inline void drop_break_before(Tok& t) { t.mutable_.wrap.must_break_before = is_own_line_comment(t); }

// Where the line of the code token `a` ends when it ends after `a`: the last
// of the comments that trail it.  `end /* p_next */ // combinational` is one
// line; a comment that leads the code after it starts the next one, and an item
// after a comma or an opener starts its line at line_first().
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

// Takes back the break between the list items around `comma`, wherever it went:
// `item`, the first code token after it, goes on the comma's line with the
// comments between them.
inline void join_item(TokenStream& tokens, size_t comma, size_t item) {
    clear_break_after(tokens, comma);
    for (size_t k = comma + 1; k <= item; ++k)
        drop_break_before(tokens[k]);
}

// Whether a comment sits between `a` and the next code token.
inline bool comment_before_next_code(const TokenStream& tokens, size_t a) {
    for (size_t k = a + 1; k < tokens.size() && !is_code_token(tokens[k]); ++k)
        if (is_comment(tokens[k]))
            return true;
    return false;
}

// Whether the brackets `open` opens hold a `//`, at any depth.
inline bool holds_line_comment(const TokenStream& tokens, size_t open) {
    const size_t close = tokens[open].immutable.syntax.matching_token;
    for (size_t k = open + 1; close != npos && k < close; ++k)
        if (is_line_comment(tokens[k]))
            return true;
    return false;
}

// Whether a comment ends a line inside the brackets `open` opens: a `//` or an
// own-line comment at the list's own depth, or at any depth when `any_depth`.
// One in a format-off region counts too, since the region ends its lines the
// same way.
inline bool forces_break_inside(const TokenStream& tokens, size_t open, bool any_depth) {
    const size_t close = tokens[open].immutable.syntax.matching_token;
    for (size_t k = open + 1; close != npos && k < close; ++k)
        if (comment_must_break_after(tokens[k]) && (any_depth || at_list_depth(tokens, open, k)))
            return true;
    return false;
}

} // namespace svfmt
