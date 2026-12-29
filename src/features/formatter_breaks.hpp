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

// A comment with a line of its own.
inline bool is_own_line_comment(const Tok& t) {
    return is_comment(t) && t.immutable.comment.role == CommentRole::OwnLine;
}

// A comment that stays on the line of the code before it.
inline bool is_trailing_comment(const Tok& t) {
    return is_comment(t) && t.immutable.comment.role == CommentRole::Trailing;
}

// A `//` comment, with a line of its own or not.
inline bool is_line_comment(const Tok& t) { return t.lex.comment_kind == CommentLexemeKind::Line; }

// A trailing `//` comment: it takes the rest of its line, so a token put after
// it on that line would become comment text.
inline bool ends_line_comment(const Tok& t) {
    return is_trailing_comment(t) && is_line_comment(t);
}

// A comment between an operator and its operand: the line may end before it.
inline bool leads_operand(const Tok& t) { return t.immutable.comment.lead == CommentLead::Operand; }

// Whether a comment starts a line at `tokens[i]`: an own-line comment, or
// whatever follows a trailing `//`.
inline bool comment_must_break_before(const TokenStream& tokens, size_t i) {
    return is_own_line_comment(tokens[i]) || (i > 0 && ends_line_comment(tokens[i - 1]));
}

// Whether the line ends after the comment `t`: one with a line of its own, a
// `//`, or one that describes the list item before its comma (`a, /* x */` / `b`).
inline bool comment_must_break_after(const Tok& t) {
    return is_own_line_comment(t) || ends_line_comment(t) || t.immutable.comment.ends_item;
}

// The breaks above, written for every comment: once, before any other break,
// since the list rules read them.  After this no rule joins a comment to a line
// it must not share: a list rule may clear must_break_before on the token after
// a `//`, whose own must_break_after still ends the line.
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

// Takes back a break after / before one token, but not one the token has for
// being a comment.  (The token after a `//` loses its must_break_before; the
// `//` keeps its must_break_after.)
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

// Whether a comment sits between `a` and the next code token.
inline bool comment_before_next_code(const TokenStream& tokens, size_t a) {
    for (size_t k = a + 1; k < tokens.size() && !is_code_token(tokens[k]); ++k)
        if (is_comment(tokens[k]))
            return true;
    return false;
}

// Whether a comment ends a line inside the brackets `open` opens
// (comment_must_break_after()): one at the list's own depth, or at any depth
// when `any_depth`.  One in a format-off region counts too, since the region ends its lines the
// same way, unless `regions` is false (classify_list()).
inline bool forces_break_inside(const TokenStream& tokens, size_t open, bool any_depth, bool regions = true) {
    const size_t close = tokens[open].immutable.syntax.matching_token;
    for (size_t k = open + 1; close != npos && k < close; ++k)
        if (comment_must_break_after(tokens[k]) && (any_depth || at_list_depth(tokens, open, k)) &&
            (regions || !is_passthrough(tokens[k])))
            return true;
    return false;
}

// Where the line break after a list item's comma goes: after the comments
// that trail the comma on its line, up to one that ends the line or one an
// own-line comment follows.  A block comment with code after it leads the
// next item instead (comments_leading()).  An instance port connection
// keeps its comma's first comment too, unless it began the next
// connection's line (`a,` / `/* x */ .b(b)`), so the next `.port` starts its
// line where aligned columns can reach it.
inline size_t comma_break_slot(const TokenStream& tokens, WrapListKind kind, size_t comma) {
    size_t first = npos;
    for (size_t c = comma + 1; c < tokens.size() && !is_code_token(tokens[c]); ++c) {
        const Tok& t = tokens[c];
        // It and the comments after it are the next item's.
        if (is_own_line_comment(t) || t.immutable.comment.lead != CommentLead::None)
            break;
        if (!is_trailing_comment(t))
            continue;
        if (first == npos)
            first = c;
        if (comment_must_break_after(t) ||
            (c + 1 < tokens.size() && is_own_line_comment(tokens[c + 1])))
            return c;
    }
    return first != npos && kind == WrapListKind::InstancePorts ? first : comma;
}

// Ends the line of a list item after its comma, at its comma_break_slot().
inline void request_break_after_comma(TokenStream& tokens, WrapListKind kind, size_t comma) {
    tokens[comma_break_slot(tokens, kind, comma)].mutable_.wrap.must_break_after = true;
}

// The first token on the line of the item `item` starts, the line before it
// ending after `slot`: `item`, or the block comments right before it.
inline size_t comments_leading(const TokenStream& tokens, size_t slot, size_t item) {
    size_t first = item;
    while (first > slot + 1 && is_trailing_comment(tokens[first - 1]) && !comment_must_break_after(tokens[first - 1]))
        --first;
    return first;
}

// The first token on the line of the list item `item` starts, after its list's `comma`.
inline size_t list_line_start(const TokenStream& tokens, WrapListKind kind, size_t comma, size_t item) {
    return comments_leading(tokens, comma_break_slot(tokens, kind, comma), item);
}

} // namespace svfmt
