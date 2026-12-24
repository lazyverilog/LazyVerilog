#pragma once

#include "formatter_items.hpp"
#include "formatter_line_breaker.hpp"
#include "formatter_token.hpp"
#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace svfmt {

using TK = slang::parsing::TokenKind;

inline bool kind_is(const Tok& t, TK k) { return t.lex.kind == k; }
inline bool is_passthrough(const Tok& t) { return t.lex.is_whitespace_sensitive; }
inline size_t last_newline_offset(std::string_view text) {
    for (size_t n = text.size(); n > 0; --n)
        if (text[n - 1] == '\n')
            return n - 1;
    return std::string_view::npos;
}

// Whether BlankLinePass puts blank lines before `tokens[i]`.  It reads only
// immutable facts, so a pass that runs earlier -- AlignPass, walking the lines
// the renderer will emit -- can ask it too: a blank line also breaks the line.
inline bool is_blank_line_boundary(const TokenStream& tokens, size_t i) {
    const Tok& t = tokens[i];
    int boundary_newlines = t.immutable.input_trivia.original_newlines_before;

    // Passthrough tokens are rendered verbatim, so a physical item
    // boundary can be split across the previous token's immutable text
    // and this token's ordinary leading trivia.  This happens for
    // multiline macro definitions frozen as one whitespace-sensitive
    // directive:
    //
    //   `define FOO \
    //     foo();\n
    //   \n
    //   `define BAR ...
    //
    // The first newline is part of the raw `define token; the second
    // is the gap before `define BAR.  Together they represent one
    // blank separator line.  Keep this policy here rather than
    // inventing lexer-side pending trivia after a token has already
    // been emitted.
    if (i > 0 && is_passthrough(tokens[i - 1]) && !tokens[i - 1].lex.text.empty() &&
        tokens[i - 1].lex.text.back() == '\n')
        boundary_newlines += 1;

    return boundary_newlines > 1 &&
           t.immutable.syntax.paren_depth == 0 &&
           t.immutable.syntax.brace_depth == 0;
}
inline int token_width(const Tok& t) {
    if (t.lex.columns < 0)
        t.lex.columns = text_columns(t.lex.text);
    return t.lex.columns;
}

inline bool is_control_keyword(TK k) { return has_trait(k, ControlWithHeader); }
inline bool is_open_block(TK k) { return has_trait(k, OpensBlock); }
inline bool is_outer_open(TK k) { return has_trait(k, OuterOpen); }
inline bool is_close_block(TK k) { return has_trait(k, ClosesBlock); }
inline bool is_outer_close(TK k) { return has_trait(k, OuterClose); }
// Design units that are also ordinary blocks elsewhere in the passes:
// `default_indent_level_inside_outmost_block` treats them as units.
inline bool is_block_design_unit_open(TK k) { return has_trait(k, BlockDesignUnitOpen); }
inline bool closes_design_unit(TK k) { return has_trait(k, ClosesDesignUnit); }
// Keywords that never stand inside a paren, bracket or brace: SyntaxPass
// drops any group still open there (broken code).  `interface` and
// `function`/`task` are left out -- they appear in port lists and modports.
inline bool is_unit_level_sync_keyword(TK k) { return has_trait(k, UnitLevelSync); }
// Never inside a paren or bracket, but a brace may hold them.
inline bool is_statement_sync_keyword(TK k) { return has_trait(k, StatementSync); }
inline bool no_space_before(TK k) {
    return k == TK::CloseParenthesis || k == TK::CloseBracket || k == TK::CloseBrace ||
           k == TK::Semicolon || k == TK::Comma || k == TK::Dot || k == TK::DoubleColon ||
           k == TK::PlusColon || k == TK::MinusColon;
}
inline bool no_space_after(TK k) {
    return k == TK::OpenParenthesis || k == TK::OpenBracket || k == TK::OpenBrace ||
           k == TK::ApostropheOpenBrace || k == TK::IntegerBase ||
           k == TK::Dot || k == TK::DoubleColon || k == TK::Hash || k == TK::Apostrophe;
}
inline bool wants_before(const std::string& mode) { return mode == "before" || mode == "both"; }
inline bool wants_after(const std::string& mode) { return mode == "after" || mode == "both"; }

inline bool is_single_stmt_control(TK k) { return has_trait(k, SingleStatementControl); }
// The token form also turns away an intra-assignment `repeat`, which
// controls no statement.
inline bool is_single_stmt_control(const Tok& t) {
    return is_single_stmt_control(t.lex.kind) && t.immutable.syntax.role != TokenRole::IntraAssignRepeat;
}
inline bool is_procedural_block_keyword(TK k) { return has_trait(k, ProceduralBlock); }

// Would `a` written directly before `b` lex differently -- some operator
// starting inside `a` running on into `b` (`&` `&b` -> `&&`, `^` `~b` -> `^~`,
// `-` `-b` -> `--`)?  Maximal munch is the only way two adjacent operators
// can merge, so this is the whole question.
inline bool operators_would_merge(std::string_view a, std::string_view b) {
    static constexpr std::string_view kOps[] = {
        "**", "==", "!=", "===", "!==", "==?", "!=?", "<=", ">=", "&&", "||",
        "~&", "~|", "~^", "^~", "<<", ">>", "<<<", ">>>", "->", "<->", "->>",
        "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=",
        ">>=", "<<<=", ">>>=", "+:", "-:", "::", "&&&", "|->", "|=>", "=>",
        "*>", "(*", "*)", "//", "/*", "@@", "##", "#-#", "#=#", ".*",
    };
    for (size_t p = 0; p < a.size(); ++p) {
        const size_t tail = a.size() - p;
        for (std::string_view op : kOps) {
            if (op.size() <= tail || op.substr(0, tail) != a.substr(p))
                continue;
            if (b.substr(0, op.size() - tail) == op.substr(tail))
                return true;
        }
    }
    return false;
}
inline bool can_begin_unary_expression(TK k) {
    // SystemVerilog unary operators include the arithmetic signs, logical and
    // bitwise negation, and reduction operators.  Some of these tokens are also
    // binary operators (`+`, `-`, `&`, `|`, `^`), so `is_unary_op` deliberately
    // does not classify them globally as unary.  This helper is used only in
    // the syntactic slot immediately after a binary operator, where another
    // expression operand is expected and these tokens can start that operand.
    return k == TK::Plus || k == TK::Minus ||
           k == TK::And || k == TK::Or || k == TK::Xor ||
           k == TK::Tilde || k == TK::Exclamation ||
           k == TK::TildeAnd || k == TK::TildeOr ||
           k == TK::TildeXor || k == TK::XorTilde ||
           k == TK::DoublePlus || k == TK::DoubleMinus;
}
inline bool is_type_keyword(TK k) { return has_trait(k, TypeKeyword); }


inline bool is_code_token(const Tok& t) {
    return t.lex.comment_kind == CommentLexemeKind::None && !t.lex.is_directive && !is_passthrough(t);
}

// `if`/`else`/`case`/`endcase` used as property operators
// (`assert property (@(posedge c) if (a) b else c);`).  They take none of the
// statement layout their procedural spellings get.
//
// A property `case` outside every parenthesis is the exception.  Its items
// each end in a `;` and so end their lines whatever is decided here; treated
// as an operator it kept its first item on the header's line and the rest
// unindented.  It is laid out as the block it is written as.
//
// A randsequence production's `if`/`else`/`repeat` choose between
// productions the same way (`first: if (a) x else y;`), and its `case` is a
// block like the property one.
//
// SyntaxPass writes the answer as TokenRole::PropertyOperator; read that.
inline bool is_property_operator_keyword(const Tok& t) {
    const TK k = t.lex.kind;
    if (t.immutable.syntax.in_production)
        return k == TK::IfKeyword || k == TK::ElseKeyword || k == TK::RepeatKeyword;
    if (!t.immutable.syntax.in_property_expr)
        return false;
    if (k == TK::CaseKeyword || k == TK::EndCaseKeyword)
        return t.immutable.syntax.paren_depth > 0;
    return k == TK::IfKeyword || k == TK::ElseKeyword;
}

inline size_t prev_code(const TokenStream& tokens, size_t before) {
    before = std::min(before, tokens.size());
    for (size_t n = before; n > 0; --n) {
        size_t i = n - 1;
        if (is_code_token(tokens[i]))
            return i;
    }
    return npos;
}

// A unary operator directly followed by the start of its operand, where
// closing the gap would re-lex the pair as another token: `~ &a` (`~&`),
// `- -b` (`--`), `^ ~a` (`^~`), `& &b` (`&&`).
inline bool unary_pair_merges(TK l, TK t) {
    switch (l) {
    case TK::Plus: case TK::DoublePlus:
        return t == TK::Plus || t == TK::DoublePlus;
    case TK::Minus: case TK::DoubleMinus:
        return t == TK::Minus || t == TK::DoubleMinus;
    case TK::And: case TK::TildeAnd:
        return t == TK::And;
    case TK::Or: case TK::TildeOr:
        return t == TK::Or;
    case TK::Xor: case TK::TildeXor: case TK::XorTilde:
        return t == TK::Tilde || t == TK::TildeAnd || t == TK::TildeOr || t == TK::TildeXor;
    case TK::Tilde:
        return t == TK::And || t == TK::Or || t == TK::Xor || t == TK::XorTilde;
    default:
        return false;
    }
}

// A deferred assertion's `final` (`assert final (c);`, also `assume`/
// `cover`): it has no body, only the assertion's condition.
inline bool is_deferred_assertion_final(const TokenStream& tokens, size_t idx) {
    if (idx >= tokens.size() || !kind_is(tokens[idx], TK::FinalKeyword))
        return false;
    const size_t p = prev_code(tokens, idx);
    return p != npos && has_trait(tokens[p].lex.kind, FinalHostAssertion);
}

// `initial`/`always*`/`final` opening a procedural block; a deferred
// assertion's `final` is not one.  SyntaxPass writes the answer as
// TokenRole::Process; read that.
inline bool is_procedural_block_at(const TokenStream& tokens, size_t idx) {
    if (idx >= tokens.size() || !is_procedural_block_keyword(tokens[idx].lex.kind))
        return false;
    // `s_eventually always a`, `property p; always a; endproperty` -- inside a
    // property `always` is an operator (IEEE 1800 16.12.11), not a process.
    if (kind_is(tokens[idx], TK::AlwaysKeyword) && tokens[idx].immutable.syntax.in_property_expr)
        return false;
    return !is_deferred_assertion_final(tokens, idx);
}


// SyntaxPass writes the answer as TokenRole::ForkBlock; read that.
inline bool is_fork_block_open(const TokenStream& tokens, size_t fork_idx) {
    if (fork_idx >= tokens.size() || !kind_is(tokens[fork_idx], TK::ForkKeyword))
        return false;

    // `fork` is a block opener in a fork-join statement:
    //
    //   fork
    //     a();
    //     b();
    //   join_any
    //
    // But the same keyword also appears in statement forms that do *not* open
    // a scope:
    //
    //   wait fork;
    //   disable fork;
    //
    // Keep the token-kind predicate (`is_open_block`) broad enough to describe
    // SystemVerilog block keywords, then apply this contextual guard at actual
    // token sites that mutate wrap/indent metadata.  That preserves correct
    // scope tracking for real fork blocks without regressing the non-opening
    // control statements above.
    size_t prev = prev_code(tokens, fork_idx);
    return prev == npos ||
           (!kind_is(tokens[prev], TK::WaitKeyword) &&
            !kind_is(tokens[prev], TK::DisableKeyword));
}

inline bool is_covergroup_sample_function_header(const TokenStream& tokens, size_t function_idx) {
    if (function_idx >= tokens.size() || !kind_is(tokens[function_idx], TK::FunctionKeyword))
        return false;

    // SystemVerilog has a contextual `function` use in covergroup headers:
    //
    //   covergroup cg with function sample(...);
    //   covergroup cg @(posedge clk) with function sample(...);
    //
    // That `function` declares the covergroup's sample method signature.  It is
    // not a function body and has no matching `endfunction`, so treating it as
    // the ordinary `function ... endfunction` block opener leaves the formatter
    // with one stale indent level until `endgroup`.
    //
    // Keep the recognition deliberately structural and narrow:
    //   * the immediate previous code token must be `with`;
    //   * scanning backward within the same semicolon-delimited header must
    //     reach `covergroup`.
    //
    // This avoids suppressing real function declarations elsewhere, and it also
    // avoids broad "inside covergroup" heuristics that could misclassify a
    // future/extension construct in the covergroup body.
    size_t with_idx = prev_code(tokens, function_idx);
    if (with_idx == npos || !kind_is(tokens[with_idx], TK::WithKeyword))
        return false;

    for (size_t n = with_idx; n > 0; --n) {
        size_t i = n - 1;
        if (!is_code_token(tokens[i]))
            continue;
        if (kind_is(tokens[i], TK::Semicolon) ||
            kind_is(tokens[i], TK::EndGroupKeyword) ||
            is_outer_close(tokens[i].lex.kind) ||
            is_close_block(tokens[i].lex.kind))
            return false;
        if (kind_is(tokens[i], TK::CoverGroupKeyword))
            return true;
    }
    return false;
}

inline size_t next_code(const TokenStream& tokens, size_t first, size_t end);

// A `function`/`task` that is only a prototype, or a `typedef class`.  The
// qualifiers that make a prototype sit between the keyword and the previous
// item boundary: `extern`, `pure virtual`, `import "DPI-C" context c_name =`,
// `export "DPI-C"`, and a modport's `import`/`export`.  SyntaxPass writes the
// answer as TokenRole::Prototype; read that.
inline bool is_prototype_at(const TokenStream& tokens, size_t idx) {
    if (idx >= tokens.size())
        return false;
    const TK k = tokens[idx].lex.kind;
    if (k == TK::ClassKeyword) {
        size_t p = prev_code(tokens, idx);
        if (p != npos && kind_is(tokens[p], TK::InterfaceKeyword))
            p = prev_code(tokens, p);
        return p != npos && kind_is(tokens[p], TK::TypedefKeyword);
    }
    if (k != TK::FunctionKeyword && k != TK::TaskKeyword)
        return false;
    for (size_t p = prev_code(tokens, idx); p != npos; p = prev_code(tokens, p)) {
        switch (tokens[p].lex.kind) {
        case TK::ExternKeyword: case TK::PureKeyword: case TK::ImportKeyword:
        case TK::ExportKeyword:
            return true;
        case TK::VirtualKeyword: case TK::StaticKeyword: case TK::ProtectedKeyword:
        case TK::LocalKeyword: case TK::ContextKeyword: case TK::ForkJoinKeyword:
        case TK::StringLiteral: case TK::Identifier: case TK::Equals:
            continue;
        default:
            return false;
        }
    }
    return false;
}

// A keyword that starts a design unit.  SyntaxPass writes the answer as
// TokenRole::DesignUnitOpen; read that.
inline bool opens_design_unit_at(const TokenStream& tokens, size_t idx) {
    if (idx >= tokens.size())
        return false;
    // `typedef class c;` is a prototype; `interface class` opens at `class`.
    if (is_block_design_unit_open(tokens[idx].lex.kind))
        return !is_prototype_at(tokens, idx);
    if (!is_outer_open(tokens[idx].lex.kind))
        return false;
    const size_t p = prev_code(tokens, idx);
    if (p != npos && kind_is(tokens[p], TK::ExternKeyword))
        return false; // `extern module m (...);` has no body
    if (!kind_is(tokens[idx], TK::InterfaceKeyword))
        return true;
    if (p != npos && kind_is(tokens[p], TK::VirtualKeyword))
        return false;
    // A generic interface port, `module m (interface g, interface.mst h)`:
    // the keyword is the port's type and starts a list item, never a unit.
    if (p != npos && (kind_is(tokens[p], TK::OpenParenthesis) || kind_is(tokens[p], TK::Comma)))
        return false;
    const size_t n = next_code(tokens, idx + 1, tokens.size());
    return !(n != npos && (kind_is(tokens[n], TK::ClassKeyword) || kind_is(tokens[n], TK::Dot)));
}

// A clocking declaration names its event: `[default|global] clocking [cb]
// @(...)`.  `default clocking cb;` and a modport's `clocking cb` only refer
// to one and have no `endclocking`.
inline bool declares_clocking_block(const TokenStream& tokens, size_t idx) {
    if (idx >= tokens.size() || !kind_is(tokens[idx], TK::ClockingKeyword))
        return false;
    size_t n = next_code(tokens, idx + 1, tokens.size());
    if (n != npos && kind_is(tokens[n], TK::Identifier))
        n = next_code(tokens, n + 1, tokens.size());
    return n != npos && kind_is(tokens[n], TK::At);
}

inline size_t next_code(const TokenStream& tokens, size_t first, size_t end) {
    end = std::min(end, tokens.size());
    for (size_t i = first; i < end; ++i)
        if (is_code_token(tokens[i]))
            return i;
    return npos;
}

// The code token before `i` / the first one in [first, end), for a decision
// about layout: a width or a column, where a line breaks, the shape of an
// item inside a list already classified, or the spacing a neighbour's facts
// ask for.  Neither stops at a line end.  What a token is -- its role, its
// bracket's kind -- is a SyntaxPass fact, which a consumer reads; a consumer
// walks to a neighbour only through these and bracket_owner(), so the test
// "invariant: consumers do not classify tokens" can tell the two apart.
inline size_t layout_prev(const TokenStream& tokens, size_t i) { return prev_code(tokens, i); }
inline size_t layout_next(const TokenStream& tokens, size_t first, size_t end) {
    return next_code(tokens, first, end);
}

// The code token right before an opening bracket: the keyword, name or macro
// the bracket belongs to (`if (`, `while (`, `f(`, `` `M( ``, `new [`, the `#`
// of `#(`).  A consumer reads that token's facts: its role -- never its kind
// or its traits, which would classify the bracket in the consumer.  The test
// "invariant: consumers do not classify tokens" bans `kind_is(tokens[` and
// `has_trait(tokens[` on any of these three.
inline size_t bracket_owner(const TokenStream& tokens, size_t open) { return prev_code(tokens, open); }

// A delay's `(`, `#(d) x = 1;`: a Grouping whose `#` is a DelayHash.  It is
// laid out and measured as a `#(...)` list.
inline bool opens_delay(const TokenStream& tokens, size_t open) {
    if (!kind_is(tokens[open], TK::OpenParenthesis) || tokens[open].immutable.syntax.bracket != BracketKind::Grouping)
        return false;
    const size_t hash = bracket_owner(tokens, open);
    return hash != npos && tokens[hash].immutable.syntax.role == TokenRole::DelayHash;
}

// A loop over the top level of a stretch steps over each bracket group in
// one go, from its opener to its closer: what lies between is nested, and the
// closer ends the group at the stretch's own level.  A closer whose opener
// lies outside the stretch is no group of it and reads as a plain token.
// (This replaces hand-counted paren/bracket/brace depths, which ignored such
// a closer the same way.)
inline bool opens_group(const Tok& t) {
    return kind_is(t, TK::OpenParenthesis) || kind_is(t, TK::OpenBracket) || kind_is(t, TK::OpenBrace) ||
           kind_is(t, TK::ApostropheOpenBrace);
}

// The closer of the group `open` starts, when it closes before `end`; npos
// when the group runs past `end` or never closes, so the rest of the stretch
// is nested.
inline size_t group_close_before(const TokenStream& tokens, size_t open, size_t end) {
    const size_t close = tokens[open].immutable.syntax.matching_token;
    return close == npos || close <= open || close >= end ? npos : close;
}

// The same, walking back: the opener of the group
// `close` ends, when it opens at or after `begin`; npos otherwise.
inline size_t group_open_from(const TokenStream& tokens, size_t close, size_t begin) {
    const size_t open = tokens[close].immutable.syntax.matching_token;
    return open == npos || open >= close || open < begin ? npos : open;
}

// Which header owns a brace-less body is the item parser's to say: it writes
// ItemBody::BraceLess on the header item's first token, and the body is the
// header's first item, one level deeper.  (A header that owns a block --
// `if (c) begin`, `case (s)`, `module m;` -- is ItemBody::Block: the block
// indents its own items.  An assertion's action is ItemBody::Action, at the
// assertion's own level.)

// Per header (its first token): the first code token of the brace-less body
// it owns, npos for every other token.  Comments, directives and verbatim
// text before the body are items of the body too, but no code.
inline std::vector<size_t> brace_less_body_starts(const TokenStream& tokens) {
    std::vector<size_t> out(tokens.size(), npos);
    for (size_t i = 0; i < tokens.size(); ++i) {
        const SyntaxFacts& s = tokens[i].immutable.syntax;
        const size_t h = s.item_parent;
        if (s.starts_item && h != npos && out[h] == npos && is_code_token(tokens[i]) &&
            tokens[h].immutable.syntax.item_body == ItemBody::BraceLess)
            out[h] = i;
    }
    return out;
}

// Body start -> body end for every brace-less body: the body runs from its
// first item -- an own-line comment before its statement included -- to the
// last code token before an item at its header's level or above.  A token
// starts at most one body (its item has one parent); several can end on one
// (`for (..) if (..) x;`).
inline std::unordered_map<size_t, size_t> brace_less_bodies(const TokenStream& tokens) {
    std::unordered_map<size_t, size_t> out;
    std::vector<char> owns(tokens.size(), 0); // per header: its first item was seen
    struct Body {
        size_t start;
        uint16_t header_level;
    };
    std::vector<Body> open;
    size_t last_code = npos;
    auto close = [&] {
        if (last_code != npos && last_code >= open.back().start)
            out[open.back().start] = last_code;
        open.pop_back();
    };
    for (size_t i = 0; i < tokens.size(); ++i) {
        const SyntaxFacts& s = tokens[i].immutable.syntax;
        const bool code = is_code_token(tokens[i]);
        if (code)
            while (!open.empty() && s.item_level <= open.back().header_level)
                close();
        const size_t h = s.item_parent;
        if (s.starts_item && h != npos && !owns[h]) {
            owns[h] = 1;
            if (tokens[h].immutable.syntax.item_body == ItemBody::BraceLess)
                open.push_back({i, tokens[h].immutable.syntax.item_level});
        }
        if (code)
            last_code = i;
    }
    while (!open.empty())
        close();
    return out;
}

inline bool is_declaration_keyword(TK k) {
    return is_port_direction(k) || is_type_keyword(k) || k == TK::ParameterKeyword ||
           k == TK::LocalParamKeyword || k == TK::VarKeyword || k == TK::ConstKeyword;
}

inline bool starts_module_like_header(TK k) { return has_trait(k, ModuleLikeHeader); }

// Drive and charge strength keywords: `(strong0, weak1)`, `trireg (small)`.
inline bool is_strength_keyword(TK k) {
    switch (k) {
        case TK::Supply0Keyword: case TK::Supply1Keyword:
        case TK::Strong0Keyword: case TK::Strong1Keyword:
        case TK::Pull0Keyword: case TK::Pull1Keyword:
        case TK::Weak0Keyword: case TK::Weak1Keyword:
        case TK::HighZ0Keyword: case TK::HighZ1Keyword:
        case TK::SmallKeyword: case TK::MediumKeyword: case TK::LargeKeyword:
            return true;
        default:
            return false;
    }
}

// Does the `{` at `brace` open a constraint block?  `constraint c {`, and
// inside such a block (`open` holds the braces open before `brace`) the
// body of `foreach (...)`, `if (...)` or `else`, whatever it holds.
inline bool opens_constraint_block(const TokenStream& tokens, size_t brace, const std::vector<size_t>& open) {
    auto constraint_brace = [&](size_t b) {
        const size_t name = prev_code(tokens, b);
        const size_t kw = name == npos ? npos : prev_code(tokens, name);
        return name != npos && kind_is(tokens[name], TK::Identifier) && kw != npos &&
               kind_is(tokens[kw], TK::ConstraintKeyword);
    };
    if (constraint_brace(brace))
        return true;
    // Only inside a constraint block: `if (a) {b, c} = 2;` in a procedural
    // block is a concatenation.
    if (open.empty() || tokens[open.back()].immutable.syntax.bracket != BracketKind::BraceBlock ||
        std::none_of(open.begin(), open.end(), constraint_brace))
        return false;
    const size_t p = prev_code(tokens, brace);
    if (p == npos)
        return false;
    if (kind_is(tokens[p], TK::ElseKeyword))
        return true;
    if (!kind_is(tokens[p], TK::CloseParenthesis))
        return false;
    const size_t o = tokens[p].immutable.syntax.matching_token;
    const size_t kw = o == npos ? npos : prev_code(tokens, o);
    return kw != npos && has_trait(tokens[kw].lex.kind, ConstraintControl);
}

// `cp: coverpoint {a, b};` -- a coverpoint samples an expression, and that
// expression may open with a concatenation.  A bins body follows the
// expression, so its `{` comes after an operand; one that follows the keyword
// or an operator is still part of the expression.
inline bool follows_coverpoint_expression(const TokenStream& tokens, size_t keyword, size_t brace) {
    const size_t before = prev_code(tokens, brace);
    return before != npos && before != keyword && !kind_is(tokens[before], TK::Comma) &&
           !kind_is(tokens[before], TK::OpenParenthesis) && !kind_is(tokens[before], TK::Question) &&
           !kind_is(tokens[before], TK::Colon) && !is_binary_op(tokens[before].lex.kind);
}

inline int snap_to_grid(int value, int indent_size) {
    if (indent_size <= 0) return value;
    return ((value + indent_size - 1) / indent_size) * indent_size;
}

inline int option_width(int value, const FormatOptions& opts) {
    return opts.tab_align ? snap_to_grid(value, opts.indent_size) : value;
}

// A section's natural width: its widest text plus the blank after it.  A
// section no line fills takes no blank either -- `input  logic  clk` got one
// for its empty packed dimension.
inline int empty_or_gap(int widest) { return widest > 0 ? widest + 1 : 0; }

// One column of an aligned group.  Members are measured with
// rendered_width(); the column is at least `min_width` and, unless adaptive,
// as wide as the widest member, so every row shares it.  Grid snapping stays
// with the caller: aligners snap different parts of a row.
struct AlignField {
    int min_width;
    bool adaptive;
    int widest;
    AlignField(int min, bool adaptive_) : min_width(min), adaptive(adaptive_), widest(min) {}
    void add(int w) { widest = std::max(widest, w); }
    int width(int own) const { return adaptive ? std::max(min_width, own) : widest; }
};

// A token printed on the line it shares with its neighbours: code, or a
// block comment that keeps its place.  A line comment ends its line.
inline bool prints_inline(const Tok& t) {
    return is_code_token(t) || (t.lex.comment_kind == CommentLexemeKind::Block && !is_passthrough(t) &&
                                last_newline_offset(t.lex.text) == std::string_view::npos);
}

inline int spacing_gap(const TokenStream& tokens, size_t i, const FormatOptions& opts);

// WrapPass's estimate of the width of [first, end) printed on one line, the
// gap before `first` left out.  It runs before SpacingPass, so it asks
// spacing_gap() -- the rule SpacingPass prints with -- for every gap; any
// other estimate let a call that fit break, or one that did not stay whole.
// Later passes measure with rendered_width().
inline int compact_width(const TokenStream& tokens, size_t first, size_t end, const FormatOptions& opts) {
    int w = 0;
    bool first_tok = true;
    end = std::min(end, tokens.size());
    for (size_t i = first; i < end; ++i) {
        const Tok& t = tokens[i];
        if (!prints_inline(t)) continue;
        if (!first_tok)
            w += spacing_gap(tokens, i, opts);
        w += token_width(t);
        first_tok = false;
    }
    return w;
}

// Width of [first, end) as the renderer will print it on one line: token text
// plus the gaps SpacingPass decided.  AlignPass runs after SpacingPass, so it
// measures what will actually be emitted.  It used to measure with a private
// copy of the spacing rules, which knew nothing of case-item colons or based
// literals (`4'h12: yy` measured 10 wide and rendered 9) and so misplaced the
// columns it was computing.  A block comment inside the range is printed
// too: `#10 /* wait */ v = 1;` measured its LHS as `#10 v`.
inline int rendered_width(const TokenStream& tokens, size_t first, size_t end) {
    int w = 0;
    bool first_code = true;
    end = std::min(end, tokens.size());
    for (size_t i = first; i < end; ++i) {
        const Tok& t = tokens[i];
        const bool inline_comment = t.lex.comment_kind == CommentLexemeKind::Block && !is_passthrough(t) &&
                                    !t.mutable_.comment.force_own_line && !t.mutable_.wrap.must_break_before &&
                                    last_newline_offset(t.lex.text) == std::string_view::npos;
        if (!is_code_token(t) && !inline_comment) continue;
        if (!first_code)
            w += t.mutable_.space.spaces_before;
        w += token_width(t);
        first_code = false;
    }
    return w;
}

// A format-on marker, a format-off marker and the frozen body between them
// are rendered verbatim and each ends its line.  They carry no wrap flags, so
// a walk back to "the start of this line" has to stop at them explicitly, or
// the first statement after a disabled region is measured -- and indented --
// from inside that region.
inline bool ends_verbatim_line(const Tok& t) {
    return t.lex.is_format_on_marker || t.lex.is_format_off_marker || t.lex.is_disabled_region_body;
}

// The blank a delimiter at `delim` cannot do without: 1 after an escaped
// identifier, which only whitespace ends (`\bus+1 ;`).  A delimiter column
// counts it as part of the field before it.
inline int escaped_name_gap(const TokenStream& tokens, size_t delim) {
    const size_t before = delim == npos || delim == 0 ? npos : layout_prev(tokens, delim);
    return before != npos && tokens[before].lex.is_escaped_identifier ? 1 : 0;
}

// A line `var_declaration.align` takes, as AlignPass reads it from the lines
// it renders.
struct VarDeclLine {
    size_t first{npos};
    size_t end{npos};
    size_t semi{npos};
    size_t eq{npos};
    size_t first_name{npos};
    size_t first_delim{npos};
    size_t packed_dim{npos};
    int indent{0};
    // Last token of the name: a macro call's `)` when the name is
    // `` `CAT(foo, _q) ``, else first_name itself.
    size_t name_end{npos};
    // Last token of the name field, the token before the `=` or `;`:
    // `d [N]` keeps its unpacked dimension, and `valid, ready` its
    // declarators, in the name field.
    size_t field_end{npos};
    // `logic a = fn(` -- the statement goes on past this line, which
    // WrapPass broke; `semi` is then the line's end, not a `;`.
    bool continued{false};
};

// The innermost bracket open before `idx` that is not closed before it, or
// npos: SyntaxFacts::enclosing_open, which SyntaxPass sets.
inline size_t innermost_open(const TokenStream& tokens, size_t idx) {
    return idx < tokens.size() ? tokens[idx].immutable.syntax.enclosing_open : npos;
}

// The statement's top-level `;` in [first, end), npos when it goes on past
// `end`; `eq_out` is its first top-level `=`.
inline size_t var_decl_semicolon(const TokenStream& tokens, size_t first, size_t end, size_t& eq_out) {
    eq_out = npos;
    for (size_t k = first; k < end; ++k) {
        if (!is_code_token(tokens[k])) continue;
        if (opens_group(tokens[k])) {
            k = group_close_before(tokens, k, end);
            if (k == npos)
                break;
            continue;
        }
        if (eq_out == npos && kind_is(tokens[k], TK::Equals))
            eq_out = k;
        if (kind_is(tokens[k], TK::Semicolon))
            return k;
    }
    return npos;
}

// The first `,` in [begin, end) outside a `[...]`, else `end`: the end of a
// non-ANSI port declaration's first declarator (`input [W-1:0] a, b;`).
inline size_t first_comma_outside_brackets(const TokenStream& tokens, size_t begin, size_t end) {
    for (size_t k = begin; k < end; ++k) {
        if (!is_code_token(tokens[k])) continue;
        if (kind_is(tokens[k], TK::OpenBracket)) {
            k = group_close_before(tokens, k, end);
            if (k == npos)
                break;
        } else if (kind_is(tokens[k], TK::Comma)) {
            return k;
        }
    }
    return end;
}

// The last top-level name in [begin, end), dimensions skipped.
inline size_t previous_decl_name(const TokenStream& tokens, size_t begin, size_t end) {
    for (size_t n = end; n > begin; --n) {
        size_t k = n - 1;
        if (!is_code_token(tokens[k])) continue;
        // A `(...)` or `{...}` group is one step back, to its opener.
        if (kind_is(tokens[k], TK::CloseParenthesis) || kind_is(tokens[k], TK::CloseBrace)) {
            const size_t open = group_open_from(tokens, k, begin);
            if (open == npos)
                return npos;
            n = open + 1;
            continue;
        }
        if (kind_is(tokens[k], TK::CloseBracket)) {
            size_t open = tokens[k].immutable.syntax.matching_token;
            if (open != npos && open > begin && open < k)
                n = open + 1;
            continue;
        }
        if (is_identifier_like(tokens[k]))
            return k;
    }
    return npos;
}

// The first top-level `,` in [begin, end), else `end`.  A comma inside a net
// delay `wire #(1, 2) w1, w2;` or a parameterized type `p #(A, B) h;`
// separates no declarators.
inline size_t first_top_level_delim(const TokenStream& tokens, size_t begin, size_t end) {
    for (size_t k = begin; k < end; ++k) {
        if (!is_code_token(tokens[k])) continue;
        if (opens_group(tokens[k])) {
            k = group_close_before(tokens, k, end);
            if (k == npos)
                break;
        } else if (kind_is(tokens[k], TK::Comma)) {
            return k;
        }
    }
    return end;
}

// The widest fields of a group of declarations `var_declaration.align`
// lines up.  `width(a, b)` is the width of [a, b) on one line, `gap(k)` the
// blank before `k`.
struct VarDeclGroup {
    int type{0};
    int packed{0};
    int name{0};
    // The gap before the group's `=`s, 0 without one.  Every name leaves
    // room for it, the ones a `;` follows too: `mem [D]` could take an
    // initializer, and its `=` would stand in this column.
    int eq_gap{0};
    // The widest name field a `;` follows, with the blank an escaped name needs.
    int name_before_semi{0};
};

template <class Width, class Gap>
inline void add_var_decl_to_group(const TokenStream& tokens, const VarDeclLine& vl, VarDeclGroup& g, Width width,
                                  Gap gap) {
    g.type = std::max(g.type, width(vl.first, vl.packed_dim != npos ? vl.packed_dim : vl.first_name));
    // Measured as rendered up to the name: `[3:0][7:0]` is one packed field.
    if (vl.packed_dim != npos) {
        const size_t close = tokens[vl.packed_dim].immutable.syntax.matching_token;
        if (close != npos && close < vl.first_name)
            g.packed = std::max(g.packed, width(vl.packed_dim, vl.first_name));
    }
    const int field = width(vl.first_name, vl.field_end + 1);
    g.name = std::max(g.name, field);
    if (vl.eq != npos)
        g.eq_gap = std::max(g.eq_gap, gap(vl.eq));
    else
        g.name_before_semi = std::max(g.name_before_semi, field + escaped_name_gap(tokens, vl.semi));
}

// The widths of sections 1 to 3 (type, packed dimension, name field) for
// a group: at least the configured minimum, and without align_adaptive the
// group's widest field too.
struct VarDeclSections {
    int type{0};
    int packed{0};
    int name{0};
};

inline VarDeclSections var_decl_sections(const VarDeclGroup& g, const FormatOptions& opts) {
    const auto& vd = opts.var_declaration;
    if (vd.align_adaptive)
        return {option_width(vd.section1_min_width, opts), option_width(vd.section2_min_width, opts),
                option_width(vd.section3_min_width, opts)};
    return {option_width(std::max(vd.section1_min_width, empty_or_gap(g.type)), opts),
            option_width(std::max(vd.section2_min_width, empty_or_gap(g.packed)), opts),
            option_width(std::max({vd.section3_min_width, g.name + g.eq_gap, g.name_before_semi}), opts)};
}

// The width of section 4, the initializer, when the widest one of the group's
// unbroken declarations is `widest` wide.
inline int var_decl_initializer_width(int widest, const FormatOptions& opts) {
    const auto& vd = opts.var_declaration;
    return option_width(vd.align_adaptive ? vd.section4_min_width : std::max(vd.section4_min_width, widest), opts);
}

// Where a declaration's packed dimension, name and `=` go, as columns past
// the line's indent.  Preferred section boundaries are columns shared by the
// group; a boundary moves right only when this line's own text would overlap
// it, and a column the line's text pushes stays on the grid.  `start` is
// where `vl.first` renders, past a leading attribute.  `eq` is -1 when the
// line has no `=`.
struct VarDeclColumns {
    int dim{0};
    int name{0};
    int eq{-1};
};

template <class Width, class Gap>
inline VarDeclColumns var_decl_columns(const TokenStream& tokens, const VarDeclLine& vl, const VarDeclSections& sec,
                                       int start, const FormatOptions& opts, Width width, Gap gap) {
    VarDeclColumns c;
    c.dim = sec.type;
    if (vl.packed_dim != npos)
        c.dim = std::max(c.dim, option_width(start + width(vl.first, vl.packed_dim) + 1, opts));
    // A declaration line is a fixed section record, not a compact list of
    // only the sections that have text.  When a packed-dimension section is
    // absent, section2 still contributes its width so the signal name
    // remains in section3 instead of sliding left into section2.
    c.name = sec.type + sec.packed;
    if (vl.packed_dim != npos) {
        const size_t close = tokens[vl.packed_dim].immutable.syntax.matching_token;
        if (close != npos && close < vl.first_name)
            c.name = std::max(c.name, option_width(c.dim + width(vl.packed_dim, vl.first_name) + 1, opts));
    } else {
        c.name = std::max(c.name, option_width(start + width(vl.first, vl.first_name) + 1, opts));
    }
    if (vl.eq != npos)
        c.eq = std::max(sec.type + sec.packed + sec.name,
                        c.name + width(vl.first_name, vl.field_end + 1) + gap(vl.eq));
    return c;
}

// A line as `var_declaration.align` groups it.  A directive's line is
// neither a comment nor a declaration, so it ends the group.
struct VarDeclItem {
    size_t start{npos};  // the line's first token, a leading attribute included
    bool comment{false};
    bool decl{false};
    VarDeclLine vl;
};

// `(* keep *) logic dbg;` -- an attribute annotates the declaration and is no
// part of it: the line is read from the first token after it, so it joins the
// columns of the declarations around it.
inline size_t skip_attribute_instances(const TokenStream& tokens, size_t first, size_t end) {
    while (first != npos && first < end && tokens[first].lex.in_attribute_instance) {
        const size_t next = layout_next(tokens, first + 1, end);
        if (next == npos)
            break;
        first = next;
    }
    return first;
}

// The line [start, end), `start` its first token that is not passed through,
// as var_declaration.align groups it.  The item parser says where a
// declaration starts (DeclarationStart, past a leading attribute) and where
// its packed dimension does (PackedDimensionOpen); the line gives its
// columns.  A declaration WrapPass broke past its `=` still has its header
// aligned (`continued`).  `BUSY[2]} state;` -- the rest of an enum's body a
// comment split, which closes a brace it did not open, declares nothing.
// Nor does one that runs to the end of the file, its `;` swallowed by an
// unclosed `/*`.
inline VarDeclItem read_var_decl_line(const TokenStream& tokens, size_t start, size_t end, int indent) {
    VarDeclItem item;
    item.start = start;
    const size_t first = skip_attribute_instances(tokens, start, end);
    if (first == npos)
        return item;
    item.comment = tokens[first].lex.comment_kind != CommentLexemeKind::None;
    if (first >= end || tokens[first].immutable.syntax.role != TokenRole::DeclarationStart)
        return item;
    size_t eq = npos;
    size_t semi = var_decl_semicolon(tokens, first, end, eq);
    const bool continued = semi == npos;
    if (continued && eq == npos)
        return item;
    if (continued)
        semi = end;
    const size_t first_delim = first_top_level_delim(tokens, first + 1, eq == npos ? semi : eq);
    const size_t first_name = previous_decl_name(tokens, first + 1, first_delim);
    if (first_name == npos)
        return item;
    // `` logic `CAT(foo, _q); `` -- a macro call named as the declarator is
    // one unit.
    const size_t name_end =
        kind_is(tokens[first_name], TK::MacroUsage) ? macro_invocation_end(tokens, first_name) : first_name;
    size_t packed_dim = npos;
    for (size_t k = first + 1; k < first_name && packed_dim == npos; ++k)
        if (tokens[k].immutable.syntax.role == TokenRole::PackedDimensionOpen)
            packed_dim = k;
    // The name field runs to the `=` (`a, b = f(x)` too) or the `;`.  It
    // ends before the `=` whether or not WrapPass broke the initializer, so
    // a broken line's columns are the ones WrapPass measured with.
    const size_t field_end = std::max(name_end, layout_prev(tokens, eq != npos ? eq : semi));
    item.vl = {first, end, semi, eq, first_name, first_delim, packed_dim, indent, name_end, field_end, continued};
    item.decl = semi < tokens.size() &&
                tokens[first].immutable.syntax.brace_depth == tokens[semi].immutable.syntax.brace_depth;
    return item;
}

// The end of the group of declarations starting at items[i]: declarations at
// one indent, comment lines between them.  The later lines of a broken
// declaration, up to its `;`, belong to it and end no group, so a group is
// the same before and after WrapPass breaks an initializer.
inline size_t var_decl_group_end(const TokenStream& tokens, const std::vector<VarDeclItem>& items, size_t i) {
    const int indent = items[i].vl.indent;
    size_t j = i;
    while (j < items.size() && (items[j].decl ? items[j].vl.indent == indent : items[j].comment)) {
        const VarDeclItem& item = items[j++];
        if (!item.decl || !item.vl.continued)
            continue;
        const auto& at = tokens[item.vl.eq].immutable.syntax;
        size_t end = item.vl.eq + 1;
        for (; end < tokens.size(); ++end) {
            const auto& d = tokens[end].immutable.syntax;
            if (kind_is(tokens[end], TK::Semicolon) && d.paren_depth == at.paren_depth &&
                d.bracket_depth == at.bracket_depth && d.brace_depth == at.brace_depth)
                break;
        }
        while (j < items.size() && items[j].start != npos && items[j].start <= end)
            ++j;
    }
    return j;
}

// Does token `i` (> 0) start a line, by the breaks WrapPass has decided so
// far?  A blank line BlankLinePass keeps also starts one.  This is where a
// line starts, not where an item does (an item spans lines, a line holds
// items), so items do not replace it.
inline bool wrap_starts_line(const TokenStream& tokens, const FormatOptions& opts, size_t i) {
    return tokens[i].mutable_.wrap.must_break_before || tokens[i - 1].mutable_.wrap.must_break_after ||
           ends_verbatim_line(tokens[i - 1]) ||
           (opts.blank_lines_between_items > 0 && is_blank_line_boundary(tokens, i));
}

// Where a block call's arguments indent from: the start of its callee,
// `obj.sub.meth(`, `pkg::cls::fn(` and `cfg_db #(T)::set(` included, not its
// last name.  A chain already broken (`).next(`) hangs from the line its `)`
// starts.  `line_of(i)` is the first token of i's line; npos when the `(`
// has no callee.  An attribute between the callee and its `(` is no part of
// the callee: `ff (* a *) (x)` calls `ff`.
template <class LineOf>
inline size_t callee_chain_start(const TokenStream& tokens, size_t open, LineOf line_of) {
    size_t name = bracket_owner(tokens, open);
    while (name != npos && !tokens[open].lex.in_attribute_instance && tokens[name].lex.in_attribute_instance)
        name = layout_prev(tokens, name);
    while (name != npos) {
        const size_t sep = layout_prev(tokens, name);
        if (sep == npos || !(kind_is(tokens[sep], TK::Dot) || kind_is(tokens[sep], TK::DoubleColon)))
            break;
        size_t q = layout_prev(tokens, sep);
        while (q != npos && (kind_is(tokens[q], TK::CloseParenthesis) || kind_is(tokens[q], TK::CloseBracket)) &&
               tokens[q].immutable.syntax.matching_token != npos) {
            q = bracket_owner(tokens, tokens[q].immutable.syntax.matching_token);
            if (q != npos && kind_is(tokens[q], TK::Hash))
                q = layout_prev(tokens, q);
        }
        if (q != npos && line_of(q) != line_of(open))
            return line_of(open);
        // `.a(` -- a named connection or override: the `.` starts it.
        if (q == npos ||
            !(kind_is(tokens[q], TK::Identifier) || kind_is(tokens[q], TK::SystemIdentifier) ||
              kind_is(tokens[q], TK::ThisKeyword) || kind_is(tokens[q], TK::SuperKeyword) ||
              kind_is(tokens[q], TK::LocalKeyword) || kind_is(tokens[q], TK::UnitSystemName)))
            return kind_is(tokens[sep], TK::Dot) ? sep : name;
        name = q;
    }
    return name;
}

inline size_t instance_name_before(const TokenStream& tokens, size_t open);
inline size_t find_header_keyword_before(const TokenStream& tokens, size_t open);

// The indent of a broken list's items and of its `)`, and the token it was
// measured from (AlignPass moves the lines by the padding that lands before
// it; npos: none).  WrapPass both measures lines with it while it decides
// and sets it on the lines once it has: `line_start(i)` is the first token
// of i's line, `column(i)` the column i prints at, `line_indent(s)` the
// indent of the line starting at s, `block_indent(i)` the indent of i's line
// before continuation lines.
struct ListIndent {
    int item{0};
    int close{0};
    size_t anchor{npos};
};

// How far a block list's items stand past the column they count from (its
// callee's for a call, else its opener's line's indent): one level, an
// instance's overrides `port_indent_level` levels.  Its `)` stands at that
// column.  list_indent_rule() and the cost search (ListCandidate) both place
// a block list's lines by it.
inline int list_item_offset(WrapListKind kind, const FormatOptions& opts) {
    if (kind == WrapListKind::InstanceParametersBlock)
        return std::max(0, opts.instance.port_indent_level) * opts.indent_size;
    return opts.indent_size;
}

template <class LineStart, class Column, class LineIndent, class BlockIndent>
inline ListIndent list_indent_rule(const TokenStream& tokens, const FormatOptions& opts, size_t open,
                                   LineStart line_start, Column column, LineIndent line_indent,
                                   BlockIndent block_indent) {
    const WrapListKind kind = tokens[open].mutable_.wrap.list_kind;
    const size_t close = tokens[open].immutable.syntax.matching_token;
    const size_t open_line = line_start(open);
    int base = line_indent(open_line);
    ListIndent r{base + opts.indent_size, base, open_line};

    size_t name = bracket_owner(tokens, open);
    int name_col = name == npos ? base : column(name);
    // A hanging list's items line up with its first one, which sits after
    // whatever space the inside-paren options put after `(`.
    int after_open_col = column(open) + token_width(tokens[open]);
    if (const size_t first = layout_next(tokens, open + 1, close);
        first != npos && !tokens[first].mutable_.wrap.must_break_before &&
        !tokens[first - 1].lex.is_directive && !tokens[open].mutable_.wrap.must_break_after)
        after_open_col += spacing_gap(tokens, first, opts);
    const int port_levels = std::max(0, opts.instance.port_indent_level) * opts.indent_size;

    switch (kind) {
    case WrapListKind::FunctionBlock:
        // "One level from the call" is from where the callee starts, not
        // from its last name: `obj.sub.meth(`, `pkg::cls::fn(` and
        // `cfg_db #(T)::set(` pushed the arguments right by the length of
        // the prefix.
        name = callee_chain_start(tokens, open, line_start);
        if (name != npos)
            name_col = column(name);
        r = {name_col + list_item_offset(kind, opts), name_col, name != npos ? name : open_line};
        break;
    case WrapListKind::FunctionHanging:
    case WrapListKind::ModuleParametersHanging:
    case WrapListKind::InstanceParametersHanging:
    case WrapListKind::FunctionDeclHanging:
    case WrapListKind::ConcatenationHanging:
        r = {after_open_col, after_open_col, open};
        break;
    case WrapListKind::InstanceParametersBlock:
        r.item = base + list_item_offset(kind, opts);
        break;
    case WrapListKind::InstancePorts:
        // Ports indent from the instantiated module's line, not from
        // wherever a hanging `#(...)` override list left the `(`.
        if (size_t inst = instance_name_before(tokens, open); inst != npos) {
            size_t mod = layout_prev(tokens, inst);
            while (mod != npos && tokens[mod].lex.in_attribute_instance)
                mod = layout_prev(tokens, mod);
            if (mod != npos && kind_is(tokens[mod], TK::CloseParenthesis) &&
                tokens[mod].immutable.syntax.matching_token != npos) {
                const size_t hash = bracket_owner(tokens, tokens[mod].immutable.syntax.matching_token);
                if (hash != npos && kind_is(tokens[hash], TK::Hash))
                    mod = layout_prev(tokens, hash);
            }
            // A macro that is an item of its own is not this instance's
            // module, though it stands where one would.
            if (mod != npos && is_identifier_like(tokens[mod]) &&
                tokens[mod].immutable.syntax.role != TokenRole::MacroItemEnd) {
                r.anchor = line_start(mod);
                base = block_indent(r.anchor);
            }
        }
        r.item = base + port_levels;
        r.close = base;
        break;
    case WrapListKind::ModulePorts:
        if (size_t hdr = find_header_keyword_before(tokens, open); hdr != npos) {
            base = block_indent(hdr);
            r.anchor = npos;
        }
        r.item = base + opts.indent_size;
        r.close = base;
        break;
    default:
        break;
    }
    return r;
}


struct ListItem {
    size_t first{npos};
    size_t last{npos};   // inclusive
    size_t comma{npos};
};

inline bool line_continues(const TokenStream& tokens, const FormatOptions& opts, size_t i);

// Where a list WrapPass broke puts a line: its indent (-1: no list does)
// and the token the indent follows.
struct LinePlacement {
    int indent{-1};
    size_t anchor{npos};
};

// The items of each list list_line_placement() has looked at, which no
// break changes, and each list's ListIndent, which the breaks before it do.
struct ListPlacementCache {
    std::unordered_map<size_t, std::vector<ListItem>> items;
    std::map<size_t, ListIndent> rules;
    // List `open`'s rule and every later list's may change once `open` is
    // decided.
    void forget_rules_from(size_t open) { rules.erase(rules.lower_bound(open), rules.end()); }
};
template <class LineStart, class Column, class LineIndent, class BlockIndent>
inline LinePlacement list_line_placement(const TokenStream& tokens, const FormatOptions& opts, size_t k,
                                         ListPlacementCache& cache, LineStart line_start, Column column,
                                         LineIndent line_indent, BlockIndent block_indent);

// Where the breaks WrapPass has decided so far put each token: the line it
// is on, that line's indent, and its column.  The indent is the block
// indent IndentPass::run_blocks() set before WrapPass ran, or, on a line a
// broken list places, list_line_placement()'s; a level more on a line that
// continues its expression (line_continues()).  These are the rules WrapPass
// sets the lines' indents by when it is done, applied to the breaks so far.
// WrapPass runs before SpacingPass and AlignPass, so it measures with this; a
// limit compared against the text alone let a line run past it by exactly its
// own indent.
//
// The cost search takes statements in source order and measures only up to
// the statement it is breaking, so `cached`, every line start, line width,
// indent and gap is remembered; invalidate() drops what a statement's breaks
// can change.  Uncached, each query walks back to its line's start: a
// statement of n calls cost O(n^3).
class LineGeometry {
public:
    // Whether a line continues: as it is marked (WrapPass::wrap.continuation),
    // or by line_continues() on the breaks so far, while WrapPass decides.
    enum class Continuation : uint8_t { Marked, ByRule };
    LineGeometry(const TokenStream& tokens, const FormatOptions& opts, bool cached = false,
                 Continuation continuation = Continuation::Marked)
        : tokens_(tokens), opts_(opts), cached_(cached), continuation_(continuation) {
        if (!cached_)
            return;
        const size_t n = tokens.size();
        start_.resize(n);
        width_.resize(n);
        seen_.resize(n);
        gap_.assign(n, kUnknown);
        indent_.assign(n, kUnknown);
    }

    // The first token of the line `i` is on.  A blank line BlankLinePass
    // keeps also starts one: `)` / (blank) / `extends base #(...)`.
    size_t line_start(size_t i) {
        if (cached_) {
            extend(i);
            return start_[i];
        }
        for (; i > 0; --i)
            if (starts_line(i))
                return i;
        return 0;
    }

    // The gap SpacingPass will put before `i` on a line it shares with i - 1.
    // The cost search's padding (a nested ternary's `?`) prints in the gap.
    int gap(size_t i) {
        if (!cached_)
            return spacing_gap(tokens_, i, opts_) + tokens_[i].mutable_.wrap.pad_before;
        if (gap_[i] == kUnknown)
            gap_[i] = spacing_gap(tokens_, i, opts_) + tokens_[i].mutable_.wrap.pad_before;
        return gap_[i];
    }

    // compact_width() of [first, end).
    int width(size_t first, size_t end) {
        int w = 0;
        bool first_tok = true;
        end = std::min(end, tokens_.size());
        for (size_t i = first; i < end; ++i) {
            if (!prints_inline(tokens_[i]))
                continue;
            if (!first_tok)
                w += gap(i);
            w += token_width(tokens_[i]);
            first_tok = false;
        }
        return w;
    }

    // The indent of the line starting at `line_start`: its block indent,
    // unless the line is an item or the `)` of a list WrapPass broke
    // (list_indent_rule()).
    int line_indent(size_t line_start) {
        if (line_start >= tokens_.size())
            return 0;
        if (cached_ && indent_[line_start] != kUnknown)
            return indent_[line_start];
        const int indent = compute_indent(line_start);
        if (cached_) {
            indent_[line_start] = indent;
            indent_hi_ = std::max(indent_hi_, line_start);
        }
        return indent;
    }

    // The width of the line in front of `i`, indentation included.
    int prefix_width(size_t i) {
        const size_t s = line_start(i);
        return line_indent(s) + line_width_before(i);
    }

    // The column `i` will be printed at: its line's prefix and the gap
    // before it.
    int column(size_t i) { return prefix_width(i) + (line_start(i) == i ? 0 : gap(i)); }

    // The breaks of the statement `open`...`close` are written.  Nothing
    // cached at or past `open` holds any more.
    void invalidate(size_t open, size_t close) {
        if (!cached_)
            return;
        valid_ = std::min(valid_, open + 1);
        for (size_t i = open; i <= close && i < gap_.size(); ++i)
            gap_[i] = kUnknown;
        // From `open` itself: a list that breaks owns the line it starts
        // (`{a, // c` after `assign x = // d`).
        for (size_t i = open; i <= indent_hi_; ++i)
            indent_[i] = kUnknown;
        indent_hi_ = std::min(indent_hi_, open);
        placement_.forget_rules_from(open);
    }

private:
    static constexpr int kUnknown = std::numeric_limits<int>::min();

    bool starts_line(size_t i) const { return wrap_starts_line(tokens_, opts_, i); }

    // Line starts and the width of each line before every token, in source
    // order up to `i`.
    void extend(size_t i) {
        for (; valid_ <= i; ++valid_) {
            const size_t j = valid_;
            if (j == 0 || starts_line(j)) {
                start_[j] = j;
                width_[j] = 0;
                seen_[j] = false;
                continue;
            }
            const Tok& p = tokens_[j - 1];
            const bool shown = prints_inline(p);
            start_[j] = start_[j - 1];
            width_[j] = width_[j - 1] + (shown ? (seen_[j - 1] ? gap(j - 1) : 0) + token_width(p) : 0);
            seen_[j] = seen_[j - 1] || shown;
        }
    }

    // width(line_start(i), i).
    int line_width_before(size_t i) {
        if (!cached_)
            return width(line_start(i), i);
        extend(i);
        return width_[i];
    }

    // The indent WrapPass will give the line, by the rules it places lines
    // with once every break is final (list_line_placement(),
    // line_continues()), applied to the breaks decided so far.
    int compute_indent(size_t line_start) {
        // A line the cost search broke stands where it put it (the column
        // it lines up with); lists' lines get theirs only once every break
        // is final (assign_list_indents()).
        if (tokens_[line_start].mutable_.wrap.line_indent >= 0)
            return tokens_[line_start].mutable_.wrap.line_indent;
        const int block = block_indent(line_start);
        const bool continues = continuation_ == Continuation::ByRule
                                   ? line_continues(tokens_, opts_, line_start)
                                   : tokens_[line_start].mutable_.wrap.continuation;
        return block + (continues ? opts_.indent_size : 0);
    }

    // The indent of token `k` before continuation lines: the one a list
    // gives it, else its scope's (IndentPass::run_blocks()).
    int block_indent(size_t k) {
        const LinePlacement p = list_line_placement(
            tokens_, opts_, k, placement_, [&](size_t i) { return line_start(i); },
            [&](size_t i) { return column(i); }, [&](size_t i) { return line_indent(i); },
            [&](size_t i) { return block_indent(i); });
        return p.indent >= 0 ? p.indent : tokens_[k].mutable_.indent.base_indent + tokens_[k].mutable_.wrap.indent_shift;
    }

    const TokenStream& tokens_;
    const FormatOptions& opts_;
    const bool cached_;
    const Continuation continuation_;
    ListPlacementCache placement_;
    size_t valid_{0};         // start_/width_/seen_ hold for [0, valid_)
    std::vector<size_t> start_;
    std::vector<int> width_;
    std::vector<bool> seen_;  // a token printed between start_[i] and i
    std::vector<int> gap_;
    std::vector<int> indent_;
    size_t indent_hi_{0};     // no indent_ past it is known
};

inline bool is_conditional_preprocessor_directive(const Tok& t);

inline std::vector<ListItem> top_level_list_items(const TokenStream& tokens, size_t first, size_t close) {
    std::vector<ListItem> out;
    size_t start = layout_next(tokens, first, close);
    size_t last = npos;
    const size_t end = std::min(close, tokens.size());
    for (size_t i = first; i < end; ++i) {
        // `` `ifdef WIDE output [63:0] q `else output [31:0] q `endif `` --
        // the branches have no comma between them, but a conditional
        // directive at the list's own depth still separates two items.
        // Without this the second branch was part of the first item, so its
        // `` `else `` took the item indent and the two alignments disagreed.
        if (is_conditional_preprocessor_directive(tokens[i])) {
            if (start != npos && last != npos)
                out.push_back({start, last, npos});
            start = layout_next(tokens, i + 1, close);
            last = npos;
            continue;
        }
        if (!is_code_token(tokens[i])) continue;
        // A nested group is part of the item it is in, up to its closer;
        // one left open runs to the end of the list.
        if (opens_group(tokens[i])) {
            const size_t group_close = group_close_before(tokens, i, end);
            if (group_close == npos) {
                for (; i < end; ++i)
                    if (is_code_token(tokens[i]))
                        last = i;
                break;
            }
            i = group_close;
        }

        if (kind_is(tokens[i], TK::Comma)) {
            if (start != npos && last != npos)
                out.push_back({start, last, i});
            start = layout_next(tokens, i + 1, close);
            last = npos;
        } else {
            last = i;
        }
    }
    if (start != npos && last != npos)
        out.push_back({start, last, npos});
    return out;
}

// Where the lists WrapPass broke put token `k`, if any does: the one rule
// WrapPass places lines by (assign_list_indents()) and LineGeometry
// measures them by.  An inner list's placement overrides its enclosing
// list's, so the innermost list that places `k` decides.  A list places
//   - the first token of each item, at the item indent (list_indent_rule());
//   - a line that starts inside an item: at the item indent, a level more
//     for each struct or union body around it (its `}` one less) -- a line
//     a break before it or an own-line comment starts; inside a body, or
//     after a directive's line, also one the break after the token before
//     it starts.  Conditional directives stay at column 0;
//   - a comma that starts a line (`sub u (clk, a, , y);` has an empty item),
//     and an own-line comment outside any body, at the item indent; so is a
//     non-conditional directive in a parameter list;
//   - its close, when it starts a line, at the close indent.
// And a delimiter holding only directives (`f(` / `` `ifdef W `` / `` `endif ``
// / `)`) closes where its opener's line starts.
template <class LineStart, class Column, class LineIndent, class BlockIndent>
inline LinePlacement list_line_placement(const TokenStream& tokens, const FormatOptions& opts, size_t k,
                                         ListPlacementCache& cache, LineStart line_start, Column column,
                                         LineIndent line_indent, BlockIndent block_indent) {
    if (k == 0 || k >= tokens.size())
        return {};
    const Tok& t = tokens[k];
    // A line of a broken statement block's body (WrapMetadata::breaks_block)
    // is no line of a list around the block: it stands one indent in from
    // the block's `}` (indent_shift).
    if (const size_t block = t.immutable.syntax.enclosing_open;
        block != npos && tokens[block].mutable_.wrap.breaks_block)
        return {};
    auto break_before = [&](size_t i) { return tokens[i].mutable_.wrap.must_break_before; };
    auto break_after = [&](size_t i) { return tokens[i].mutable_.wrap.must_break_after; };
    const bool own_line_comment =
        t.lex.comment_kind != CommentLexemeKind::None && t.immutable.comment.role == CommentRole::OwnLine;

    if (kind_is(t, TK::CloseParenthesis) || kind_is(t, TK::CloseBracket) || kind_is(t, TK::CloseBrace)) {
        const size_t open = t.immutable.syntax.matching_token;
        if (open != npos && open + 1 < k && tokens[open].immutable.syntax.matching_token == k &&
            (kind_is(tokens[open], TK::OpenParenthesis) || kind_is(tokens[open], TK::OpenBracket) ||
             kind_is(tokens[open], TK::OpenBrace) || kind_is(tokens[open], TK::ApostropheOpenBrace)) &&
            break_after(k - 1)) {
            bool code = false, directive = false;
            for (size_t j = open + 1; j < k && !code; ++j) {
                code = is_code_token(tokens[j]);
                directive = directive || tokens[j].lex.is_directive;
            }
            if (!code && directive)
                return {line_indent(line_start(open)), open};
        }
    }

    // The struct or union bodies between `k` and the list `o` the loop is
    // at, counted on the way out, and whether `k` closes one of them.
    int bodies = 0;
    bool closes_body = false;
    auto count_body = [&](size_t b) {
        if (tokens[b].immutable.syntax.bracket == BracketKind::StructBody) {
            ++bodies;
            closes_body = closes_body || tokens[b].immutable.syntax.matching_token == k;
        }
    };
    for (size_t o = innermost_open(tokens, k); o != npos; count_body(o), o = innermost_open(tokens, o)) {
        const Tok& list = tokens[o];
        const WrapListKind kind = list.mutable_.wrap.list_kind;
        // Forcing each top-level "item" of a statement block to one indent
        // flattened `if (c) len < 4;` and `foreach (q[i]) q[i] > 0;`.  A
        // statement block (`constraint c { ... }`, a coverpoint's bins) is
        // `;`-separated, not a list: it opens an indent scope, and its lines
        // take that scope's indent, not list_indent_rule()'s.
        if (kind == WrapListKind::None || list.mutable_.wrap.list_open != o ||
            (kind == WrapListKind::BraceBlock && opens_statement_block(list)))
            continue;
        const size_t close = list.immutable.syntax.matching_token;
        if (close == npos || close >= tokens.size() || k > close)
            continue;
        auto known = cache.items.find(o);
        if (known == cache.items.end())
            known = cache.items.emplace(o, top_level_list_items(tokens, o + 1, close)).first;
        const std::vector<ListItem>& items = known->second;
        if (items.empty())
            continue;
        auto rule = cache.rules.find(o);
        if (rule == cache.rules.end())
            rule = cache.rules
                       .emplace(o, list_indent_rule(tokens, opts, o, line_start, column, line_indent, block_indent))
                       .first;
        const ListIndent r = rule->second;

        int indent = -1;
        const auto after = std::upper_bound(items.begin(), items.end(), k,
                                            [](size_t i, const ListItem& item) { return i < item.first; });
        if (after != items.begin() && k <= std::prev(after)->last) {
            if (k == std::prev(after)->first) {
                indent = r.item;
            } else if (!is_conditional_preprocessor_directive(t) &&
                       (break_before(k) || own_line_comment ||
                        (break_after(k - 1) && (bodies > 0 || tokens[k - 1].lex.is_directive)))) {
                indent = r.item + (closes_body ? bodies - 1 : bodies) * opts.indent_size;
            }
            // `.a(a),` / `` `PORTS `` / `.c(c)` -- an unknown macro the user
            // ended a line after, before no operator, ends an item of its
            // own: the next line starts in the item column.
            if (after != items.begin() && k <= std::prev(after)->last && k > std::prev(after)->first &&
                break_after(k - 1) && tokens[k - 1].immutable.syntax.role == TokenRole::MacroItemEnd && bodies == 0)
                indent = r.item;
        }
        if (k < close && kind_is(t, TK::Comma) && innermost_open(tokens, k) == o &&
            (break_before(k) || break_after(k - 1)))
            indent = r.item;
        if (k < close && t.lex.comment_kind != CommentLexemeKind::None && (own_line_comment || break_before(k)) &&
            bodies == 0)
            indent = r.item;
        if (k < close &&
            (kind == WrapListKind::ModuleParametersBlock || kind == WrapListKind::ModuleParametersHanging ||
             kind == WrapListKind::InstanceParametersBlock || kind == WrapListKind::InstanceParametersHanging) &&
            t.lex.is_directive && !is_conditional_preprocessor_directive(t) && break_before(k))
            indent = r.item;
        if (k == close && break_before(k))
            indent = r.close;
        if (indent >= 0)
            return {std::max(0, indent), r.anchor};
    }
    return {};
}

// Does the line `i` starts continue the item before it?  A line break inside
// an item is a continuation: the line is indented one level past the item's
// first line (`assign d = a +` / `b;`, `localparam // p` / `P = 1;`,
// `l1: // first` / `x = 1;`), as clang-format indents the continuation
// lines of an unwrapped line.  A line that starts an item (starts_item: a
// statement, a declaration, a case item, a header, a footer, and a directive
// or an own-line comment between items) continues nothing; the user's break
// after an unknown macro the parser says the item goes on past
// (MacroLineBreak) continues it, and a member of a brace body whose members
// are no items (member_kind) does not.  The other rules are the item's own
// layout, which no continuation adds to; each names the case it covers.
inline bool line_continues(const TokenStream& tokens, const FormatOptions& opts, size_t i) {
    const Tok& t = tokens[i];
    if (i == 0 || is_passthrough(t) || !wrap_starts_line(tokens, opts, i))
        return false;
    // After a format-off region (`a = b` / `// verilog_format: off` / ... /
    // `// verilog_format: on` / `z = 1;`): the region's text is no code the
    // parser read, so whether it ended the item is unknown; the line starts
    // afresh, as the region's own lines do.
    if (ends_verbatim_line(tokens[i - 1]))
        return false;
    // `b - c` / `// why` / `+ d;` -- an own-line comment inside an item
    // belongs with the line it sits above, and continues as that line does.
    if (t.lex.comment_kind != CommentLexemeKind::None) {
        const size_t nx = layout_next(tokens, i + 1, tokens.size());
        return !t.immutable.syntax.starts_item && nx != npos && line_continues(tokens, opts, nx);
    }
    // A directive is a line of its own (`` logic [ `` / `` `ifdef W `` / `63`),
    // and a whitespace-sensitive macro's arguments keep the user's lines.
    if (t.lex.is_directive || t.mutable_.macro.suppress_wrapping)
        return false;
    const size_t prev = layout_prev(tokens, i);
    if (prev == npos)
        return false;
    const Tok& p = tokens[prev];
    const SyntaxFacts& s = t.immutable.syntax;
    if (s.starts_item || s.item_first == npos)
        return false;
    // `` assign y = `A `` / `+ b;`, `` sub `INST_PARAMS `` / `u (...)` -- the
    // break the user wrote after an unknown macro the item goes on past
    // (MacroLineBreak; the parser never sets it before an item start)
    // continues it, whatever the next line starts with.
    if (p.immutable.syntax.role == TokenRole::MacroLineBreak)
        return true;
    // Allman blocks: a block's opener on a line of its own stands at its
    // header's column (`if (a) // c` / `begin`, `begin_newline`'s
    // `struct packed` / `{`), as clang-format puts a brace it breaks before.
    if (opens_scope(t) || (kind_is(t, TK::OpenBrace) && opens_brace_body(t)))
        return false;
    const Tok& f = tokens[s.item_first];
    const size_t depth = f.immutable.syntax.enclosing_open;  // the item's own
    const size_t enclosing = s.enclosing_open;
    if (enclosing == depth) {
        // Items whose own lines something else lays out: the header of a
        // scope that opens at its first token, which IndentPass indents
        // (`function int // ret` / `f();`, `module m` / `import p::*;` /
        // `#(` / `)(`); an instance, whose lists own its layout (`sub // s` /
        // `u_sub (`); and a case item's labels, a list of their own (`A, //
        // c` / `B:`).
        if (f.immutable.syntax.role == TokenRole::DesignUnitOpen || opens_scope(f) ||
            s.item_kind == ItemKind::Instance || s.item_kind == ItemKind::CaseItem)
            return false;
        // The `;` that ends the item, on a line of its own, closes it at its
        // first line's column (`` `endif `` / `;`), as a closer does its
        // opener's.
        if (kind_is(t, TK::Semicolon))
            return false;
        // After a broken list's `),` the item's next part starts at its
        // column, as the list's `)` did (`logic a = ff(...),` / `b = 1;`,
        // `sub u1 (...),` / `u2 (...)`, `modport a (...),` / `b (...)`).
        if (p.immutable.syntax.role == TokenRole::ItemComma) {
            const size_t closer = layout_prev(tokens, prev);
            const size_t open = closer == npos ? npos : tokens[closer].immutable.syntax.matching_token;
            if (open != npos && open < closer && tokens[open].mutable_.wrap.list_kind != WrapListKind::None)
                return false;
        }
    }
    // An attribute instance is no part of the item's layout: a line inside
    // one (`(* a = 1, // c` / `b = 2 *)`), or the line after one that ends
    // its line (`(* keep *)` / `module m`), stands at the item's column, as
    // clang-format puts a declaration after its `[[attr]]` line.
    if (t.lex.in_attribute_instance || p.lex.in_attribute_instance)
        return false;
    // A broken list's own lines: its opener (`begin_newline`'s `delay dist` /
    // `{`), each item (after its `(`, a `,` of either kind -- a brace block's
    // separators are its items' ItemCommas: `bins t = (1 => 2), // c` /
    // `(4 => 5);`, `solve a, // c` / `b before c;` -- or a macro that ends an
    // element there: `` `CONN `` / `.c(c)`), a leading comma (`.P0(0) // l` /
    // `, .P1(1)`) and its closer take the list's indent.  An opener that
    // starts its line after a comment (`assign x = // c` / `{a,`: a comment
    // between it and the code before) is no
    // line of its own list's: it continues the item, unless it is an item
    // of an enclosing broken list (below).
    const bool opener_after_break = t.mutable_.wrap.list_open == i && prev + 1 != i;
    if (t.mutable_.wrap.list_kind != WrapListKind::None && !opener_after_break)
        return false;
    if (enclosing != npos && tokens[enclosing].mutable_.wrap.list_open == enclosing &&
        tokens[enclosing].mutable_.wrap.list_kind != WrapListKind::None &&
        (prev == enclosing || separates(p.immutable.syntax.role) || separates(s.role) ||
         p.immutable.syntax.role == TokenRole::MacroItemEnd || s.matching_token == enclosing))
        return false;
    // A member of a brace body whose members are no items (a struct body, a
    // `with {` block inside parentheses: `struct packed {` / `logic a;` /
    // `logic b;`) starts afresh, as an item does (member_kind); the body's
    // `}` closes at its opener's line.
    if (s.member_kind != ItemKind::None)
        return false;
    if (enclosing != npos && s.matching_token == enclosing && opens_brace_body(tokens[enclosing]))
        return false;
    // A closer starting a line closes at its opener's line, as clang-format
    // puts it (`` `DV(cp : coverpoint x { `` / ... / `}` / `)`), when the
    // delimiter's code starts on the opener's line.  When it starts on a
    // later one (`[` / `` `ifdef A `` / `2` / `` `else `` / `3` / `` `endif `` /
    // `]`), the closer continues with it, and so does one after only a
    // comment (`f( // c` / `)`); one with no code but a directive inside
    // (`f(` / `` `ifdef W `` / `` `endif `` / `)`) closes at the opener's line.
    if ((kind_is(t, TK::CloseParenthesis) || kind_is(t, TK::CloseBracket) || kind_is(t, TK::CloseBrace)) &&
        s.matching_token != npos && s.matching_token < i) {
        const size_t open = s.matching_token;
        const size_t inside = layout_next(tokens, open + 1, i);
        if (inside != npos)
            return wrap_starts_line(tokens, opts, inside);
        for (size_t k = open + 1; k < i; ++k)
            if (tokens[k].lex.is_directive)
                return false;
    }
    return true;
}


inline bool is_module_header_import_semicolon(const TokenStream& tokens, size_t semi) {
    if (semi >= tokens.size() || !kind_is(tokens[semi], TK::Semicolon))
        return false;

    // SystemVerilog permits package imports in a module/interface/program
    // header before the parameter/port lists:
    //
    //   module m
    //       import p::*;
    //   #(parameter int W = 1) (...);
    //
    // The semicolon after `import p::*` is not the module header terminator.
    // Treat it as a header-internal separator when scanning backward for the
    // owning module keyword.  This deliberately uses TokenKind structure rather
    // than the raw text of the import.
    for (size_t n = semi; n > 0; --n) {
        size_t i = n - 1;
        if (!is_code_token(tokens[i]))
            continue;
        if (kind_is(tokens[i], TK::ImportKeyword))
            return true;
        if (kind_is(tokens[i], TK::Semicolon) ||
            is_outer_close(tokens[i].lex.kind) ||
            is_close_block(tokens[i].lex.kind) ||
            starts_module_like_header(tokens[i].lex.kind))
            break;
    }
    return false;
}

// Sets TopologyFacts::header_keyword on every `(`, header `import` and `#` --
// this is its only writer.  The answer a walk back
// from a `(` gives is the one from the token before it, so one forward walk
// carries it: `at` is that answer for the next token.  A walk back counts
// parentheses, stepping over each balanced group to its `(` and past it;
// `opens` pairs them the same way.
inline size_t module_header_import_owner(const TokenStream& tokens, size_t import_idx);
inline void mark_header_keywords(TokenStream& tokens) {
    size_t at = npos;
    std::vector<size_t> opens;
    for (size_t i = 0; i < tokens.size(); ++i) {
        Tok& t = tokens[i];
        // Skipping leaves no `(` without facts: format-off and frozen text lex as one verbatim token.
        if (!is_code_token(t))
            continue;
        if (kind_is(t, TK::OpenParenthesis)) {
            t.immutable.topology.header_keyword = at;
            opens.push_back(i);
            continue;
        }
        // A header `import` (`module m import p::*; (...)`) and the `#` of a
        // header's parameter ports (`module m #(...)`) learn their header too.
        // The `(` after a `#` is its ParamList, and holds what `at` is here.
        if (kind_is(t, TK::ImportKeyword))
            t.immutable.topology.header_keyword = module_header_import_owner(tokens, i);
        else if (kind_is(t, TK::Hash)) {
            const size_t open = next_code(tokens, i + 1, tokens.size());
            t.immutable.topology.header_keyword =
                open != npos && kind_is(tokens[open], TK::OpenParenthesis) ? at : npos;
        }
        if (kind_is(t, TK::CloseParenthesis)) {
            // An unpaired `)` hides everything before it.
            at = opens.empty() ? npos : tokens[opens.back()].immutable.topology.header_keyword;
            if (!opens.empty())
                opens.pop_back();
            continue;
        }
        // `virtual interface bus_if #(16) vif;` -- the keyword is part of a
        // type, and the `#(` after it specializes rather than declares.
        if (kind_is(t, TK::InterfaceKeyword)) {
            const size_t p = prev_code(tokens, i);
            if (p != npos && kind_is(tokens[p], TK::VirtualKeyword)) {
                at = npos;
                continue;
            }
        }
        if (starts_module_like_header(t.lex.kind))
            at = i;
        // Only a header import's `;` (`module m import p::*; (...)`) sits
        // inside a header.  Any other one ends an item, and a `(` after it --
        // a specify path `(clk => q) = 1;` after `specparam ...;` -- is not
        // the header's port list.
        else if (kind_is(t, TK::Semicolon) && !is_module_header_import_semicolon(tokens, i))
            at = npos;
        else if (is_outer_close(t.lex.kind) || is_close_block(t.lex.kind))
            at = npos;
        // A header holds no block: a `(` inside `specify`, `begin`, ...
        // belongs to that block.
        else if (is_open_block(t.lex.kind) && !kind_is(t, TK::OpenBrace))
            at = npos;
    }
}

inline size_t find_header_keyword_before(const TokenStream& tokens, size_t open) {
    return tokens[open].immutable.topology.header_keyword;
}

// Sets BracketKind::SubroutineFormals and TopologyFacts::after_subroutine_keyword
// on every `(`.  Needs matching_token and the kinds SyntaxPass's walk gave.
//
// `sequence s(a, b)`, `property p(...)`, `let max(a, b)`, `covergroup cg(int
// lo, int hi)`, `checker chk(logic clk)` -- the formals of a declaration are
// SubroutineFormals too, though no `function`/`task` keyword comes first.
//
// The first option is about the declaration header:
//
//   function int add(
//                   ^ this open paren
//
// not about nested calls/default expressions inside the port list.  Walking
// backward until a declaration boundary keeps the test token-kind based and
// idempotent.  Seeing another '(' first means the current '(' belongs to an
// expression nested inside an already-open declaration header.  As for
// header_keyword, the walk back is carried forward: `formals` is its answer
// for the next token, and a balanced `)` restores the answer its `(` had.
//
// `function type(x) f (int a);` -- a `type(...)` return type has
// parentheses of its own.  Its `(` is not the header's, and its balanced
// pair is stepped over on the way back from the one that is.
inline void mark_subroutine_formals(TokenStream& tokens) {
    std::vector<char> formals_at(tokens.size(), 0);
    bool formals = false, after_keyword = false;
    for (size_t i = 0; i < tokens.size(); ++i) {
        Tok& t = tokens[i];
        // No `(` is non-code; see mark_header_keywords().
        if (!is_code_token(t))
            continue;
        const TK k = t.lex.kind;
        if (k == TK::OpenParenthesis) {
            formals_at[i] = formals;
            const size_t before = prev_code(tokens, i);
            // A call-shaped `(` (`function void f(`) becomes the formals; a
            // `#(` (`function void C#(T)::f(`) stays a ParamList.
            BracketKind& kind = t.immutable.syntax.bracket;
            const size_t kw = before != npos && kind_is(tokens[before], TK::Identifier) ? prev_code(tokens, before)
                                                                                         : npos;
            const bool declared = kw != npos && (kind_is(tokens[kw], TK::SequenceKeyword) ||
                                                 kind_is(tokens[kw], TK::PropertyKeyword) ||
                                                 kind_is(tokens[kw], TK::LetKeyword) ||
                                                 kind_is(tokens[kw], TK::CoverGroupKeyword) ||
                                                 kind_is(tokens[kw], TK::CheckerKeyword));
            if (((formals && !(before != npos && kind_is(tokens[before], TK::TypeKeyword))) || declared) &&
                (kind == BracketKind::None || kind == BracketKind::ArgList))
                kind = BracketKind::SubroutineFormals;
            t.immutable.topology.after_subroutine_keyword = after_keyword;
        }
        if (k == TK::FunctionKeyword || k == TK::TaskKeyword)
            formals = after_keyword = true;
        else if (k == TK::Semicolon)
            formals = after_keyword = false;
        else if (k == TK::CloseParenthesis && t.immutable.syntax.matching_token != npos &&
                 t.immutable.syntax.matching_token < i)
            formals = formals_at[t.immutable.syntax.matching_token];
        else if (k == TK::OpenParenthesis || is_close_block(k) || is_outer_close(k))
            formals = false;
    }
}

// The `)` at `close` closing a control header or timing control -- `if (c)`,
// `foreach (m[i])`, `@(posedge clk)`, a delay's `#(D)` -- or any `#(...)`
// list ends what comes before the statement it controls.
inline bool closes_control_header(const TokenStream& tokens, size_t close) {
    const Tok& c = tokens[close];
    const BracketKind k = c.immutable.syntax.bracket;
    if (!kind_is(c, TK::CloseParenthesis))
        return false;
    const size_t open = c.immutable.syntax.matching_token;
    return k == BracketKind::ControlHeader || k == BracketKind::EventList || is_parameter_list(k) ||
           (open != npos && open < close && opens_delay(tokens, open));
}

// The module-like header keyword whose header holds the `import` at
// `import_idx` (`module m import p::*; (...)`), or npos.  SyntaxPass writes
// the answer as TopologyFacts::header_keyword on the `import`; read that.
inline size_t module_header_import_owner(const TokenStream& tokens, size_t import_idx) {
    if (import_idx >= tokens.size() || !kind_is(tokens[import_idx], TK::ImportKeyword))
        return npos;

    bool saw_import_semicolon = false;
    for (size_t i = import_idx + 1; i < tokens.size(); ++i) {
        if (!is_code_token(tokens[i]))
            continue;
        if (kind_is(tokens[i], TK::Semicolon)) {
            saw_import_semicolon = true;
            break;
        }
        if (is_outer_close(tokens[i].lex.kind) || is_close_block(tokens[i].lex.kind))
            return npos;
    }
    if (!saw_import_semicolon)
        return npos;

    for (size_t n = import_idx; n > 0; --n) {
        size_t i = n - 1;
        if (!is_code_token(tokens[i]))
            continue;
        if (starts_module_like_header(tokens[i].lex.kind))
            return i;
        if (kind_is(tokens[i], TK::Semicolon) &&
            !is_module_header_import_semicolon(tokens, i))
            break;
        if (is_outer_close(tokens[i].lex.kind) || is_close_block(tokens[i].lex.kind))
            break;
    }
    return npos;
}

inline bool parameter_list_contains_directive(const TokenStream& tokens, size_t open, size_t close) {
    for (size_t i = open + 1; i < close && i < tokens.size(); ++i) {
        if (tokens[i].lex.is_directive)
            return true;
    }
    return false;
}

// Is the first token after `open` or the last one before `close` a
// directive, comments passed over (`` `endif // W `` right before the `)`)?
inline bool list_edge_is_directive(const TokenStream& tokens, size_t open, size_t close) {
    size_t first = open + 1, last = close;
    while (first < close && tokens[first].lex.comment_kind != CommentLexemeKind::None)
        ++first;
    while (last > first && tokens[last - 1].lex.comment_kind != CommentLexemeKind::None)
        --last;
    return first < last && (tokens[first].lex.is_directive || tokens[last - 1].lex.is_directive);
}

inline bool is_conditional_preprocessor_directive(const Tok& t) {
    if (!t.lex.is_directive)
        return false;

    // Conditional preprocessor directives are compilation-structure markers,
    // not ordinary statements nested in the surrounding SystemVerilog syntax.
    // Keep them visually anchored at column 0 even when they appear inside a
    // begin/end block, a module header, or an instance port list:
    //
    //   always_comb begin
    //   `ifdef USE_FAST_PATH
    //     y = fast;
    //   `else
    //     y = slow;
    //   `endif
    //   end
    //
    // TokenKind is intentionally coarse here: every preprocessor directive has
    // TokenKind::Directive.  Slang still provides the precise directive syntax
    // through Token::directiveKind(), which the formatter lexer stores as an
    // immutable fact so later passes do not need spelling/string comparisons.
    switch (t.lex.directive_kind) {
    case slang::syntax::SyntaxKind::IfDefDirective:
    case slang::syntax::SyntaxKind::IfNDefDirective:
    case slang::syntax::SyntaxKind::ElsIfDirective:
    case slang::syntax::SyntaxKind::ElseDirective:
    case slang::syntax::SyntaxKind::EndIfDirective:
        return true;
    default:
        return false;
    }
}

// The instance name before a port list, `u_x` or `u_x[3:0]`; npos when the
// token before `open` is not one.
inline size_t instance_name_before(const TokenStream& tokens, size_t open) {
    size_t inst = bracket_owner(tokens, open);
    if (inst != npos && kind_is(tokens[inst], TK::CloseBracket)) {
        size_t br = tokens[inst].immutable.syntax.matching_token;
        inst = br == npos ? npos : bracket_owner(tokens, br);
    }
    return inst != npos && kind_is(tokens[inst], TK::Identifier) ? inst : npos;
}

// Sets TopologyFacts::named_item_list.
inline void mark_named_items(TokenStream& tokens) {
    std::vector<size_t> opens;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (kind_is(tokens[i], TK::OpenParenthesis)) {
            const size_t name = prev_code(tokens, i);
            const size_t dot = name == npos ? npos : prev_code(tokens, name);
            const size_t before = dot == npos || !kind_is(tokens[dot], TK::Dot) ? npos : prev_code(tokens, dot);
            // `obj.fn(` selects a member: a named item starts its list item,
            // or follows a modport's direction or a macro that holds the items
            // before it, `` `CONN(m0, s0) .clk(clk)``.
            auto leads_item = [&](size_t k) {
                if (k == opens.back() || kind_is(tokens[k], TK::Comma) || is_port_direction(tokens[k].lex.kind) ||
                    kind_is(tokens[k], TK::MacroUsage) || tokens[k].lex.in_attribute_instance)
                    return true;
                const size_t open = kind_is(tokens[k], TK::CloseParenthesis) ? tokens[k].immutable.syntax.matching_token
                                                                            : npos;
                const size_t macro = open == npos ? npos : prev_code(tokens, open);
                return macro != npos && kind_is(tokens[macro], TK::MacroUsage);
            };
            if (!opens.empty() && before != npos && leads_item(before))
                tokens[i].immutable.topology.named_item_list = opens.back();
            opens.push_back(i);
        } else if (kind_is(tokens[i], TK::CloseParenthesis) && !opens.empty()) {
            opens.pop_back();
        }
    }
}

// Sets TokenRole::UseClauseColon: what a walk back from each `:` to a `use`
// or a boundary would find, carried forward.
inline void mark_use_clause_colons(TokenStream& tokens) {
    bool after_use = false;
    for (Tok& t : tokens) {
        if (kind_is(t, TK::Colon) && after_use)
            t.immutable.syntax.role = TokenRole::UseClauseColon;
        if (!is_code_token(t))
            continue;
        if (kind_is(t, TK::UseKeyword))
            after_use = true;
        else if (kind_is(t, TK::Semicolon) || is_open_block(t.lex.kind) || is_close_block(t.lex.kind))
            after_use = false;
    }
}

// The keyword that owns a `#(` in a class header: `class` for the class's own
// parameter port list (`class base #(type T = int)`), `extends`/`implements`
// for a specialization of another class (`extends p #(T)`).  npos when the
// `#(` is not in a class header.
inline size_t class_header_parameter_list_owner(const TokenStream& tokens, size_t open) {
    size_t hash = prev_code(tokens, open);
    if (hash == npos || !kind_is(tokens[hash], TK::Hash))
        return npos;
    for (size_t n = hash; n > 0; --n) {
        size_t i = n - 1;
        if (!is_code_token(tokens[i])) continue;
        if (kind_is(tokens[i], TK::Semicolon))
            break;
        if (kind_is(tokens[i], TK::ExtendsKeyword) || kind_is(tokens[i], TK::ImplementsKeyword) ||
            kind_is(tokens[i], TK::ClassKeyword))
            return i;
    }
    return npos;
}

// `class base #(type T = int, int W = 8)` -- the class's own parameter ports.
// SyntaxPass writes the answer as BracketKind::ClassParameterPorts; read that.
inline bool is_class_header_parameter_list(const TokenStream& tokens, size_t open) {
    const size_t owner = class_header_parameter_list_owner(tokens, open);
    return owner != npos && kind_is(tokens[owner], TK::ClassKeyword);
}

// SyntaxPass is the early fact-freeze pass.  It writes SyntaxFacts,
// TopologyFacts, and CommentFacts from immutable lexemes/input trivia.  These
// are parser-ish facts, not formatter decisions; downstream formatting-policy
// passes must not mutate them.
class SyntaxPass final {
    // SyntaxFacts::enclosing_open, in one pass: a token's innermost open
    // bracket follows from the token before it -- that token if it opens, the
    // one its matched open has if it closes (the group between is closed),
    // none past a close with no match, else the same as it.
    static void mark_enclosing_opens(TokenStream& tokens) {
        for (size_t i = 1; i < tokens.size(); ++i) {
            const Tok& p = tokens[i - 1];
            const TK k = p.lex.kind;
            size_t enclosing = p.immutable.syntax.enclosing_open;
            if (k == TK::OpenParenthesis || k == TK::OpenBracket || k == TK::OpenBrace ||
                k == TK::ApostropheOpenBrace) {
                enclosing = i - 1;
            } else if (k == TK::CloseParenthesis || k == TK::CloseBracket || k == TK::CloseBrace) {
                const size_t open = p.immutable.syntax.matching_token;
                enclosing = open == npos || open >= i - 1 ? npos : tokens[open].immutable.syntax.enclosing_open;
            }
            tokens[i].immutable.syntax.enclosing_open = enclosing;
        }
    }

    // The statement block the `{` at `open` opens is an operand of the
    // expression around it: an inline constraint's (`r.randomize() with {`,
    // `with (a, b) {`), or a whole argument (`` `uvm_do_with(req, { a; b; })
    // ``) -- not a control's, an `->`'s, a coverpoint's.
    static bool operand_block(const TokenStream& tokens, size_t open) {
        size_t p = prev_code(tokens, open);
        if (p == npos)
            return false;
        const size_t around = tokens[open].immutable.syntax.enclosing_open;
        const size_t close = tokens[open].immutable.syntax.matching_token;
        if (around != npos && close != npos && kind_is(tokens[around], TK::OpenParenthesis) &&
            (p == around || kind_is(tokens[p], TK::Comma))) {
            const size_t n = next_code(tokens, close + 1, tokens.size());
            return n != npos && (kind_is(tokens[n], TK::Comma) || n == tokens[around].immutable.syntax.matching_token);
        }
        if (kind_is(tokens[p], TK::CloseParenthesis) && tokens[p].immutable.syntax.matching_token != npos)
            p = prev_code(tokens, tokens[p].immutable.syntax.matching_token);
        return p != npos && kind_is(tokens[p], TK::WithKeyword);
    }

    // The roles that read the ones before them, set once those are.  A `:`
    // inside brackets that has no other role (no key's, label's,
    // min:typ:max's or conditional's) is a range's.  A `#` before `(`
    // is a ParameterHash (the item parser makes a delay's a DelayHash), any
    // other a DelayHash.  An `@` after a covergroup's
    // keyword in its header, or after the name a clocking block declares
    // (`default clocking @(e);` has none), is a sampling event; any other `@`
    // an event control.  A named item's `.` follows a `(`, a `,`, a port
    // direction, a pattern key's `:` or `tagged Name`, never a member
    // select's operand.  A `(` right after a loop, `if` or case keyword
    // opens its header (ForHeaderOpen, LoopHeaderOpen, IfHeaderOpen,
    // CaseHeaderOpen); a case's reads the keyword's PropertyOperator role,
    // set before.  A `;` in a macro's arguments, at their own depth or in
    // braces there (a statement, an `if (c) {` block's or a coverpoint
    // body's item) marks them holds_statements; one inside a nested
    // parenthesis, or in a block that is an operand of an argument
    // (operand_block()), does not.
    static void finish_roles(TokenStream& tokens) {
        bool after_covergroup = false;  // a `covergroup` since the last `;`
        for (size_t i = 0; i < tokens.size(); ++i) {
            Tok& t = tokens[i];
            if (!is_code_token(t))
                continue;
            TokenRole& role = t.immutable.syntax.role;
            switch (t.lex.kind) {
            case TK::Colon:
                if (role == TokenRole::None && t.immutable.syntax.bracket_depth > 0)
                    role = TokenRole::RangeColon;
                break;
            case TK::Hash: {
                const size_t next = next_code(tokens, i + 1, tokens.size());
                role = next != npos && kind_is(tokens[next], TK::OpenParenthesis) ? TokenRole::ParameterHash
                                                                                 : TokenRole::DelayHash;
                break;
            }
            case TK::At: {
                const size_t name = prev_code(tokens, i);
                const size_t kw = name == npos ? npos : prev_code(tokens, name);
                const bool clocking = kw != npos && kind_is(tokens[name], TK::Identifier) &&
                                      kind_is(tokens[kw], TK::ClockingKeyword);
                role = after_covergroup || clocking ? TokenRole::SamplingEvent : TokenRole::EventControl;
                break;
            }
            case TK::OpenParenthesis: {
                const size_t p = prev_code(tokens, i);
                if (p == npos)
                    break;
                if (kind_is(tokens[p], TK::MacroUsage)) {
                    role = TokenRole::MacroArguments;
                } else if (kind_is(tokens[p], TK::CloseBracket) && tokens[p].immutable.syntax.matching_token != npos) {
                    const size_t owner = prev_code(tokens, tokens[p].immutable.syntax.matching_token);
                    if (owner != npos && kind_is(tokens[owner], TK::NewKeyword))
                        role = TokenRole::ArrayNewInit;
                } else if (kind_is(tokens[p], TK::ForKeyword)) {
                    role = TokenRole::ForHeaderOpen;
                } else if (has_trait(tokens[p].lex.kind, LoopWithHeader)) {
                    role = TokenRole::LoopHeaderOpen;
                } else if (kind_is(tokens[p], TK::IfKeyword)) {
                    role = TokenRole::IfHeaderOpen;
                } else if (has_trait(tokens[p].lex.kind, CaseHeaderBreak) &&
                           tokens[p].immutable.syntax.role != TokenRole::PropertyOperator &&
                           tokens[p].immutable.syntax.paren_depth == 0) {
                    role = TokenRole::CaseHeaderOpen;
                }
                break;
            }
            case TK::Semicolon: {
                size_t open = t.immutable.syntax.enclosing_open;
                while (open != npos && kind_is(tokens[open], TK::OpenBrace) && !operand_block(tokens, open))
                    open = tokens[open].immutable.syntax.enclosing_open;
                if (open != npos && tokens[open].immutable.syntax.role == TokenRole::MacroArguments)
                    tokens[open].immutable.syntax.holds_statements = true;
                break;
            }
            case TK::Identifier: {
                const size_t p = prev_code(tokens, i);
                if (p == npos)
                    break;
                const size_t n = next_code(tokens, i + 1, tokens.size());
                if (kind_is(tokens[p], TK::TaggedKeyword))
                    role = TokenRole::TaggedMember;
                else if (kind_is(tokens[p], TK::RandKeyword) && n != npos && kind_is(tokens[n], TK::OpenParenthesis))
                    role = TokenRole::RandJoin;
                break;
            }
            case TK::Dot: {
                const size_t p = prev_code(tokens, i);
                if (p == npos)
                    break;
                const size_t pp = prev_code(tokens, p);
                if (kind_is(tokens[p], TK::Comma) || kind_is(tokens[p], TK::OpenParenthesis) ||
                    is_port_direction(tokens[p].lex.kind) ||
                    tokens[p].immutable.syntax.role == TokenRole::PatternKeyColon ||
                    (kind_is(tokens[p], TK::Identifier) && pp != npos && kind_is(tokens[pp], TK::TaggedKeyword)))
                    role = TokenRole::NamedItemDot;
                break;
            }
            default:
                break;
            }
            if (kind_is(t, TK::CoverGroupKeyword))
                after_covergroup = true;
            else if (kind_is(t, TK::Semicolon))
                after_covergroup = false;
        }
    }

    // `enum {A, B}` -- an EnumBody: the `enum` keyword comes before the `{`
    // at its brace depth, with no `;` or assignment between (`enum {A =
    // {2'b0, 2'b1}}`: a member value's braces follow its `=`).
    //
    // `constraint c {`, `x dist {...}`, `coverpoint x {` -- a
    // ConstraintBrace: the keyword is the nearest one back to the item's
    // `;` or `{`; a coverpoint's `{` comes after its expression (`coverpoint
    // {a, b};` samples a concatenation).  The constraint and coverpoint
    // bodies stay scopes: the keyword roles are set by now.
    //
    // Only a brace of no kind (a Concat to be) or a BraceBlock takes one.
    static void mark_list_bodies(TokenStream& tokens) {
        auto enum_body = [&](size_t brace) {
            for (size_t j = brace; j > 0; --j) {
                const size_t k = j - 1;
                if (!is_code_token(tokens[k]))
                    continue;
                if (kind_is(tokens[k], TK::EnumKeyword))
                    return tokens[k].immutable.syntax.brace_depth == tokens[brace].immutable.syntax.brace_depth;
                if (kind_is(tokens[k], TK::Semicolon) || is_assignment_op(tokens[k].lex.kind))
                    return false;
            }
            return false;
        };
        auto constraint_brace = [&](size_t brace) {
            for (size_t n = brace; n > 0; --n) {
                const size_t i = n - 1;
                if (!is_code_token(tokens[i]))
                    continue;
                if (kind_is(tokens[i], TK::Semicolon) || kind_is(tokens[i], TK::OpenBrace))
                    return false;
                if (kind_is(tokens[i], TK::CoverPointKeyword))
                    return follows_coverpoint_expression(tokens, i, brace);
                if (kind_is(tokens[i], TK::DistKeyword) || kind_is(tokens[i], TK::ConstraintKeyword))
                    return true;
            }
            return false;
        };
        for (size_t i = 0; i < tokens.size(); ++i) {
            BracketKind& kind = tokens[i].immutable.syntax.bracket;
            if (!kind_is(tokens[i], TK::OpenBrace) || (kind != BracketKind::None && kind != BracketKind::BraceBlock))
                continue;
            if (kind == BracketKind::None && enum_body(i))
                kind = BracketKind::EnumBody;
            else if (constraint_brace(i))
                kind = BracketKind::ConstraintBrace;
        }
    }

    // Once the kinds are final: a class's own `#(` is ClassParameterPorts (its
    // `)` too).
    static void mark_class_parameter_ports(TokenStream& tokens) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            Tok& t = tokens[i];
            if (kind_is(t, TK::OpenParenthesis) && t.immutable.syntax.bracket == BracketKind::ParamList &&
                is_class_header_parameter_list(tokens, i)) {
                t.immutable.syntax.bracket = BracketKind::ClassParameterPorts;
                const size_t close = t.immutable.syntax.matching_token;
                if (close != npos && close > i && close < tokens.size())
                    tokens[close].immutable.syntax.bracket = BracketKind::ClassParameterPorts;
            }
        }
    }

    // The bracket kinds the walk left open, and the closers.  A `'{` is a
    // Pattern; a `(` of no kind is a Strength when a strength keyword comes
    // first in it (`(strong0, weak1)`, `trireg (small)`), else a Grouping; a
    // `[` or `{` of no kind is a Dimension or a Concat.  Every closer takes
    // its opener's kind.
    static void finish_bracket_kinds(TokenStream& tokens) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            BracketKind& kind = tokens[i].immutable.syntax.bracket;
            switch (tokens[i].lex.kind) {
            case TK::ApostropheOpenBrace: kind = BracketKind::Pattern; break;
            case TK::OpenParenthesis:
                if (kind == BracketKind::None) {
                    const size_t first = next_code(tokens, i + 1, tokens.size());
                    kind = first != npos && is_strength_keyword(tokens[first].lex.kind) ? BracketKind::Strength
                                                                                        : BracketKind::Grouping;
                }
                break;
            case TK::OpenBracket: if (kind == BracketKind::None) kind = BracketKind::Dimension; break;
            case TK::OpenBrace: if (kind == BracketKind::None) kind = BracketKind::Concat; break;
            default: continue;
            }
            const size_t close = tokens[i].immutable.syntax.matching_token;
            if (close != npos && close > i && close < tokens.size())
                tokens[close].immutable.syntax.bracket = kind;
        }
    }

    // The role of a keyword, or ScopeOpen/ScopeClose on a brace; run()
    // writes it once, after the walk.  A `{` is a ScopeOpen when the walk
    // made it a BraceBlock (before mark_struct_bodies() turns a struct body
    // holding a `;` into a StructBody), its `}` a ScopeClose.
    static TokenRole keyword_role(const TokenStream& tokens, size_t i) {
        const Tok& t = tokens[i];
        const TK k = t.lex.kind;
        if (is_property_operator_keyword(t))
            return TokenRole::PropertyOperator;
        if (k == TK::OpenBrace)
            return t.immutable.syntax.bracket == BracketKind::BraceBlock ? TokenRole::ScopeOpen : TokenRole::None;
        if (k == TK::CloseBrace) {
            // Pairing through matching_token is what stops an expression
            // brace's `}` from dropping a level it never added.
            const size_t open = t.immutable.syntax.matching_token;
            return open != npos && kind_is(tokens[open], TK::OpenBrace) &&
                           tokens[open].immutable.syntax.bracket == BracketKind::BraceBlock
                       ? TokenRole::ScopeClose
                       : TokenRole::None;
        }
        // Nothing closes a prototype, so it opens no scope.
        if (is_prototype_at(tokens, i))
            return TokenRole::Prototype;
        // A design unit opens no ScopeOpen: IndentPass indents its body by
        // default_indent_level_inside_outmost_block.
        if (opens_design_unit_at(tokens, i))
            return TokenRole::DesignUnitOpen;
        if (is_procedural_block_at(tokens, i))
            return TokenRole::Process;
        if (k == TK::ForkKeyword)
            return is_fork_block_open(tokens, i) ? TokenRole::ForkBlock : TokenRole::None;
        if (is_close_block(k))
            return TokenRole::ScopeClose;
        if (!is_open_block(k) || is_covergroup_sample_function_header(tokens, i))
            return TokenRole::None;
        // `property`/`sequence` open a block only as a declaration.  After an
        // assertion keyword they introduce an expression, which no
        // `endproperty` ever closes:  `a_x: assert property (@(posedge c) a);`
        if (k == TK::PropertyKeyword || k == TK::SequenceKeyword) {
            const size_t p = prev_code(tokens, i);
            if (p != npos && has_trait(tokens[p].lex.kind, Assertion))
                return TokenRole::None;
        }
        if (k == TK::ClockingKeyword && !declares_clocking_block(tokens, i))
            return TokenRole::None;
        return TokenRole::ScopeOpen;
    }

    // BracketKind::StructBody, in one pass: a `{` opens a struct or
    // union body when the keyword is in its header -- the code since the last
    // `;`, `{` or `}`.  Qualifiers sit between (`struct packed {`, `union
    // tagged packed {`); expression braces and aggregate literals have none.
    // A macro call's arguments are their own header: `` `FOO(struct) z =
    // {a, b}`` opens no body after the call.
    static void mark_struct_bodies(TokenStream& tokens) {
        bool keyword = false;
        std::vector<std::pair<size_t, bool>> calls;  // macro argument close, keyword before
        for (size_t i = 0; i < tokens.size(); ++i) {
            Tok& t = tokens[i];
            if (kind_is(t, TK::OpenBrace) && keyword)
                t.immutable.syntax.bracket = BracketKind::StructBody;
            if (!is_code_token(t))
                continue;
            if (!calls.empty() && i == calls.back().first) {
                keyword = calls.back().second;
                calls.pop_back();
                continue;
            }
            if (kind_is(t, TK::OpenParenthesis) && t.immutable.syntax.matching_token != npos &&
                t.immutable.syntax.matching_token > i) {
                const size_t macro = prev_code(tokens, i);
                if (macro != npos && kind_is(tokens[macro], TK::MacroUsage)) {
                    calls.push_back({t.immutable.syntax.matching_token, keyword});
                    keyword = false;
                    continue;
                }
            }
            if (kind_is(t, TK::Semicolon) || kind_is(t, TK::OpenBrace) || kind_is(t, TK::CloseBrace))
                keyword = false;
            else if (kind_is(t, TK::StructKeyword) || kind_is(t, TK::UnionKeyword))
                keyword = true;
        }
    }

public:
    // Whether step 2 (the item parser) runs.  The merged stream of a file
    // with conditional directives skips it: it holds every branch at once,
    // and format_tokens() copies each token's item facts from the run that
    // owns it.
    enum class Items { Parse, Skip };

    void run(TokenStream& tokens, Items items = Items::Parse) {
        for (Tok& t : tokens) {
            t.immutable.syntax.bracket = BracketKind::None;
            t.immutable.syntax.role = TokenRole::None;
            t.immutable.syntax.item_first = npos;
            t.immutable.syntax.item_parent = npos;
            t.immutable.syntax.item_kind = ItemKind::None;
            t.immutable.syntax.starts_item = false;
            t.immutable.syntax.item_level = 0;
            t.immutable.syntax.nested_level = 0;
            t.immutable.syntax.item_body = ItemBody::None;
            t.immutable.syntax.member_kind = ItemKind::None;
        }
        mark_header_keywords(tokens);
        std::vector<size_t> parens, brackets, braces;
        // Paren/bracket depth at each open brace, so a `;` nested inside
        // parentheses is not mistaken for the brace's own statement separator.
        std::vector<std::pair<int, int>> brace_ctx;
        int pd = 0, bd = 0, brd = 0;
        bool in_covergroup = false;
        bool in_modport = false;
        bool in_clocking_block = false;
        // Braces open at a covergroup's `function`: a cross body holds
        // function declarations, so its `{` is still open at `endfunction`.
        size_t covergroup_function_braces = 0;
        // Brace depth at each open `randsequence`, innermost last: a
        // production's `{ ... }` code block holds statements again.
        std::vector<int> production_brace_depths;
        // Broken code recovers here.  A `(` or `[` still open at a token that
        // can never stand inside one (`endmodule`, `always_ff`, ...) or at a
        // `;` that ends a statement was never closed: dropping it keeps one
        // missing `)` from joining the rest of the file onto one line.
        // Nothing inside a macro argument recovers: it may hold anything.
        // An assertion's property may hold `;` (`case` items) and the
        // `always` operator.
        // Inside the arguments of a call whose callee kind `holds`.
        auto in_arguments_of = [&](auto holds) {
            for (size_t j : parens) {
                const size_t p = prev_code(tokens, j);
                if (p != npos && holds(tokens[p].lex.kind)) return true;
            }
            return false;
        };
        auto in_macro_arguments = [&] { return in_arguments_of([](TK k) { return k == TK::MacroUsage; }); };
        auto in_property = [&] {
            return in_arguments_of([](TK k) { return has_trait(k, PropertyArguments); });
        };
        // Every `(` / `[` opened inside the innermost open brace (or at all,
        // outside any brace).  The depths always equal the stack sizes.
        auto inside_brace = [&](size_t open) { return braces.empty() || open > braces.back(); };
        auto drop_groups = [&] {
            while (!parens.empty() && inside_brace(parens.back())) parens.pop_back();
            while (!brackets.empty() && inside_brace(brackets.back())) brackets.pop_back();
            pd = static_cast<int>(parens.size());
            bd = static_cast<int>(brackets.size());
        };
        auto recover = [&](size_t i) {
            const Tok& t = tokens[i];
            if (!is_code_token(t) || (parens.empty() && brackets.empty() && braces.empty()))
                return;
            // A deferred assertion's `final` (`assert final (c);`) is no
            // procedural block: a randsequence code block's brace holds it.
            const bool unit_level =
                is_unit_level_sync_keyword(t.lex.kind) && !is_deferred_assertion_final(tokens, i);
            if (unit_level || is_statement_sync_keyword(t.lex.kind)) {
                if (in_macro_arguments() || (kind_is(t, TK::AlwaysKeyword) && in_property()))
                    return;
                // Braces may hold statements (`constraint`, `randsequence`
                // code blocks), so only a unit-level keyword drops them --
                // an `endfunction` in a cross body, those the function opened.
                if (unit_level) {
                    const size_t kept = in_covergroup && kind_is(t, TK::EndFunctionKeyword)
                                            ? std::min(covergroup_function_braces, braces.size())
                                            : 0;
                    // `assign c = {a, b;` -- its `;` made the brace a
                    // block; an unclosed one indents nothing, and its `;`
                    // is no block item.  A closed brace inside keeps its own.
                    for (size_t j = kept; j < braces.size(); ++j) {
                        tokens[braces[j]].immutable.syntax.bracket = BracketKind::None;
                        const size_t end = j + 1 < braces.size() ? braces[j + 1] : i;
                        for (size_t n = braces[j] + 1; n < end; ++n) {
                            Tok& inner = tokens[n];
                            if (kind_is(inner, TK::OpenBrace) && inner.immutable.syntax.matching_token != npos &&
                                inner.immutable.syntax.matching_token > n)
                                n = inner.immutable.syntax.matching_token;
                            else if (inner.immutable.syntax.role == TokenRole::BlockItemSemicolon)
                                inner.immutable.syntax.role = TokenRole::None;
                        }
                    }
                    braces.resize(kept);
                    brace_ctx.resize(kept);
                    brd = static_cast<int>(kept);
                    production_brace_depths.clear();
                }
                drop_groups();
                return;
            }
            // `foo(a, b;` -- a `;` inside a paren or bracket.  Only a `for`
            // header and a macro argument hold one.
            if (!kind_is(t, TK::Semicolon))
                return;
            const bool open_group = (!parens.empty() && inside_brace(parens.back())) ||
                                    (!brackets.empty() && inside_brace(brackets.back()));
            if (!open_group || in_macro_arguments() || in_property())
                return;
            for (size_t j : parens) {
                const size_t p = prev_code(tokens, j);
                if (inside_brace(j) && p != npos && kind_is(tokens[p], TK::ForKeyword))
                    return;
            }
            drop_groups();
        };
        for (size_t i = 0; i < tokens.size(); ++i) {
            auto& t = tokens[i];
            recover(i);
            if (kind_is(t, TK::EndClockingKeyword))
                in_clocking_block = false;
            t.immutable.syntax.paren_depth = pd;
            t.immutable.syntax.bracket_depth = bd;
            t.immutable.syntax.brace_depth = brd;
            t.immutable.syntax.in_covergroup = in_covergroup;
            t.immutable.syntax.in_modport = in_modport;
            t.immutable.syntax.in_clocking_block = in_clocking_block;
            if (kind_is(t, TK::EndSequenceKeyword) && !production_brace_depths.empty())
                production_brace_depths.pop_back();
            t.immutable.syntax.in_production =
                !production_brace_depths.empty() && brd == production_brace_depths.back();
            if (kind_is(t, TK::RandSequenceKeyword))
                production_brace_depths.push_back(brd);

            if (kind_is(t, TK::OpenParenthesis)) {
                size_t prev_i = prev_code(tokens, i);
                const Tok* prev = prev_i == npos ? nullptr : &tokens[prev_i];
                const bool parameter_list = prev && kind_is(*prev, TK::Hash);
                // An attribute's own `(` opens no argument list, and one
                // before a list is no part of the callee: `(* a *) (* b *)`
                // is two attributes, `f (* a *) (b)` calls f.
                const bool opens_attribute = t.lex.in_attribute_instance && i + 1 < tokens.size() &&
                                             tokens[i + 1].lex.in_attribute_instance &&
                                             kind_is(tokens[i + 1], TK::Star);
                size_t callee_i = prev_i;
                while (!t.lex.in_attribute_instance && callee_i != npos &&
                       tokens[callee_i].lex.in_attribute_instance)
                    callee_i = prev_code(tokens, callee_i);
                const Tok* callee = opens_attribute || callee_i == npos ? nullptr : &tokens[callee_i];
                // `f(a)(b)` chains a call onto a call.  The `)` of an event
                // control, a `disable iff`, a cycle delay or a control header
                // ends no callee: `@(posedge clk) (req, v = d) |-> gnt` and
                // `disable iff (rst) (a && b) |-> c` open a parenthesised
                // expression, which is not a list to break per argument.
                bool after_callee_paren = callee && kind_is(*callee, TK::CloseParenthesis);
                if (after_callee_paren) {
                    const size_t prev_open = callee->immutable.syntax.matching_token;
                    const size_t before = prev_open == npos ? npos : prev_code(tokens, prev_open);
                    if (before != npos &&
                        (kind_is(tokens[before], TK::IffKeyword) || kind_is(tokens[before], TK::DoubleHash) ||
                         tokens[prev_open].immutable.syntax.bracket == BracketKind::EventList ||
                         tokens[prev_open].immutable.syntax.bracket == BracketKind::ControlHeader))
                        after_callee_paren = false;
                }
                // `super.new(name)`, `c = new(a, b)` -- a constructor call.
                const bool argument_list = callee &&
                    (kind_is(*callee, TK::Identifier) || kind_is(*callee, TK::SystemIdentifier) ||
                     kind_is(*callee, TK::MacroUsage) || kind_is(*callee, TK::NewKeyword) || after_callee_paren);
                // `module m (` is call-shaped too: the port list wins.
                // mark_subroutine_formals() turns a declaration's formals
                // into SubroutineFormals; finish_bracket_kinds() makes any
                // other `(` a Grouping.
                const bool port_list = !parameter_list && pd == 0 && find_header_keyword_before(tokens, i) != npos;
                // `@(e)` holds an event list; `if (c)`, `case (s)`, `wait (e)`
                // a control header.  So does an intra-assignment `repeat (n)`
                // until the walk below finds it.
                const bool event_list = prev && kind_is(*prev, TK::At);
                const bool control_header =
                    prev && !kind_is(*prev, TK::Hash) && has_trait(prev->lex.kind, ClosesHeaderOwner);
                // A modport item's own parentheses: its name follows
                // `modport` or, in `modport a (...), b (...);`, a comma at
                // the keyword's depth.  A port expression `.a(addr)` and a
                // prototype `import task send(...)` inside the item are not.
                const size_t before_name =
                    prev && kind_is(*prev, TK::Identifier) ? prev_code(tokens, prev_i) : npos;
                const bool modport_ports =
                    before_name != npos &&
                    (kind_is(tokens[before_name], TK::ModPortKeyword) ||
                     (kind_is(tokens[before_name], TK::Comma) && t.immutable.syntax.in_modport && pd == 0));
                t.immutable.syntax.bracket = parameter_list ? BracketKind::ParamList
                                             : port_list    ? BracketKind::PortList
                                             : modport_ports ? BracketKind::ModportPorts
                                             : argument_list ? BracketKind::ArgList
                                             : event_list ? BracketKind::EventList
                                             : control_header ? BracketKind::ControlHeader
                                                             : BracketKind::None;
            }

            if (t.lex.comment_kind != CommentLexemeKind::None) {
                bool comma_interstitial_block = false;
                if (t.immutable.input_trivia.starts_original_line &&
                    t.lex.comment_kind == CommentLexemeKind::Block) {
                    size_t p = prev_code(tokens, i);
                    size_t nx = next_code(tokens, i + 1, tokens.size());
                    comma_interstitial_block =
                        p != npos && kind_is(tokens[p], TK::Comma) &&
                        nx != npos &&
                        tokens[nx].immutable.input_trivia.original_newlines_before == 0;
                    // `bb,` / `` `endif `` / `/* u */ cc` -- the comment
                    // starts the line after a directive, which the output
                    // keeps on a line of its own: it is that line's comment.
                    for (size_t k = p == npos ? i : p + 1; comma_interstitial_block && k < i; ++k)
                        if (tokens[k].lex.is_directive)
                            comma_interstitial_block = false;
                }
                // `/* a */ /* b */ assign x = 1;` -- a comment that follows
                // only own-line comments on its line leads the code as they
                // do.  The first one is broken onto its own line, so calling
                // the next one trailing left it for the following run to
                // split, one comment per run.
                const bool continues_own_line_run =
                    i > 0 && tokens[i - 1].lex.comment_kind != CommentLexemeKind::None &&
                    tokens[i - 1].immutable.comment.role == CommentRole::OwnLine &&
                    t.immutable.input_trivia.original_newlines_before == 0;
                t.immutable.comment.role =
                    ((t.immutable.input_trivia.starts_original_line && !comma_interstitial_block) ||
                     continues_own_line_run)
                    ? CommentRole::OwnLine : CommentRole::Trailing;
                t.immutable.comment.ends_line =
                    i + 1 >= tokens.size() ||
                    tokens[i + 1].immutable.input_trivia.original_newlines_before > 0;
                if (t.lex.comment_kind == CommentLexemeKind::Block &&
                    t.immutable.comment.role == CommentRole::OwnLine &&
                    t.lex.text.find('\n') != std::string::npos)
                    t.immutable.comment.source_column = t.immutable.input_trivia.original_column;
            }
            if (kind_is(t, TK::CoverGroupKeyword)) in_covergroup = true;
            if (kind_is(t, TK::FunctionKeyword)) covergroup_function_braces = braces.size();
            if (kind_is(t, TK::ModPortKeyword)) in_modport = true;
            if (declares_clocking_block(tokens, i))
                in_clocking_block = true;
            if (kind_is(t, TK::OpenParenthesis)) { parens.push_back(i); ++pd; }
            else if (kind_is(t, TK::CloseParenthesis)) { if (!parens.empty()) { auto j = parens.back(); parens.pop_back(); tokens[j].immutable.syntax.matching_token = i; t.immutable.syntax.matching_token = j; } pd = std::max(0, pd - 1); }
            else if (kind_is(t, TK::OpenBracket)) { brackets.push_back(i); ++bd; }
            else if (kind_is(t, TK::CloseBracket)) { if (!brackets.empty()) { auto j = brackets.back(); brackets.pop_back(); tokens[j].immutable.syntax.matching_token = i; t.immutable.syntax.matching_token = j; } bd = std::max(0, bd - 1); }
            // ApostropheOpenBrace (`'{`) is a single token but it opens a brace
            // exactly like OpenBrace does.  Leaving it off the stack made every
            // assignment pattern's `}` pop the wrong entry -- or nothing at all,
            // leaving matching_token unset -- and left brace_depth short by one
            // for the rest of the file.
            else if (kind_is(t, TK::OpenBrace) || kind_is(t, TK::ApostropheOpenBrace)) {
                // `{` is overloaded in SystemVerilog: it opens a constraint
                // or coverage body, but also a concatenation, a set-membership
                // list, an assignment pattern and a streaming expression.
                // Only a statement block holds a `;` at its own depth, so that
                // is what makes a brace a BraceBlock -- a TokenKind fact, not
                // a lookbehind enumerating `constraint`, `coverpoint`,
                // `cross`, `dist` and every `foreach`/`if` inside them.
                // `constraint c {`, and inside one `foreach (q[i]) {`,
                // `if (a) {`, `else {`: a constraint block, whatever it
                // holds (`` { `A(q[i]) } `` has no `;` to say so).
                if (kind_is(t, TK::OpenBrace) && opens_constraint_block(tokens, i, braces))
                    t.immutable.syntax.bracket = BracketKind::BraceBlock;
                braces.push_back(i); brace_ctx.emplace_back(pd, bd); ++brd;
            }
            else if (kind_is(t, TK::CloseBrace)) {
                if (!braces.empty()) {
                    auto j = braces.back(); braces.pop_back(); brace_ctx.pop_back();
                    tokens[j].immutable.syntax.matching_token = i; t.immutable.syntax.matching_token = j;
                    // A brace that directly holds a statement block is one:
                    // `constraint c { foreach (q[i]) { q[i] > 0; } }` has no
                    // `;` of its own, and no expression brace holds a block.
                    if (tokens[j].immutable.syntax.bracket == BracketKind::BraceBlock && !braces.empty() &&
                        brace_ctx.back() == std::pair<int, int>(pd, bd))
                        tokens[braces.back()].immutable.syntax.bracket = BracketKind::BraceBlock;
                }
                brd = std::max(0, brd - 1);
            }
            if (kind_is(t, TK::Semicolon)) {
                // A `;` at the brace's own depth makes the brace a statement
                // block.  No expression brace can hold one.
                // Any other `;` inside parentheses separates a `for` header's
                // clauses (or sits in a macro argument or a property).
                if (!braces.empty() && brace_ctx.back() == std::pair<int, int>(pd, bd)) {
                    tokens[braces.back()].immutable.syntax.bracket = BracketKind::BraceBlock;
                    t.immutable.syntax.role = TokenRole::BlockItemSemicolon;
                } else if (pd > 0) {
                    t.immutable.syntax.role = TokenRole::ForHeaderSemicolon;
                }
                in_modport = false;
            }
            if (kind_is(t, TK::EndGroupKeyword))
                in_covergroup = false;
        }
        mark_property_expressions(tokens);
        mark_subroutine_formals(tokens);
        mark_named_items(tokens);
        mark_use_clause_colons(tokens);
        mark_enclosing_opens(tokens);
        for (size_t i = 0; i < tokens.size(); ++i) {
            // `bins t = (1 [->2] => 0);` -- a transition list repeats a value the
            // way a sequence repeats an expression, and sits in parentheses.
            const bool in_transition =
                tokens[i].immutable.syntax.in_covergroup && tokens[i].immutable.syntax.paren_depth > 0;
            if (!kind_is(tokens[i], TK::OpenBracket) ||
                !(tokens[i].immutable.syntax.in_property_expr || in_transition))
                continue;
            // `[*n]`, `[+]`, `[->n]`, `[=n]`: the operator is not the
            // implication or assignment it spells.
            const size_t op = next_code(tokens, i + 1, tokens.size());
            if (op != npos && (kind_is(tokens[op], TK::Star) || kind_is(tokens[op], TK::Plus) ||
                               kind_is(tokens[op], TK::MinusArrow) || kind_is(tokens[op], TK::Equals)))
                tokens[i].immutable.syntax.bracket = BracketKind::Repetition;
        }

        // A constraint or coverpoint body with no item in it -- `constraint c {}`,
        // or one holding only comments or macros -- has no `;` to say so, and is
        // a block all the same: its `}` closes a scope and a label may follow
        // it.
        auto holds_only_macros = [&](size_t open, size_t close) {
            size_t k = next_code(tokens, open + 1, tokens.size());
            while (k != npos && k < close && kind_is(tokens[k], TK::MacroUsage))
                k = next_code(tokens, macro_invocation_end(tokens, k) + 1, tokens.size());
            return k == close;
        };
        for (size_t i = 0; i < tokens.size(); ++i) {
            auto& t = tokens[i];
            if (!kind_is(t, TK::OpenBrace) || t.immutable.syntax.bracket == BracketKind::BraceBlock ||
                t.immutable.syntax.paren_depth > 0 || t.immutable.syntax.matching_token == npos ||
                !holds_only_macros(i, t.immutable.syntax.matching_token))
                continue;
            for (size_t n = i; n > 0; --n) {
                const auto& h = tokens[n - 1];
                if (!is_code_token(h))
                    continue;
                if (kind_is(h, TK::Semicolon) || kind_is(h, TK::OpenBrace) || kind_is(h, TK::CloseBrace))
                    break;
                if (kind_is(h, TK::CoverPointKeyword) || kind_is(h, TK::ConstraintKeyword)) {
                    if (kind_is(h, TK::ConstraintKeyword) || follows_coverpoint_expression(tokens, n - 1, i))
                        t.immutable.syntax.bracket = BracketKind::BraceBlock;
                    break;
                }
            }
        }

        // Keyword roles and the scopes of braces.  A brace's scope can only be
        // settled once every brace has been classified and matched, and a
        // property operator once the property expressions are marked, which
        // is why this is a second pass rather than part of the walk above.  An
        // expression brace opens no scope, and its closing brace must close
        // none either, or the indent level drifts for the rest of the file.
        for (size_t i = 0; i < tokens.size(); ++i)
            if (const TokenRole r = keyword_role(tokens, i); r != TokenRole::None)
                tokens[i].immutable.syntax.role = r;
        // A struct or union body is a block when a `;` says so (above);
        // mark_struct_bodies() then makes it a StructBody.  From here on a
        // `{` opens a statement block -- a BraceBlock, or a StructBody that
        // holds a `;` -- exactly when it is a ScopeOpen.
        mark_struct_bodies(tokens);

        // `end : blk`, `begin : blk`, `endmodule : m` -- a colon that names
        // the block its keyword opens or closes.  Only keywords take a label;
        // a `}` never does, so `{a, b}: y = 0;` is a case label and
        // `c ? {a} : {b}` a conditional.
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (!kind_is(tokens[i], TK::Colon))
                continue;
            const size_t p = prev_code(tokens, i);
            if (p == npos)
                continue;
            const TK k = tokens[p].lex.kind;
            if (k == TK::BeginKeyword || tokens[p].immutable.syntax.role == TokenRole::ForkBlock ||
                (is_close_block(k) && k != TK::CloseBrace) || is_outer_close(k))
                tokens[i].immutable.syntax.role = TokenRole::BlockNameColon;
        }

        // `{<<8{x}}` -- the `<<` of a stream concatenation, not the shift it
        // is spelled like, and the `{` it opens.  A shift can never directly
        // follow `{`, because a concatenation element cannot begin with one,
        // so the position alone separates them without any lookahead.
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (!kind_is(tokens[i], TK::LeftShift) && !kind_is(tokens[i], TK::RightShift))
                continue;
            const size_t open = prev_code(tokens, i);
            if (open == npos || !kind_is(tokens[open], TK::OpenBrace))
                continue;
            tokens[i].immutable.syntax.role = TokenRole::StreamOperator;
            if (tokens[open].immutable.syntax.bracket == BracketKind::None)
                tokens[open].immutable.syntax.bracket = BracketKind::Stream;
            // The operand's `{`: the first brace after the operator at its
            // level, past a slice size of any shape (`8`, `byte`, `p::N`,
            // `(W + 1)`, `W[1]`), whose brackets are crossed whole.
            for (size_t k = next_code(tokens, i + 1, tokens.size()); k != npos;
                 k = next_code(tokens, k + 1, tokens.size())) {
                const TK kind = tokens[k].lex.kind;
                if (kind == TK::OpenBrace || kind == TK::ApostropheOpenBrace) {
                    tokens[k].immutable.syntax.role = TokenRole::StreamOperand;
                    break;
                }
                if ((kind == TK::OpenParenthesis || kind == TK::OpenBracket) &&
                    tokens[k].immutable.syntax.matching_token != npos && tokens[k].immutable.syntax.matching_token > k)
                    k = tokens[k].immutable.syntax.matching_token;
                else if (kind == TK::CloseBrace || kind == TK::CloseParenthesis || kind == TK::CloseBracket ||
                         kind == TK::Semicolon || kind == TK::Comma)
                    break;
            }
        }

        // `{4{a}}`, `{(N){a}}`, `{2'd2{a}}`, `{W - 1{a}}`, `{{N}{a}}` --
        // the inner brace of a replication follows its multiplier, an
        // expression, directly after the outer `{`, or after the `'{` of a
        // replicated assignment pattern (`'{4{a}}`).  The walk back crosses
        // only what an expression holds outside its parentheses and brackets;
        // anything else -- `,`, a `:` (`'{a: {x}}` gives a key a value), the
        // `<<` of a stream (`{<<8{x}}`) -- means the brace is no replication's.
        // A multiplier ends in an operand: `{e & {f}}` and `{c ? {x} : {y}}`
        // hold braces that are operands themselves.
        auto ends_multiplier = [](TK k) {
            return k == TK::IntegerLiteral || k == TK::Identifier || k == TK::MacroUsage ||
                   k == TK::RealLiteral || k == TK::UnbasedUnsizedLiteral ||
                   k == TK::CloseParenthesis || k == TK::CloseBracket || k == TK::CloseBrace;
        };
        auto in_multiplier = [](TK k) {
            return k == TK::IntegerLiteral || k == TK::Identifier || k == TK::MacroUsage ||
                   k == TK::RealLiteral || k == TK::IntegerBase ||
                   k == TK::UnbasedUnsizedLiteral || k == TK::SystemIdentifier ||
                   k == TK::Dot || k == TK::DoubleColon || k == TK::UnitSystemName ||
                   k == TK::Dollar || (is_binary_op(k) && k != TK::InsideKeyword) ||
                   is_unary_op(k);
        };
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (!kind_is(tokens[i], TK::OpenBrace) || tokens[i].immutable.syntax.role == TokenRole::ScopeOpen)
                continue;
            size_t k = prev_code(tokens, i);
            if (k == npos || !ends_multiplier(tokens[k].lex.kind))
                continue;
            bool operand = false;
            while (k != npos) {
                const TK kind = tokens[k].lex.kind;
                if (kind == TK::CloseParenthesis || kind == TK::CloseBracket ||
                    kind == TK::CloseBrace) {
                    k = tokens[k].immutable.syntax.matching_token;
                } else if (!in_multiplier(kind) || tokens[k].immutable.syntax.role == TokenRole::StreamOperator) {
                    break;
                }
                if (k == npos)
                    break;
                operand = true;
                k = prev_code(tokens, k);
            }
            if (operand && k != npos &&
                ((kind_is(tokens[k], TK::OpenBrace) && tokens[k].immutable.syntax.role != TokenRole::ScopeOpen) ||
                 kind_is(tokens[k], TK::ApostropheOpenBrace)))
                tokens[i].immutable.syntax.bracket = BracketKind::Replication;
        }

        // `q <= repeat (n) @(e) d;` -- a `repeat` right after an assignment
        // operator is a timing control on that assignment, not a loop.
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (!kind_is(tokens[i], TK::RepeatKeyword) || !is_code_token(tokens[i]))
                continue;
            const size_t op = prev_code(tokens, i);
            if (op == npos || !(kind_is(tokens[op], TK::Equals) || kind_is(tokens[op], TK::LessThanEquals)))
                continue;
            tokens[i].immutable.syntax.role = TokenRole::IntraAssignRepeat;
            // Its `(` heads no control: the walk took it for one.
            const size_t open = next_code(tokens, i + 1, tokens.size());
            if (open != npos && tokens[open].immutable.syntax.bracket == BracketKind::ControlHeader)
                tokens[open].immutable.syntax.bracket = BracketKind::None;
        }

        mark_min_typ_max_colons(tokens);
        mark_pattern_key_colons(tokens);
        finish_roles(tokens);
        mark_list_bodies(tokens);
        finish_bracket_kinds(tokens);
        mark_class_parameter_ports(tokens);
        mark_nested_bodies(tokens);
        // Step 2: items, from the roles and kinds above (formatter_items.hpp).
        // It also writes the roles and kinds that need an item start:
        // CaseItemColon, LabelColon, DoWhileWhile, a macro's MacroItemEnd,
        // MacroLineBreak and ExpressionMacroEnd, a `<=`'s, PrefixOperator,
        // DeclarationStart, PackedDimensionOpen, TrailingDimensionOpen, a
        // delay's DelayHash and Grouping, InstancePorts, InstanceParams and
        // GateTerminals, a `,`'s ItemComma or ListComma, a header's item_body,
        // and a brace-body member's member_kind and nested_level.
        if (items == Items::Parse)
            StructureParser(tokens).run();
    }

private:
    // SyntaxFacts::nested_body.  Needs the roles and bracket kinds above.
    static void mark_nested_bodies(TokenStream& tokens) {
        for (size_t h = 0; h < tokens.size(); ++h) {
            Tok& t = tokens[h];
            t.immutable.syntax.nested_body = npos;
            const size_t block = t.immutable.syntax.enclosing_open;
            if (!is_code_token(t) || block == npos || !kind_is(tokens[block], TK::OpenBrace) ||
                !opens_statement_block(tokens[block]) || tokens[block].immutable.syntax.paren_depth == 0)
                continue;
            size_t body = npos;
            if (kind_is(t, TK::ElseKeyword)) {
                body = next_code(tokens, h + 1, tokens.size());
                // `else if (c)` is one header; with a comment between them
                // the `if` is the else's body, as the item parser reads it.
                bool commented = false;
                for (size_t c = h + 1; body != npos && c < body; ++c)
                    commented = commented || tokens[c].lex.comment_kind != CommentLexemeKind::None;
                if (body != npos && !commented && kind_is(tokens[body], TK::IfKeyword))
                    continue;
            } else if (is_single_stmt_control(t)) {
                const size_t open = next_code(tokens, h + 1, tokens.size());
                if (open == npos)
                    continue;
                const TokenRole r = tokens[open].immutable.syntax.role;
                const size_t close = tokens[open].immutable.syntax.matching_token;
                if ((r != TokenRole::IfHeaderOpen && r != TokenRole::ForHeaderOpen &&
                     r != TokenRole::LoopHeaderOpen) ||
                    close == npos || close <= open)
                    continue;
                body = next_code(tokens, close + 1, tokens.size());
            }
            if (body != npos && !(kind_is(tokens[body], TK::OpenBrace) && opens_statement_block(tokens[body])))
                t.immutable.syntax.nested_body = body;
        }
    }

    // SyntaxFacts::in_property_expr.  Needs matching_token, so it runs after
    // the delimiter walk.
    static void mark_property_expressions(TokenStream& tokens) {
        auto is_assertion = [](TK k) { return has_trait(k, Assertion); };
        auto mark = [&](size_t first, size_t last) {
            for (size_t k = first; k <= last && k < tokens.size(); ++k)
                tokens[k].immutable.syntax.in_property_expr = true;
        };
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (!is_code_token(tokens[i]))
                continue;
            const TK k = tokens[i].lex.kind;
            const bool decl_keyword = k == TK::PropertyKeyword || k == TK::SequenceKeyword;
            size_t open = npos;
            if (k == TK::ExpectKeyword) {
                open = next_code(tokens, i + 1, tokens.size());
            } else if (decl_keyword) {
                const size_t p = prev_code(tokens, i);
                if (p != npos && is_assertion(tokens[p].lex.kind)) {
                    open = next_code(tokens, i + 1, tokens.size());
                } else {
                    // A declaration: through its end keyword.
                    const TK end_kind = k == TK::PropertyKeyword ? TK::EndPropertyKeyword
                                                                 : TK::EndSequenceKeyword;
                    size_t e = i + 1;
                    while (e < tokens.size() && !kind_is(tokens[e], end_kind))
                        ++e;
                    if (e < tokens.size()) {
                        mark(i + 1, e - 1);
                        i = e;
                    }
                    continue;
                }
            }
            if (open == npos || !kind_is(tokens[open], TK::OpenParenthesis) ||
                tokens[open].immutable.syntax.matching_token == npos)
                continue;
            mark(open + 1, tokens[open].immutable.syntax.matching_token - 1);
        }
    }

    // A min:typ:max triple is one value, not a ternary.  It sits directly in
    // a delay or parameter-value list `#(...)`, or in a specify block's path
    // delay `= (...)` or timing-check arguments.  Colons that answer a `?`
    // at the same depth are the ternary's, and a `[` or `{` inside owns its
    // own colons.
    static void mark_min_typ_max_colons(TokenStream& tokens) {
        struct Open { bool mintypmax; int bd, brd, questions; };
        std::vector<Open> opens;
        bool in_specify = false;
        for (size_t i = 0; i < tokens.size(); ++i) {
            Tok& t = tokens[i];
            if (!is_code_token(t))
                continue;
            const auto& sx = t.immutable.syntax;
            if (kind_is(t, TK::SpecifyKeyword)) in_specify = true;
            else if (kind_is(t, TK::EndSpecifyKeyword)) in_specify = false;
            if (kind_is(t, TK::OpenParenthesis)) {
                const size_t owner = prev_code(tokens, i);
                const bool delay = owner != npos && kind_is(tokens[owner], TK::Hash);
                const bool specify_value = in_specify && owner != npos &&
                    (kind_is(tokens[owner], TK::Equals) || kind_is(tokens[owner], TK::SystemIdentifier));
                opens.push_back({delay || specify_value, sx.bracket_depth, sx.brace_depth, 0});
                continue;
            }
            if (kind_is(t, TK::CloseParenthesis)) {
                if (!opens.empty()) opens.pop_back();
                continue;
            }
            if (opens.empty())
                continue;
            Open& o = opens.back();
            if (sx.bracket_depth != o.bd || sx.brace_depth != o.brd)
                continue;
            if (kind_is(t, TK::Question)) ++o.questions;
            else if (kind_is(t, TK::Comma)) o.questions = 0;
            else if (kind_is(t, TK::Colon)) {
                if (o.questions > 0) --o.questions;
                else if (o.mintypmax && t.immutable.syntax.role == TokenRole::None)
                    t.immutable.syntax.role = TokenRole::MinTypMaxColon;
            }
        }
    }

    // The `:` after a key directly inside `'{...}`, and not the one that
    // answers a `?` there; that one, and a `?` of a conditional, take the
    // ternary roles.  Directives are not code: in a branch run each is
    // resolved, so what follows it continues the code before it.  (On the
    // merged stream, which holds every branch, format_tokens() replaces
    // these roles with the owning run's.)
    static void mark_pattern_key_colons(TokenStream& tokens) {
        struct Open { bool pattern; int questions; };
        // The first entry stands for the code outside every bracket; a
        // statement's `;` ends what it holds.  It is never popped.
        std::vector<Open> opens{{false, 0}};
        for (Tok& t : tokens) {
            if (!is_code_token(t))
                continue;
            switch (t.lex.kind) {
            case TK::ApostropheOpenBrace:
            case TK::OpenBrace:
            case TK::OpenParenthesis:
            case TK::OpenBracket:
                opens.push_back({kind_is(t, TK::ApostropheOpenBrace), 0});
                break;
            case TK::CloseBrace:
            case TK::CloseParenthesis:
            case TK::CloseBracket:
                if (opens.size() > 1) opens.pop_back();
                break;
            case TK::Semicolon:
                // No pattern holds a `;`: this one was never closed.
                while (opens.size() > 1 && opens.back().pattern) opens.pop_back();
                // The base entry's count resets only here and at `,` (not at a
                // block keyword or a case label).
                if (opens.size() == 1) opens.back().questions = 0;
                break;
            case TK::Comma:
                opens.back().questions = 0;
                break;
            case TK::Question:
                // `4'b1?0` -- those `?` are digits.
                if (!t.lex.continues_vector_literal) {
                    ++opens.back().questions;
                    t.immutable.syntax.role = TokenRole::TernaryQuestion;
                }
                break;
            case TK::Colon:
                if (opens.back().questions > 0) {
                    --opens.back().questions;
                    if (t.immutable.syntax.role == TokenRole::None)
                        t.immutable.syntax.role = TokenRole::TernaryColon;
                } else if (opens.back().pattern && t.immutable.syntax.role == TokenRole::None) {
                    t.immutable.syntax.role = TokenRole::PatternKeyColon;
                }
                break;
            default:
                break;
            }
        }
    }

};

// `{}` with nothing between the braces, not even a comment.
inline bool is_empty_brace_pair(const TokenStream& tokens, size_t brace) {
    return brace < tokens.size() && kind_is(tokens[brace], TK::OpenBrace) &&
           brace + 1 < tokens.size() && tokens[brace].immutable.syntax.matching_token == brace + 1;
}

// Whether `brace` sits in a statement block that is kept on its line: an
// inline constraint inside parentheses, `if (!randomize(x) with { ... })`,
// holding no comment that forces a line to end, that WrapPass does not lay
// out one statement per line (WrapMetadata::breaks_block).
inline bool is_in_inline_brace_block(const TokenStream& tokens, size_t brace) {
    if (tokens[brace].immutable.syntax.paren_depth == 0)
        return false;
    for (size_t n = brace; n > 0; --n) {
        const auto& e = tokens[n - 1];
        if (!is_code_token(e))
            continue;
        if ((kind_is(e, TK::CloseBrace) || kind_is(e, TK::CloseParenthesis)) &&
            e.immutable.syntax.matching_token != npos && e.immutable.syntax.matching_token < n - 1) {
            n = e.immutable.syntax.matching_token + 1;
            continue;
        }
        if (!kind_is(e, TK::OpenBrace))
            continue;
        if (e.immutable.syntax.role != TokenRole::ScopeOpen || e.immutable.syntax.paren_depth == 0 ||
            e.mutable_.wrap.breaks_block)
            return false;
        const size_t close = e.immutable.syntax.matching_token;
        for (size_t k = n; close != npos && k < close; ++k)
            if (tokens[k].lex.comment_kind == CommentLexemeKind::Line ||
                (tokens[k].lex.comment_kind != CommentLexemeKind::None &&
                 tokens[k].immutable.comment.role == CommentRole::OwnLine))
                return false;
        return true;
    }
    return false;
}

// The token sits directly in a statement block inside parentheses that
// WrapPass lays out one statement per line (WrapMetadata::breaks_block).
inline bool in_broken_block(const TokenStream& tokens, size_t i) {
    const size_t open = innermost_open(tokens, i);
    return open != npos && tokens[open].mutable_.wrap.breaks_block;
}

// `k` opens a statement block inside parentheses that WrapPass lays out
// one statement per line (WrapMetadata::breaks_block).
inline bool opens_broken_block(const TokenStream& tokens, size_t k) {
    const Tok& t = tokens[k];
    const size_t close = t.immutable.syntax.matching_token;
    return kind_is(t, TK::OpenBrace) && t.mutable_.wrap.breaks_block && close != npos && close > k + 1 &&
           close < tokens.size();
}

// `k` opens a statement block inside parentheses kept on its line.
inline bool opens_kept_block(const TokenStream& tokens, size_t k) {
    const Tok& t = tokens[k];
    const size_t close = t.immutable.syntax.matching_token;
    return kind_is(t, TK::OpenBrace) && opens_statement_block(t) && t.immutable.syntax.paren_depth > 0 &&
           !t.mutable_.wrap.breaks_block && !t.mutable_.wrap.block_as_text && close != npos && close > k + 1 &&
           close < tokens.size();
}

// The token is laid out as a statement's outside parentheses are: outside
// them, or directly in a broken statement block inside them
// (in_broken_block()) -- a `}` by the block it closes.
inline bool at_statement_level(const TokenStream& tokens, size_t i) {
    const size_t match = tokens[i].immutable.syntax.matching_token;
    const size_t k = kind_is(tokens[i], TK::CloseBrace) && match != npos && match < i ? match : i;
    return tokens[k].immutable.syntax.paren_depth == 0 || in_broken_block(tokens, k);
}

// Whether `brace` opens a statement block kept on its line
// (is_in_inline_brace_block() of what it holds).
inline bool opens_inline_brace_block(const TokenStream& tokens, size_t brace) {
    const Tok& b = tokens[brace];
    return b.immutable.syntax.bracket == BracketKind::BraceBlock && b.immutable.syntax.matching_token != npos &&
           b.immutable.syntax.matching_token > brace + 1 && is_in_inline_brace_block(tokens, brace + 1);
}

inline std::string extract_define_name(const std::string& raw_text) {
    constexpr std::string_view define_keyword = "define";
    size_t pos = 0;
    if (pos >= raw_text.size() || raw_text[pos] != '`')
        return {};
    ++pos;
    for (char expected : define_keyword) {
        if (pos >= raw_text.size() || raw_text[pos] != expected)
            return {};
        ++pos;
    }
    while (pos < raw_text.size() && std::isspace(static_cast<unsigned char>(raw_text[pos])))
        ++pos;
    if (pos >= raw_text.size())
        return {};
    if (raw_text[pos] == '`')
        ++pos;
    size_t begin = pos;
    while (pos < raw_text.size() &&
           (std::isalnum(static_cast<unsigned char>(raw_text[pos])) ||
            raw_text[pos] == '_' || raw_text[pos] == '$'))
        ++pos;
    return raw_text.substr(begin, pos - begin);
}

// MacroPass owns MacroMetadata.  It never changes wrapping or spacing directly;
// it only marks regions/macros that downstream passes must treat conservatively.
// Where a macro ends its item is no MacroPass decision: the item parser makes
// it, with the [format.macros] role (TokenRole::MacroItemEnd).
class MacroPass final {
public:
    explicit MacroPass(const FormatOptions& opts) : opts_(opts) {}
    void run(TokenStream& tokens) {
        MacroClassifier mc(opts_.macros);
        std::unordered_set<std::string> local_whitespace_sensitive;
        for (const auto& t : tokens) {
            if (!t.lex.is_directive)
                continue;
            // Multiline `define bodies are frozen by the lexer as one
            // whitespace-sensitive directive token.  A macro whose replacement
            // text spans physical lines often relies on argument text being
            // substituted exactly as written; remember its name so nested
            // function calls inside later invocations are not independently
            // exploded by the function-call wrapping pass.
            if (t.lex.is_whitespace_sensitive) {
                std::string name = extract_define_name(t.lex.text);
                if (!name.empty())
                    local_whitespace_sensitive.insert(std::move(name));
            }
        }
        for (auto& t : tokens) {
            if (t.lex.is_whitespace_sensitive) {
                t.mutable_.macro.suppress_alignment = true;
                t.mutable_.macro.suppress_wrapping = true;
            } else if (t.lex.is_directive) {
                t.mutable_.macro.suppress_alignment = true;
            } else if (t.lex.kind == TK::MacroUsage) {
                const std::string macro_name = MacroClassifier::extract_name(t.lex.text);
                const bool whitespace_sensitive =
                    mc.is_whitespace_sensitive(t.lex.text) ||
                    local_whitespace_sensitive.count(macro_name) > 0;
                t.mutable_.macro.suppress_alignment = true;
                // Whitespace sensitivity is about the argument spelling; the
                // role is about where the invocation sits among statements.
                // They are independent -- a multi-line `define used as a
                // declaration_like item helper is both -- so freezing the
                // arguments leaves its role (LexemeFacts::macro_role) alone.
                if (whitespace_sensitive) {
                    size_t open = layout_next(tokens, &t - tokens.data() + 1, tokens.size());
                    if (open != npos && kind_is(tokens[open], TK::OpenParenthesis)) {
                        size_t close = tokens[open].immutable.syntax.matching_token;
                        if (close != npos) {
                            for (size_t k = open + 1; k < close && k < tokens.size(); ++k) {
                                tokens[k].mutable_.macro.suppress_alignment = true;
                                tokens[k].mutable_.macro.suppress_wrapping = true;
                            }
                        }
                    }
                }
            }
        }
    }
private:
    const FormatOptions& opts_;
};

// WrapPass owns WrapMetadata and reads syntax/macro metadata.  It uses stable
// syntax/source facts only; there is no dependency on rendered columns.
class WrapPass final {
public:
    explicit WrapPass(const FormatOptions& opts) : opts_(opts) {}
    void run(TokenStream& tokens) {
        // A macro invocation that already carries its own trailing `;` in
        // source is an ordinary statement-terminated call, not the
        // semicolonless UVM/OpenTitan pattern the statement-macro line-break
        // logic below exists for.  Forcing a break at the macro token or its
        // invocation's closing parenthesis in that case would split the
        // statement's own semicolon onto its own line; the semicolon's own
        // must_break_after handling further down already places the correct
        // line break after it.
        auto next_is_source_semicolon = [&](size_t after) {
            size_t next = layout_next(tokens, after + 1, tokens.size());
            return next != npos && kind_is(tokens[next], TK::Semicolon);
        };

        mark_broken_blocks(tokens);
        for (size_t i = 0; i < tokens.size(); ++i) {
            auto& t = tokens[i];
            if (i == 0)
                t.mutable_.wrap.must_break_before = true;
            if (t.lex.comment_kind != CommentLexemeKind::None && t.immutable.comment.role == CommentRole::OwnLine) {
                t.mutable_.wrap.must_break_before = true;
                t.mutable_.wrap.must_break_after = true;
            } else if (t.immutable.comment.role == CommentRole::Trailing &&
                       t.lex.comment_kind == CommentLexemeKind::Line) {
                // A trailing line comment consumes the rest of the physical
                // line.  Treat it as a hard line boundary in the wrap layer so
                // later packing/alignment decisions cannot place the following
                // token into the comment text on the next formatting pass.
                t.mutable_.wrap.must_break_after = true;
            }
            // PP directives (ifdef/endif/else/define/…) are always on their own
            // line, inside a dimension too.
            if (t.lex.is_directive) {
                t.mutable_.wrap.must_break_before = true;
                t.mutable_.wrap.must_break_after = true;
            }
            if (kind_is(t, TK::ImportKeyword) && t.immutable.topology.header_keyword != npos) {
                // Header imports are visually separate clauses in the module
                // declaration, not ordinary same-line statements.  Break
                // before the `import` keyword so the semicolon cannot be read
                // as terminating the whole module header.
                t.mutable_.wrap.must_break_before = true;
            }
            if (t.mutable_.macro.suppress_wrapping) continue;
            // Force line break after statement-/declaration-/block-like macro invocations.
            // If the macro is followed by '(args)', break after the matching ')'; otherwise
            // break after the macro token itself.
            if (forces_line_break(t.lex.macro_role)) {
                const size_t break_at = macro_invocation_end(tokens, i);
                if (!next_is_source_semicolon(break_at))
                    tokens[break_at].mutable_.wrap.must_break_after = true;
            }
            // A semicolonless macro statement or item (`` `uvm_info(...) ``,
            // `` `ASSERT(...) ``) ends here, so the next one starts a line.
            // Where that is, is decided once, by the item parser
            // (TokenRole::MacroItemEnd); an invocation followed by its own
            // `;` never carries it.
            if (t.immutable.syntax.role == TokenRole::MacroItemEnd && !next_is_source_semicolon(i))
                t.mutable_.wrap.must_break_after = true;
            // An unknown macro the user ended a line after, before what
            // continues its expression: the break stays (MacroLineBreak).
            if (t.immutable.syntax.role == TokenRole::MacroLineBreak)
                t.mutable_.wrap.must_break_after = true;
            if (i > 0 &&
                tokens[i - 1].immutable.comment.role == CommentRole::Trailing &&
                tokens[i - 1].lex.comment_kind == CommentLexemeKind::Line)
                t.mutable_.wrap.must_break_before = true;
            // A struct member's `;` ends its line inside parentheses too:
            // `parameter type t = struct packed { logic a; logic b; }`, as
            // does a statement's in a block laid out broken there.
            if (kind_is(t, TK::Semicolon) &&
                (t.immutable.syntax.paren_depth == 0 ||
                 (innermost_open(tokens, i) != npos &&
                  (tokens[innermost_open(tokens, i)].immutable.syntax.bracket == BracketKind::StructBody ||
                   in_broken_block(tokens, i))))) {
                // Every statement-ending `;` ends its line -- including one
                // before a delay (`@(posedge clk); #1 x = y;`), which used to
                // be exempt.  The module-header `import p::*; #(...)` that
                // exemption was for breaks as a header import anyway.
                t.mutable_.wrap.must_break_after = true;
                // If a trailing comment immediately follows on the same line,
                // defer the line break to after the comment so it renders inline.
                for (size_t j = i + 1; j < tokens.size(); ++j) {
                    if (is_passthrough(tokens[j])) continue;
                    if (tokens[j].lex.comment_kind != CommentLexemeKind::None &&
                        tokens[j].immutable.comment.role == CommentRole::Trailing) {
                        t.mutable_.wrap.must_break_after = false;
                        if (j > i + 1 && tokens[j - 1].lex.comment_kind != CommentLexemeKind::None)
                            tokens[j - 1].mutable_.wrap.must_break_after = false;
                        tokens[j].mutable_.wrap.must_break_after = true;
                        continue;
                    }
                    break;
                }
            }
            if (kind_is(t, TK::Semicolon)) {
                size_t p = layout_prev(tokens, i);
                size_t open = (p != npos && kind_is(tokens[p], TK::CloseParenthesis))
                    ? tokens[p].immutable.syntax.matching_token : npos;
                size_t control = open == npos ? npos : bracket_owner(tokens, open);
                if (control != npos && tokens[control].immutable.syntax.role == TokenRole::DoWhileWhile)
                    t.mutable_.wrap.must_break_before = false;
            }
            if (kind_is(t, TK::CloseParenthesis) && t.immutable.syntax.matching_token != npos) {
                if (tokens[t.immutable.syntax.matching_token].immutable.syntax.role == TokenRole::CaseHeaderOpen) {
                    // `case (x) inside` / `case (x) matches` -- the header
                    // runs through the keyword.
                    const size_t after = layout_next(tokens, i + 1, tokens.size());
                    if (after != npos && (kind_is(tokens[after], TK::InsideKeyword) ||
                                          kind_is(tokens[after], TK::MatchesKeyword)))
                        tokens[after].mutable_.wrap.must_break_after = true;
                    else
                        t.mutable_.wrap.must_break_after = true;
                }
            }
            // `generate` opens a region like `begin`; its first item starts
            // the next line.
            if (kind_is(t, TK::GenerateKeyword) || kind_is(t, TK::SpecifyKeyword) ||
                kind_is(t, TK::TableKeyword))
                t.mutable_.wrap.must_break_after = true;
            // Each UDP row is a line of its own.
            if (t.lex.is_table_row)
                t.mutable_.wrap.must_break_before = true;
            // `randcase` has no header; its first item starts the next line.
            if (kind_is(t, TK::RandCaseKeyword))
                t.mutable_.wrap.must_break_after = true;
            // Close-block keywords always start a new line; CloseBrace only when
            // not inside a parenthesised expression (e.g. `inside {A, B}`).
            const bool property_keyword = t.immutable.syntax.role == TokenRole::PropertyOperator;
            const bool fork_block = t.immutable.syntax.role == TokenRole::ForkBlock;
            // `` `FOO(begin x = 1; end) `` -- a block keyword inside
            // parentheses is text in a macro argument; no block of the
            // language sits there.  The `;` beside it already stays on the
            // line (see above), so the keywords do too: breaking at them
            // alone expanded half the argument and left the macro's `)` on a
            // line of its own.  A `}` has its own rules below.
            const bool block_keyword_in_argument =
                !at_statement_level(tokens, i) && !property_keyword &&
                (kind_is(t, TK::BeginKeyword) || kind_is(t, TK::ElseKeyword) || fork_block ||
                 (is_close_block(t.lex.kind) && !kind_is(t, TK::CloseBrace)));
            const bool closes_broken_block = kind_is(t, TK::CloseBrace) && t.immutable.syntax.matching_token != npos &&
                                             t.immutable.syntax.matching_token < i &&
                                             tokens[t.immutable.syntax.matching_token].mutable_.wrap.breaks_block;
            if (is_outer_close(t.lex.kind) || closes_broken_block ||
                (is_close_block(t.lex.kind) && !property_keyword && !block_keyword_in_argument &&
                 !(kind_is(t, TK::CloseBrace) &&
                   (!at_statement_level(tokens, i) ||
                    is_empty_brace_pair(tokens, t.immutable.syntax.matching_token) ||
                    (t.immutable.syntax.matching_token != npos &&
                     t.immutable.syntax.role != TokenRole::ScopeClose)))))
                t.mutable_.wrap.must_break_before = true;
            size_t next_i = layout_next(tokens, i + 1, tokens.size());
            bool followed_by_label_colon =
                next_i != npos && tokens[next_i].immutable.syntax.role == TokenRole::BlockNameColon;
            // `} name;`, and `} [1:0] name;` -- a packed dimension after a
            // struct, union or enum body belongs to the declaration the `}`
            // is in the middle of.  A statement block's `}` is in the middle
            // of nothing: `foreach (a[i]) { ... } b == 1;` in a constraint, or
            // `cx: cross a, b { ... } cy: cross a, b;`, starts a new item.
            const size_t close_opener = kind_is(t, TK::CloseBrace) ? t.immutable.syntax.matching_token : npos;
            const bool closes_statement_block =
                close_opener != npos && opens_statement_block(tokens[close_opener]);
            bool close_brace_before_decl_name =
                kind_is(t, TK::CloseBrace) && !closes_statement_block && next_i != npos &&
                (kind_is(tokens[next_i], TK::Identifier) || kind_is(tokens[next_i], TK::SystemIdentifier) ||
                 kind_is(tokens[next_i], TK::OpenBracket));
            bool close_brace_before_semicolon =
                kind_is(t, TK::CloseBrace) && next_i != npos && kind_is(tokens[next_i], TK::Semicolon);
            // `end else begin` / `} else {` -- with wrap_end_else_clauses off the
            // `else` shares the line of the block it follows, whichever kind of
            // block that is.
            bool close_before_inline_else =
                (kind_is(t, TK::CloseBrace) || kind_is(t, TK::EndKeyword)) && next_i != npos &&
                kind_is(tokens[next_i], TK::ElseKeyword) &&
                !opts_.statement.wrap_end_else_clauses;
            // `endcase;` -- a property's `case` is an expression, and the
            // `;` that ends the property follows it on its line.
            bool property_endcase_before_semicolon =
                kind_is(t, TK::EndCaseKeyword) &&
                (t.immutable.syntax.in_property_expr || t.immutable.syntax.in_production) && next_i != npos &&
                kind_is(tokens[next_i], TK::Semicolon);
            bool end_before_do_while =
                kind_is(t, TK::EndKeyword) && next_i != npos &&
                tokens[next_i].immutable.syntax.role == TokenRole::DoWhileWhile;
            if (block_keyword_in_argument) {
                // stays on the argument's line
            } else if ((kind_is(t, TK::BeginKeyword) && !followed_by_label_colon) ||
                (fork_block && !followed_by_label_colon) ||
                (is_outer_close(t.lex.kind) && !followed_by_label_colon) ||
                (is_close_block(t.lex.kind) && !followed_by_label_colon && !property_keyword &&
                 !end_before_do_while &&
                 !property_endcase_before_semicolon &&
                 !close_brace_before_decl_name &&
                 !close_brace_before_semicolon &&
                 !close_before_inline_else &&
                 !(kind_is(t, TK::CloseBrace) &&
                   (!at_statement_level(tokens, i) ||
                    (t.immutable.syntax.matching_token != npos &&
                     t.immutable.syntax.role != TokenRole::ScopeClose))))) {
                t.mutable_.wrap.must_break_after = true;
            }
            // The name after `begin :` / `end :` ends the line its keyword
            // would have ended -- whatever it lexes as (`endfunction : new`).
            if (is_code_token(t)) {
                size_t p = layout_prev(tokens, i);
                if (p != npos && tokens[p].immutable.syntax.role == TokenRole::BlockNameColon &&
                    t.immutable.syntax.paren_depth == 0)
                    t.mutable_.wrap.must_break_after = true;
            }
            if (opts_.statement.begin_newline && !block_keyword_in_argument &&
                (kind_is(t, TK::BeginKeyword) ||
                 fork_block ||
                 (kind_is(t, TK::OpenBrace) && t.immutable.syntax.role == TokenRole::ScopeOpen &&
                  !is_empty_brace_pair(tokens, i) && t.immutable.syntax.paren_depth == 0)))
                t.mutable_.wrap.must_break_before = true;
            // A `dist` list inside an inline constraint stays with it;
            // expanding the list alone tore the condition apart.
            if (kind_is(t, TK::OpenBrace) && t.immutable.syntax.bracket == BracketKind::ConstraintBrace &&
                !is_in_inline_brace_block(tokens, i)) {
                const bool empty = is_empty_brace_pair(tokens, i);
                if (opts_.statement.begin_newline && !empty)
                    t.mutable_.wrap.must_break_before = true;
                t.mutable_.wrap.must_break_after = !empty;
                if (t.immutable.syntax.matching_token != npos) {
                    size_t close = t.immutable.syntax.matching_token;
                    tokens[close].mutable_.wrap.must_break_before = !empty;
                    size_t after_close = layout_next(tokens, close + 1, tokens.size());
                    tokens[close].mutable_.wrap.must_break_after =
                        !(after_close != npos && kind_is(tokens[after_close], TK::Semicolon));
                }
            }
            if (kind_is(t, TK::OpenBrace)) {
                // A statement block's `}` already starts a line; its `{` ends
                // one, as `begin` does (`first : { a = 1; };` in randsequence).
                // Not inside parentheses: an inline constraint in a condition
                // (`if (!randomize() with { a < 5; })`) has its `;`s and `}`
                // kept on the line, so breaking only after `{` split it once.
                // One holding a `//` or own-line comment cannot stay on a line.
                auto holds_breaking_comment = [&]() {
                    const size_t close = t.immutable.syntax.matching_token;
                    if (close == npos)
                        return false;
                    for (size_t k = i + 1; k < close && k < tokens.size(); ++k)
                        if (tokens[k].lex.comment_kind == CommentLexemeKind::Line ||
                            (tokens[k].lex.comment_kind != CommentLexemeKind::None &&
                             tokens[k].immutable.comment.role == CommentRole::OwnLine))
                            return true;
                    return false;
                };
                if (is_empty_brace_pair(tokens, i)) {
                    // `constraint c {}` -- nothing to put on a line of its own.
                } else if (t.immutable.syntax.bracket == BracketKind::StructBody ||
                    (opens_statement_block(t) &&
                     (t.immutable.syntax.paren_depth == 0 || holds_breaking_comment() ||
                      t.mutable_.wrap.breaks_block)))
                    t.mutable_.wrap.must_break_after = true;
            }
            // A struct or union body's `}` starts its line, also after a
            // member with no `;` of its own (`` `FIELD(b) }``) inside
            // parentheses, where a macro does not end a statement's line.
            if (kind_is(t, TK::CloseBrace) && t.immutable.syntax.matching_token < i &&
                t.immutable.syntax.bracket == BracketKind::StructBody &&
                !is_empty_brace_pair(tokens, t.immutable.syntax.matching_token))
                t.mutable_.wrap.must_break_before = true;
            if (opts_.statement.wrap_end_else_clauses && !block_keyword_in_argument && kind_is(t, TK::ElseKeyword) && i > 0 && (kind_is(tokens[i - 1], TK::EndKeyword) || kind_is(tokens[i - 1], TK::CloseBrace))) t.mutable_.wrap.must_break_before = true;
            // else always breaks unless wrap_end_else_clauses handled it above
            if (kind_is(t, TK::ElseKeyword) && !property_keyword && !block_keyword_in_argument) {
                bool prev_is_end_or_brace = (i > 0 && (kind_is(tokens[i-1], TK::EndKeyword) || kind_is(tokens[i-1], TK::CloseBrace)));
                if (!prev_is_end_or_brace)
                    t.mutable_.wrap.must_break_before = true;
            }

            // Any statement/block terminator that is followed by a same-line
            // trailing comment should keep that comment attached and move the
            // physical line break after the comment.  The semicolon path above
            // handles ordinary statements, but EOF comments after final
            // `endmodule` / `endclass` labels need the same treatment.
            //
            // The break goes after the whole run of trailing comments, not
            // the first: `end /* p_next */ // combinational` is one line.
            if (t.mutable_.wrap.must_break_after && t.lex.comment_kind == CommentLexemeKind::None) {
                break_after_trailing_comments(tokens, i);
            }
        }

        // Lays the list `open` opens out broken, one item per line, in
        // `kind`'s layout.
        auto apply_list = [&](size_t open, WrapListKind kind, bool break_after_open,
                              bool break_before_close, bool break_first_item) {
            if (open >= tokens.size()) return;
            size_t close = tokens[open].immutable.syntax.matching_token;
            if (close == npos || close >= tokens.size()) return;
            auto items = top_level_list_items(tokens, open + 1, close);
            if (items.empty()) return;
            tokens[open].mutable_.wrap.list_kind = kind;
            tokens[open].mutable_.wrap.list_open = open;
            if (break_after_open)
                tokens[open].mutable_.wrap.must_break_after = true;
            else
                tokens[open].mutable_.wrap.must_break_after = false;
            auto leading_comma = [&](size_t comma) { return list_leading_comma(tokens, open, comma); };
            auto comma_break_token = [&](size_t comma) { return list_comma_break(tokens, kind, comma); };
            // A statement block (`cp: coverpoint a { bins t = (1 => 2), (4 => 5); }`)
            // is `;`-separated: its statements break at their own `;`, and a
            // top-level comma belongs to the statement it sits in.
            const bool statement_block = kind == WrapListKind::BraceBlock && opens_statement_block(tokens[open]);
            for (size_t n = 0; n < items.size(); ++n) {
                if (statement_block && n > 0)
                    break;
                const auto& item = items[n];
                // `a, /* x */ b` -- block comments left between the break
                // after the previous item's comma and this item lead it, on
                // its line: read again, one that starts a line with code
                // after it is still the comma's trailing comment, and one
                // left alone on its line would read as an own-line comment.
                size_t leading_block_comment = npos;
                if (n > 0 && items[n - 1].comma != npos && !leading_comma(items[n - 1].comma)) {
                    const size_t after_break = comma_break_token(items[n - 1].comma) + 1;
                    for (size_t k = item.first; k > after_break; --k) {
                        const Tok& c = tokens[k - 1];
                        if (c.lex.comment_kind != CommentLexemeKind::Block ||
                            c.immutable.comment.role != CommentRole::Trailing)
                            break;
                        leading_block_comment = k - 1;
                    }
                }
                // An item that is a broken list itself (`'{'{1,` / `2},`) keeps
                // its own layout, whichever of the two broke first.
                if (tokens[item.first].mutable_.wrap.list_open != item.first) {
                    tokens[item.first].mutable_.wrap.list_kind = kind;
                    tokens[item.first].mutable_.wrap.list_open = open;
                }
                if (leading_block_comment != npos) {
                    tokens[leading_block_comment].mutable_.wrap.list_kind = kind;
                    tokens[leading_block_comment].mutable_.wrap.list_open = open;
                    tokens[leading_block_comment].mutable_.wrap.must_break_before = true;
                    tokens[item.first].mutable_.wrap.must_break_before = false;
                } else if (n > 0 && leading_comma(layout_prev(tokens, item.first)))
                    tokens[item.first].mutable_.wrap.must_break_before = false;
                else if (break_first_item || n > 0)
                    tokens[item.first].mutable_.wrap.must_break_before = true;
                else {
                    bool preceded_by_own_line_comment = false;
                    for (size_t p = item.first; p > open + 1; --p) {
                        size_t c = p - 1;
                        if (tokens[c].lex.comment_kind != CommentLexemeKind::None &&
                            tokens[c].immutable.comment.role == CommentRole::OwnLine) {
                            preceded_by_own_line_comment = true;
                            break;
                        }
                        if (is_code_token(tokens[c]))
                            break;
                    }
                    if (!preceded_by_own_line_comment)
                        tokens[item.first].mutable_.wrap.must_break_before = false;
                }
                // A leading comma shares its line with the item after it;
                // the break between the two items is already in front of it.
                if (item.comma != npos && !statement_block && !leading_comma(item.comma)) {
                    tokens[comma_break_token(item.comma)].mutable_.wrap.must_break_after = true;
                    tokens[item.comma].mutable_.wrap.list_kind = kind;
                    tokens[item.comma].mutable_.wrap.list_open = open;
                }
            }
            tokens[close].mutable_.wrap.list_kind = kind;
            tokens[close].mutable_.wrap.list_open = open;
            if (break_before_close)
                tokens[close].mutable_.wrap.must_break_before = true;
            else
                tokens[close].mutable_.wrap.must_break_before = false;

            // `( /* a */ /* b */` -- comments that trail the opener stay on
            // its line, every one of them: one moved to the next line's start
            // would read as its own line's comment on the next run.
            size_t last_trailing = npos;
            for (size_t c = open + 1; c < close && tokens[c].lex.comment_kind != CommentLexemeKind::None &&
                                      tokens[c].immutable.comment.role == CommentRole::Trailing;
                 ++c) {
                last_trailing = c;
                if (tokens[c].lex.comment_kind == CommentLexemeKind::Line)
                    break;
            }
            if (last_trailing != npos) {
                tokens[open].mutable_.wrap.must_break_after = false;
                tokens[last_trailing].mutable_.wrap.must_break_after = true;
            }

            // A port declared without a keyword still declares: `bus_if.mp m`,
            // `pkg::cfg_t cfg`, `my_t [3:0] v` -- a name straight after a
            // name or a `]`.  Non-ANSI items are bare port expressions (`a`,
            // `a[3:0]`, `.a(b)`, `{a, b}`) and never have that shape.
            auto declares_port = [&](size_t first, size_t last) {
                // `interface g` / `interface.mp g` -- a generic interface port.
                if (is_declaration_keyword(tokens[first].lex.kind) || kind_is(tokens[first], TK::InterfaceKeyword))
                    return true;
                // A group is one step, read as its closer: `my_t [3:0] v`.
                size_t prev = npos;
                for (size_t k = first; k <= last; ++k) {
                    if (!is_code_token(tokens[k])) continue;
                    if (kind_is(tokens[k], TK::OpenParenthesis) || kind_is(tokens[k], TK::OpenBracket) ||
                        kind_is(tokens[k], TK::OpenBrace)) {
                        k = group_close_before(tokens, k, last + 1);
                        if (k == npos)
                            break;
                    }
                    if (prev != npos && is_identifier_like(tokens[k]) &&
                        (is_identifier_like(tokens[prev]) || kind_is(tokens[prev], TK::CloseBracket)))
                        return true;
                    prev = k;
                }
                return false;
            };
            bool non_ansi_ports = kind == WrapListKind::ModulePorts && !items.empty();
            for (size_t n = 0; non_ansi_ports && n < items.size(); ++n)
                if (declares_port(items[n].first, items[n].last))
                    non_ansi_ports = false;
            if (non_ansi_ports) {
                int per_line = 1;
                if (opts_.module.non_ansi_port_per_line_enabled)
                    per_line = std::max(1, opts_.module.non_ansi_port_per_line);
                else if (opts_.module.non_ansi_port_max_line_length_enabled)
                    per_line = static_cast<int>(items.size());
                int line_count = 0;
                int line_width = opts_.indent_size;
                std::vector<bool> keep_with_prev(items.size(), false);
                for (size_t n = 0; n < items.size(); ++n) {
                    int item_width = compact_width(tokens, items[n].first, items[n].last + 1, opts_);
                    bool keep = n > 0 && line_count < per_line;
                    // Both limits apply.  `line_width` holds the previous
                    // item's comma, so a kept item adds a space and itself.
                    if (keep && opts_.module.non_ansi_port_max_line_length_enabled) {
                        int projected = line_width + 1 + item_width +
                                        (items[n].comma != npos ? 1 : 0);
                        keep = projected <= opts_.module.non_ansi_port_max_line_length;
                    }
                    if (keep) {
                        keep_with_prev[n] = true;
                        tokens[items[n].first].mutable_.wrap.must_break_before = false;
                        line_width += 1 + item_width + (items[n].comma != npos ? 1 : 0);
                        ++line_count;
                    } else {
                        line_width = opts_.indent_size + item_width + (items[n].comma != npos ? 1 : 0);
                        line_count = 1;
                    }
                }
                for (size_t n = 0; n + 1 < items.size(); ++n) {
                    if (items[n].comma != npos && keep_with_prev[n + 1]) {
                            tokens[items[n].comma].mutable_.wrap.must_break_after = false;
                            for (size_t c = items[n].comma + 1; c < tokens.size(); ++c) {
                                if (tokens[c].lex.comment_kind != CommentLexemeKind::None &&
                                    tokens[c].immutable.comment.role == CommentRole::Trailing)
                                    tokens[c].mutable_.wrap.must_break_after = false;
                                if (is_code_token(tokens[c]))
                                    break;
                            }
                    }
                }
            }

            // `input wire [7:0] a, b,` and a modport's `output valid, data,`:
            // an item that is only a name continues the declaration before
            // it, so it stays on that declaration's line.  Only after a
            // declaration item -- a non-ANSI list is all bare names and keeps
            // its own layout above.
            // The list is ANSI when any item declares; the first one need not
            // start with a keyword (`bus_if.master bus, input logic clk, rst_n`).
            const bool ansi_ports = kind == WrapListKind::ModulePorts && !items.empty() && !non_ansi_ports;
            if (ansi_ports || kind == WrapListKind::ModportBody) {
                auto is_bare_name = [&](const ListItem& item) {
                    // A modport port expression `.d(data)` continues the
                    // direction before it the same way a name does.
                    if (kind == WrapListKind::ModportBody && kind_is(tokens[item.first], TK::Dot)) {
                        const size_t name = layout_next(tokens, item.first + 1, item.last + 1);
                        const size_t open = name == npos ? npos : layout_next(tokens, name + 1, item.last + 1);
                        return open != npos && kind_is(tokens[open], TK::OpenParenthesis) &&
                               tokens[open].immutable.syntax.matching_token != npos &&
                               layout_next(tokens, tokens[open].immutable.syntax.matching_token + 1,
                                         item.last + 1) == npos;
                    }
                    if (!kind_is(tokens[item.first], TK::Identifier))
                        return false;
                    size_t k = layout_next(tokens, item.first + 1, item.last + 1);
                    while (k != npos && kind_is(tokens[k], TK::OpenBracket) &&
                           tokens[k].immutable.syntax.matching_token != npos)
                        k = layout_next(tokens, tokens[k].immutable.syntax.matching_token + 1, item.last + 1);
                    return k == npos || kind_is(tokens[k], TK::Equals);
                };
                auto comma_carries_line_comment = [&](size_t comma) {
                    for (size_t c = comma + 1; c < tokens.size(); ++c) {
                        if (tokens[c].lex.comment_kind != CommentLexemeKind::None)
                            return true;
                        if (is_code_token(tokens[c]))
                            return false;
                    }
                    return false;
                };
                bool continues = false; // an earlier item on this line declared
                for (size_t n = 0; n < items.size(); ++n) {
                    const bool bare = is_bare_name(items[n]);
                    if (n > 0 && bare && continues && items[n - 1].comma != npos &&
                        !comma_carries_line_comment(items[n - 1].comma)) {
                        tokens[items[n].first].mutable_.wrap.must_break_before = false;
                        tokens[items[n - 1].comma].mutable_.wrap.must_break_after = false;
                    } else {
                        // A non-ANSI expression (`.a(x)`) declares nothing a
                        // name could continue.
                        continues = !bare && (kind == WrapListKind::ModportBody ||
                                              declares_port(items[n].first, items[n].last));
                    }
                }
            }
        };

        // A brace-less body starts its own line, so the calls below must be
        // measured from there rather than from the end of its header.
        const std::vector<size_t> bodies = brace_less_body_starts(tokens);
        apply_procedural_block_wrap(tokens, bodies);
        apply_single_statement_control_wrap(tokens, bodies);

        // With no column limit, the lists the user broke inside (the
        // breaks clang-format keeps are kept once every other break is in,
        // before break_long_lines()).
        user_broke_list_.assign(tokens.size(), false);
        std::vector<bool> kept_breaks(tokens.size(), false);
        if (!opts_.has_line_limit())
            read_input_breaks(tokens, user_broke_list_, kept_breaks);

        // Each bracketed list: one the cost search lays out
        // (classify_list()) is broken now when it must be and is a
        // candidate of the search unless it must not break; port lists,
        // modport bodies, enum and constraint bodies are always laid out by
        // their own options.
        std::vector<ListCandidate> lists;
        auto decide_list = [&](size_t open) {
            if (!kind_is(tokens[open], TK::OpenParenthesis) && !kind_is(tokens[open], TK::OpenBrace) &&
                !kind_is(tokens[open], TK::ApostropheOpenBrace))
                return;
            if (tokens[open].mutable_.macro.suppress_wrapping)
                return;
            // freeze_attribute_instances() keeps an attribute whole.
            if (tokens[open].lex.in_attribute_instance)
                return;
            const size_t close = tokens[open].immutable.syntax.matching_token;
            if (close == npos || close >= tokens.size())
                return;
            if (list_candidate(tokens, open)) {
                const ListChoice choice = classify_list(tokens, opts_, open);
                // `foo(` / `a, b);` under `never`: the user's break after the
                // opener goes too.
                if (choice == ListChoice::MustNotBreak) {
                    kept_breaks[open] = false;
                    return;
                }
                const WrapListKind kind = broken_list_kind(tokens, open);
                const bool block = list_kind_is_block(kind);
                if (choice == ListChoice::MustBreak)
                    apply_list(open, kind, block, block, block);
                lists.push_back(list_layout(tokens, open, kind, choice));
                return;
            }
            if (kind_is(tokens[open], TK::OpenBrace)) {
                const BracketKind brace = tokens[open].immutable.syntax.bracket;
                if (brace == BracketKind::EnumBody)
                    apply_list(open, WrapListKind::EnumBody, true, true, true);
                else if (brace == BracketKind::ConstraintBrace && !is_in_inline_brace_block(tokens, open))
                    apply_list(open, WrapListKind::BraceBlock, true, true, true);
                return;
            }
            const BracketKind bracket = tokens[open].immutable.syntax.bracket;
            if (bracket == BracketKind::PortList) {
                apply_list(open, WrapListKind::ModulePorts, true, true, true);
            } else if (bracket == BracketKind::ModportPorts) {
                apply_list(open, WrapListKind::ModportBody, true, true, true);
                size_t comma = layout_next(tokens, close + 1, tokens.size());
                if (comma != npos && kind_is(tokens[comma], TK::Comma))
                    tokens[comma].mutable_.wrap.must_break_after = true;
            } else if (bracket == BracketKind::InstancePorts) {
                apply_list(open, WrapListKind::InstancePorts, true, true, true);
            }
        };
        for (size_t open = 0; open < tokens.size(); ++open)
            decide_list(open);

        // Last, so no list packing above can break inside these.
        freeze_attribute_instances(tokens);
        freeze_vector_literals(tokens);

        // Final comment line-boundary normalization belongs in WrapPass, not
        // CommentPass: it writes only WrapMetadata and runs after all list
        // packing helpers that may have cleared comma/comment breaks to keep
        // short port lists on one physical line.  A `//` comment is a lexical
        // line terminator in SystemVerilog; allowing any later token to render
        // after it changes that token into comment text on the next pass.
        for (auto& t : tokens) {
            if (t.lex.comment_kind == CommentLexemeKind::None)
                continue;
            if (t.immutable.comment.role == CommentRole::OwnLine) {
                t.mutable_.wrap.must_break_before = true;
                t.mutable_.wrap.must_break_after = true;
            } else if (t.immutable.comment.role == CommentRole::Trailing &&
                       t.lex.comment_kind == CommentLexemeKind::Line) {
                t.mutable_.wrap.must_break_after = true;
            }
        }

        // A blank line BlankLinePass keeps also ends the line before it, even
        // in the middle of a statement (`y = a +` / blank / `f(b);`).  Record
        // that break here so every later pass measures the line the renderer
        // will actually start there.
        if (opts_.blank_lines_between_items > 0) {
            for (size_t i = 1; i < tokens.size(); ++i)
                if (!is_passthrough(tokens[i]) && is_blank_line_boundary(tokens, i))
                    tokens[i].mutable_.wrap.must_break_before = true;
        }

        break_case_labels(tokens, kept_breaks);

        // The user's breaks that clang-format keeps end their lines; only
        // those no other rule ended already are this rule's (kept_breaks).
        for (size_t k = 0; k < tokens.size(); ++k) {
            const size_t next = layout_next(tokens, k + 1, tokens.size());
            if (kept_breaks[k] && (tokens[k].mutable_.wrap.must_break_after ||
                                   (next != npos && tokens[next].mutable_.wrap.must_break_before)))
                kept_breaks[k] = false;
            else if (kept_breaks[k])
                tokens[k].mutable_.wrap.must_break_after = true;
        }
        break_long_lines(tokens, lists, apply_list, kept_breaks);
        mark_expression_continuations(tokens);
        assign_list_indents(tokens);
    }
private:
    // The cost search (formatter_line_breaker.hpp), once every fixed break
    // and every list that must break is in.  A statement is searched as a
    // whole: its first line, each line of a list it opens that is broken
    // already (a MustBreak list's items and `)`), and each line after it
    // that continues its expression (line_continues()) after a fixed break
    // -- a trailing `//` comment's, a kept macro break, the break before or
    // after an own-line comment, a conditional directive's lines, which it
    // steps over -- the fixed breaks as breaks every layout takes, so a line
    // after one takes the column a break there would -- the first
    // operand's, as clang-format places it.  The lists of the statement are
    // the search's to break or keep (ListCandidate): each one it breaks is
    // laid out here (apply_list), one item per line in its layout.  A
    // statement the search cannot take whole (text the formatter does not
    // lay out, a body laid out by its own rules) has each line searched on
    // its own if it runs past the limit.  Widths are as printed unaligned
    // (LineGeometry), `;` and a trailing comment included.  The breaks the
    // search picks end lines; each line it places takes the column it gave
    // (WrapMetadata::line_indent, measured from indent_anchor), and a nested
    // ternary's `?` its padding.  Statements in source order, so a later
    // one is measured with the breaks before it.  With no column limit
    // nothing breaks for length: the search places the lines of a statement
    // its fixed breaks and the user's kept breaks (read_input_breaks())
    // leave.
    template <class ApplyList>
    void break_long_lines(TokenStream& tokens, const std::vector<ListCandidate>& lists, ApplyList& apply_list,
                          std::vector<bool>& kept_breaks) const {
        if (tokens.empty())
            return;
        std::vector<int> list_of(tokens.size(), -1);
        for (size_t c = 0; c < lists.size(); ++c)
            list_of[lists[c].open] = static_cast<int>(c);
        LineGeometry geo(tokens, opts_, true, LineGeometry::Continuation::ByRule);
        const LineMeasure measure{[&](size_t i) { return token_width(tokens[i]); },
                                  [&](size_t i) { return geo.gap(i); }};
        auto line_end = [&](size_t first) {
            size_t last = first;
            while (last + 1 < tokens.size() && !wrap_starts_line(tokens, opts_, last + 1))
                ++last;
            return last;
        };
        const Search search{tokens, geo, measure, lists, list_of};
        // The statements of [begin, end) in source order; the body of a
        // broken statement block inside parentheses after the statement
        // that holds it (its lines are the body's own statements).
        std::function<void(size_t, size_t)> statements = [&](size_t begin, size_t end_of_range) {
        for (size_t first = begin; first < end_of_range;) {
            std::vector<std::pair<size_t, size_t>> lines{{first, line_end(first)}};
            std::vector<size_t> skipped;
            std::vector<size_t> directive_lines;
            // The closers of the broken lists the statement has opened, the
            // innermost last -- a broken statement block's too, whose body
            // the statement's search steps over (`bodies`): its `}` line
            // continues the statement.
            std::vector<size_t> open_lists;
            std::vector<std::pair<size_t, size_t>> bodies;
            auto note_lists = [&](size_t a, size_t z) {
                for (size_t k = a; k <= z; ++k) {
                    if (list_of[k] >= 0 && tokens[k].mutable_.wrap.list_kind != WrapListKind::None)
                        open_lists.push_back(lists[static_cast<size_t>(list_of[k])].close);
                    if (opens_broken_block(tokens, k)) {
                        const size_t close = tokens[k].immutable.syntax.matching_token;
                        open_lists.push_back(close);
                        // The comments after its `{` are on the line it ends.
                        const size_t body = line_end(k) + 1;
                        bodies.emplace_back(body, close);
                        for (size_t j = body; j < close; ++j)
                            skipped.push_back(j);
                        k = close - 1;
                    }
                }
            };
            note_lists(lines.front().first, lines.front().second);
            for (size_t k = lines.back().second + 1; k < tokens.size();) {
                if (!bodies.empty() && k < bodies.back().second && k >= bodies.back().first) {
                    k = bodies.back().second; // the body: its statements are searched after
                    continue;
                }
                const size_t end = line_end(k);
                if (is_conditional_preprocessor_directive(tokens[k])) {
                    for (size_t j = k; j <= end; ++j)
                        directive_lines.push_back(j);
                    k = end + 1;
                    continue;
                }
                while (!open_lists.empty() && open_lists.back() < k)
                    open_lists.pop_back();
                // The line continues the statement after one of the fixed
                // breaks: a trailing comment's (a `//`, or a block comment
                // the line ends after), an own-line one's, the break
                // before an own-line comment (the comment line goes where
                // the code after it does, as clang-format puts it), a macro
                // the user ended the line after (MacroLineBreak) or one a
                // row of calls broke after (ExpressionMacroEnd -- read
                // again, the same break is a MacroLineBreak, so the two take
                // one column), a directive -- or it is a line of a broken
                // list the statement opened.
                const Tok& before = tokens[k - 1];
                const bool kept = kept_breaks[k - 1] && kept_input_break_before(tokens, k);
                const bool own_line_comment = tokens[k].lex.comment_kind != CommentLexemeKind::None &&
                                              tokens[k].immutable.comment.role == CommentRole::OwnLine;
                const bool fixed = !directive_lines.empty() || own_line_comment ||
                                   before.lex.comment_kind != CommentLexemeKind::None ||
                                   before.immutable.syntax.role == TokenRole::MacroLineBreak ||
                                   before.immutable.syntax.role == TokenRole::ExpressionMacroEnd || kept;
                // A kept break is inside its statement by its kind (after an
                // operator or `=`, before `?`/`:`), whatever line it leaves:
                // one before a list's opener too.
                if (open_lists.empty() && !kept && !(fixed && line_continues(tokens, opts_, k)))
                    break;
                skipped.insert(skipped.end(), directive_lines.begin(), directive_lines.end());
                directive_lines.clear();
                lines.emplace_back(k, end);
                note_lists(k, end);
                k = end + 1;
            }
            std::vector<size_t> overflow;
            const bool searched =
                lines.size() > 1 && break_statement(tokens, search, lines, skipped, apply_list, overflow);
            // A statement the search refuses with the user's breaks in it (a
            // break where no layout of the search has one): they are joined
            // and it is searched as the next pass will read it.  Once: a
            // joined break is kept no more.  The body of a broken block
            // keeps its own.
            if (!searched && !opts_.has_line_limit()) {
                bool joined = false;
                for (size_t n = 1; n < lines.size(); ++n) {
                    const size_t end = lines[n].first - 1;
                    if (!kept_breaks[end])
                        continue;
                    tokens[end].mutable_.wrap.must_break_after = false;
                    kept_breaks[end] = false;
                    joined = true;
                }
                if (joined) {
                    geo.invalidate(first, lines.back().second);
                    continue;
                }
            }
            if (!searched && opts_.has_line_limit() && overflow.empty())
                for (const auto& [a, z] : lines)
                    break_long_line(tokens, search, a, z, apply_list, overflow);
            if (!overflow.empty()) {
                // A statement block kept on a line still past the limit
                // breaks; the statement is searched again.
                for (const size_t open : overflow)
                    break_block(tokens, open);
                geo.invalidate(first, lines.back().second);
                continue;
            }
            // Each broken block's body stands one indent in from its `}`,
            // which the search placed at the column of the line the block
            // opens on (indent_shift: the columns from where IndentPass put
            // the body; a conditional directive's line stays at column 0);
            // then its statements are searched.
            for (const auto& [a, close] : bodies) {
                const int placed = tokens[close].mutable_.wrap.line_indent;
                const int scope = tokens[close].mutable_.indent.base_indent + tokens[close].mutable_.wrap.indent_shift;
                if (placed >= 0 && placed != scope) {
                    for (size_t j = a; j < close; ++j)
                        if (!is_conditional_preprocessor_directive(tokens[j]))
                            tokens[j].mutable_.wrap.indent_shift += placed - scope;
                    geo.invalidate(a - 1, close);
                }
                statements(a, close);
            }
            first = lines.back().second + 1;
        }
        };
        statements(0, tokens.size());
    }

    // With no column limit (clang-format's ColumnLimit: 0, which keeps the
    // input's line breaks where it can break): a line break the user wrote
    // after a binary operator, after an assignment's `=`/`<=` or before a
    // ternary's `?`/`:` (keeps_input_break()) is to end its line
    // (`kept_breaks`, the token the line ends with), which the search then
    // places (break_long_lines()); one at a list's own level --
    // after its opener, at one of its commas, before its closer -- breaks
    // the list (decide_list() lays it out, one item per line, as the
    // options say; `user_broke_list`) -- except one right after a list's
    // opener, which is kept like an operator's (clang keeps `x = {` /
    // `a, b};`): the search then lays the list out broken after its opener
    // (ListLayout), or in a block layout, whose first line starts there.
    // Where clang-format cannot break, the break is joined: before a
    // hanging list's closer (TokenAnnotator::canBreakBefore: before a `)`
    // or `}` only in a block layout), after the `{` of a brace list nested
    // in another bracket (nested_brace_list(): `f({` / `a, b` / `})` is
    // `f({a, b})`).  Any other is joined, a break before a binary operator too.  So is a
    // break kept like an operator's (after an operator or a list's opener)
    // inside a list after one of its items started on the line of the comma
    // before it: the items then share a line, and a list of one item per
    // line (clang's BinPackArguments: false) may not break after that
    // (ContinuationIndenter: AvoidBinPacking and startsNextParameter() set
    // NoLineBreak, which the lists opened in it inherit) -- `foo(a, bar(` /
    // `b))` and `foo(a, b +` / `c)` are joined.  A break at the list's own
    // level still breaks it (clang would join `foo(a, b,` / `c)` into one
    // line however long; the user's rows say the list is long).
    // Where the user broke is read from the lexer's
    // LexemeFacts::ends_source_line, nothing else of the input's layout.
    void read_input_breaks(const TokenStream& tokens, std::vector<bool>& user_broke_list,
                           std::vector<bool>& kept_breaks) const {
        // The lists and broken statement blocks open at i, each with the
        // `packed` around it.  `packed`: an item of a list open here started
        // on the line of the comma before it.  The statements of a broken
        // block are lines of their own, whatever the list around it does
        // (clang formats a lambda's body as lines apart from the call's).
        struct Open { size_t index; bool packed; bool list; };
        std::vector<Open> open;
        bool packed = false;
        for (size_t i = 0; i < tokens.size(); ++i) {
            const SyntaxFacts& facts = tokens[i].immutable.syntax;
            if (!open.empty() && facts.matching_token == open.back().index) {
                packed = open.back().packed;
                open.pop_back();
            }
            if (is_code_token(tokens[i]) && facts.matching_token != npos && facts.matching_token > i) {
                const bool block = opens_broken_block(tokens, i);
                if (block || list_candidate(tokens, i))
                    open.push_back({i, packed, !block});
                packed = packed && !block;
            }
            // An item after a comma that leads it (list_leading_comma())
            // starts its line with the comma, wherever the user broke.
            if (facts.role == TokenRole::ListComma && !open.empty() && facts.enclosing_open == open.back().index &&
                open.back().list && !list_leading_comma(tokens, facts.enclosing_open, i) &&
                item_follows_on_line(tokens, i))
                packed = true;
            if (!is_code_token(tokens[i]) || !tokens[i].lex.ends_source_line ||
                tokens[i].mutable_.macro.suppress_wrapping)
                continue;
            const size_t end = input_break_end(tokens, i);
            if (end == npos)
                continue;
            const size_t next = end + 1;
            if (!input_break_counts(tokens, i, next))
                continue;
            if (list_candidate(tokens, i) && nested_brace_list(tokens, i))
                continue;
            if (keeps_input_break(tokens, i, next) || list_candidate(tokens, i)) {
                if (!packed)
                    kept_breaks[end] = true;
                continue;
            }
            const SyntaxFacts& left = tokens[i].immutable.syntax;
            const SyntaxFacts& right = tokens[next].immutable.syntax;
            size_t open = npos;
            if (left.matching_token != npos && left.matching_token > i && left.matching_token < tokens.size())
                open = i; // after the opener
            else if (right.matching_token != npos && right.matching_token < next &&
                     list_candidate(tokens, right.matching_token) &&
                     !list_kind_is_block(broken_list_kind(tokens, right.matching_token)))
                continue; // before a hanging list's closer
            else if (right.matching_token != npos && right.matching_token < next)
                open = right.matching_token; // before the closer
            else if (left.role == TokenRole::ListComma)
                open = left.enclosing_open;
            else if (right.role == TokenRole::ListComma)
                open = right.enclosing_open; // before a comma
            if (open != npos && open < user_broke_list.size())
                user_broke_list[open] = true;
        }
    }

    // The input has code after the comma `i` on its line (block comments
    // between): the next item starts on the comma's line.
    static bool item_follows_on_line(const TokenStream& tokens, size_t i) {
        size_t k = i;
        while (!tokens[k].lex.ends_source_line && k + 1 < tokens.size() &&
               tokens[k + 1].lex.comment_kind == CommentLexemeKind::Block)
            ++k;
        return !tokens[k].lex.ends_source_line && k + 1 < tokens.size() && is_code_token(tokens[k + 1]);
    }

    // The token the input's line ends with after the code token `i` (which
    // ends its source line): `i` or a block comment trailing it there; npos
    // when no code follows with only block comments between (a `//` or
    // own-line comment, a directive, text the formatter does not lay out
    // ends the line already).
    static size_t input_break_end(const TokenStream& tokens, size_t i) {
        size_t end = i;
        size_t k = i + 1;
        for (; k < tokens.size() && tokens[k].lex.comment_kind == CommentLexemeKind::Block && !is_passthrough(tokens[k]);
             ++k) {
            if (last_newline_offset(tokens[k].lex.text) != std::string_view::npos)
                return npos;
            if (tokens[k].lex.ends_source_line)
                end = k;
        }
        if (k >= tokens.size() || !is_code_token(tokens[k]))
            return npos;
        return end;
    }

    // With no column limit, the line `k` starts is a user's break
    // read_input_breaks() kept.
    bool kept_input_break_before(const TokenStream& tokens, size_t k) const {
        if (opts_.has_line_limit() || !is_code_token(tokens[k]))
            return false;
        const size_t prev = layout_prev(tokens, k);
        return prev != npos && tokens[prev].lex.ends_source_line && input_break_end(tokens, prev) == k - 1 &&
               input_break_counts(tokens, prev, k) &&
               (keeps_input_break(tokens, prev, k) || list_candidate(tokens, prev));
    }

    // What the search of one pass reads: the stream's lines as decided so
    // far, the lists (ListCandidate) and each opener's list.
    struct Search {
        TokenStream& tokens;
        LineGeometry& geo;
        const LineMeasure& measure;
        const std::vector<ListCandidate>& lists;
        const std::vector<int>& list_of;
    };

    // Whether the search can lay out [first, last] (`skipped` aside), whose
    // lines start at `line_starts`: no text the formatter does not lay out
    // (a verbatim region, a directive, a whitespace-sensitive macro), no
    // comment spanning lines, no bracket with lines inside it that its own
    // rules lay out (a port list, an enum, struct or statement body: only a
    // list the search lays out, a bracket it breaks inside, or a statement
    // block kept on its line, `if (randomize(x) with { x < f(` / `a); })`,
    // whose lines continue the statement around it as clang-format breaks
    // inside any nested scope, or a broken statement block inside
    // parentheses, whose body is skipped and searched on its own and whose
    // `}` line continues the statement), one item at each level.
    bool searchable(const Search& s, size_t first, size_t last, const std::vector<size_t>& skipped,
                    const std::vector<size_t>& line_starts) const {
        const TokenStream& tokens = s.tokens;
        // One item at each level, as clang-format searches one statement at
        // a time: `PC_X: next = a + b;` (a case item and its statement) is
        // searched, `begin a = 1; b = 2; end` kept on one line is not.  Not
        // lifted: clang never has two statements of one level on a line to
        // search, and the lines that still hold them -- a macro's arguments
        // holding statements, which the search does not break in -- would
        // not change; a statement block in parentheses holding several is
        // broken before the search (mark_broken_blocks()).
        std::vector<uint16_t> levels{tokens[first].immutable.syntax.item_level};
        for (size_t k = first; k <= last; ++k) {
            if (std::find(skipped.begin(), skipped.end(), k) != skipped.end())
                continue;
            const Tok& t = tokens[k];
            if (k > first && t.immutable.syntax.starts_item) {
                if (std::find(levels.begin(), levels.end(), t.immutable.syntax.item_level) != levels.end())
                    return false;
                levels.push_back(t.immutable.syntax.item_level);
            }
            // A whitespace-sensitive macro's arguments (MacroPass's
            // suppress_wrapping) stay: the search breaks their list only at
            // its own lines, never inside an argument (can_break_before()).
            if (is_passthrough(t) || t.lex.is_directive || t.lex.is_whitespace_sensitive ||
                (t.lex.comment_kind != CommentLexemeKind::None &&
                 last_newline_offset(t.lex.text) != std::string_view::npos))
                return false;
            const size_t match = t.immutable.syntax.matching_token;
            if (match == npos || match <= k || match > last || s.list_of[k] >= 0 ||
                line_breaker_detail::breaks_inside(t) || opens_inline_brace_block(tokens, k) ||
                opens_broken_block(tokens, k))
                continue;
            const auto inside = std::upper_bound(line_starts.begin(), line_starts.end(), k);
            if (inside != line_starts.end() && *inside <= match)
                return false;
        }
        return true;
    }

    // The lists wholly inside [first, last]: `lists` is in opener order
    // (decide_list() runs over the stream), so only those opened in the
    // range are read.
    static std::vector<ListCandidate> lists_within(const Search& s, size_t first, size_t last) {
        std::vector<ListCandidate> out;
        auto list = std::lower_bound(s.lists.begin(), s.lists.end(), first,
                                     [](const ListCandidate& l, size_t k) { return l.open < k; });
        for (; list != s.lists.end() && list->open <= last; ++list)
            if (list->close <= last)
                out.push_back(*list);
        return out;
    }

    // A statement of several lines, searched whole; false when the search
    // does not take it (its lines are then searched one by one).
    template <class ApplyList>
    bool break_statement(TokenStream& tokens, const Search& s, const std::vector<std::pair<size_t, size_t>>& lines,
                         const std::vector<size_t>& skipped, ApplyList& apply_list,
                         std::vector<size_t>& overflow) const {
        const size_t first = lines.front().first;
        const size_t last = lines.back().second;
        std::vector<size_t> starts;
        for (const auto& line : lines)
            starts.push_back(line.first);
        if (!searchable(s, first, last, skipped, starts))
            return false;
        Segment seg{first, last, s.geo.line_indent(first)};
        for (size_t n = 1; n < lines.size(); ++n)
            seg.fixed_starts.push_back(lines[n].first);
        seg.skipped = skipped;
        const BreakPlan plan = solve_segment(tokens, opts_, s.measure, seg, lists_within(s, first, last));
        if (plan.indents.empty())
            return false;
        overflowing_blocks(tokens, plan, overflow);
        if (!overflow.empty())
            return true;
        apply_plan(tokens, s, first, last, plan, apply_list);
        return true;
    }

    // The statement blocks inside parentheses kept on their line
    // (opens_kept_block()) whose line, as the plan lays it out, runs past
    // the limit -- the closers after the `}` counted, as everything up to
    // where the line ends: clang joins a lambda's body only when it fits.
    void overflowing_blocks(const TokenStream& tokens, const BreakPlan& plan, std::vector<size_t>& out) const {
        if (!opts_.has_line_limit())
            return;
        for (size_t n = 0; n < plan.placed.size(); ++n) {
            const size_t open = plan.placed[n].index;
            if (!opens_kept_block(tokens, open))
                continue;
            const size_t close = tokens[open].immutable.syntax.matching_token;
            size_t m = n;
            while (m < plan.placed.size() && plan.placed[m].index < close)
                ++m;
            while (m + 1 < plan.placed.size() && !plan.placed[m + 1].starts_line)
                ++m;
            if (m < plan.placed.size() && plan.placed[m].column_after > opts_.line_limit())
                out.push_back(open);
        }
    }

    // A case item's labels are a list like any other: when a line ends
    // between two of them -- a `//` or an own-line comment, a directive,
    // with no column limit the user's break -- each label takes a line.
    static void break_case_labels(TokenStream& tokens, const std::vector<bool>& kept_breaks) {
        std::vector<size_t> commas; // between the labels of `item`
        size_t item = npos;
        bool broken = false;
        auto finish = [&] {
            for (const size_t c : commas)
                if (broken && !list_leading_comma(tokens, item, c))
                    break_after_trailing_comments(tokens, c);
            commas.clear();
            broken = false;
        };
        for (size_t c = 0; c < tokens.size(); ++c) {
            if (!is_code_token(tokens[c]) || !line_breaker_detail::separates_case_labels(tokens, c) ||
                tokens[c].mutable_.macro.suppress_wrapping)
                continue;
            if (tokens[c].immutable.syntax.item_first != item) {
                finish();
                item = tokens[c].immutable.syntax.item_first;
            }
            commas.push_back(c);
            const size_t before = layout_prev(tokens, c);
            const size_t after = layout_next(tokens, c + 1, tokens.size());
            for (size_t k = before + 1; after != npos && k <= after; ++k)
                broken = broken || tokens[k].mutable_.wrap.must_break_before ||
                         tokens[k - 1].mutable_.wrap.must_break_after || kept_breaks[k - 1];
        }
        finish();
    }

    // The line ends after the code token `i`, past the comments that trail
    // it there: `end /* p_next */ // combinational` is one line.
    static void break_after_trailing_comments(TokenStream& tokens, size_t i) {
        size_t last = i;
        for (size_t j = i + 1; j < tokens.size(); ++j) {
            if (is_passthrough(tokens[j]))
                continue;
            if (tokens[j].lex.comment_kind == CommentLexemeKind::None ||
                tokens[j].immutable.comment.role != CommentRole::Trailing)
                break;
            tokens[last].mutable_.wrap.must_break_after = false;
            last = j;
        }
        tokens[last].mutable_.wrap.must_break_after = true;
    }

    // Lays the kept statement block `open` out broken, as
    // mark_broken_blocks() does: one statement per line, the `}` too.
    static void break_block(TokenStream& tokens, size_t open) {
        const size_t close = tokens[open].immutable.syntax.matching_token;
        tokens[open].mutable_.wrap.breaks_block = true;
        break_after_trailing_comments(tokens, open);
        tokens[close].mutable_.wrap.must_break_before = true;
        for (size_t k = open + 1; k < close; ++k)
            if (tokens[k].immutable.syntax.enclosing_open == open &&
                tokens[k].immutable.syntax.role == TokenRole::BlockItemSemicolon)
                break_after_trailing_comments(tokens, k);
    }

    // The line [first, last], if it runs past the limit.
    template <class ApplyList>
    void break_long_line(TokenStream& tokens, const Search& s, size_t first, size_t last, ApplyList& apply_list,
                         std::vector<size_t>& overflow) const {
        // Past the limit with no layout of the search: a statement block
        // kept on the line breaks (overflowing_blocks()).
        auto refused = [&] {
            if (s.geo.line_indent(first) + s.geo.width(first, last + 1) <= opts_.line_limit())
                return;
            for (size_t k = first; k <= last; ++k)
                if (opens_kept_block(tokens, k))
                    overflow.push_back(k);
        };
        if (!searchable(s, first, last, {}, {first})) {
            refused();
            return;
        }
        int width = 0;
        bool code = false;
        bool owns_body = false; // an item on the line owns a body (its own lines)
        for (size_t k = first; k <= last; ++k) {
            code = code || is_code_token(tokens[k]);
            width += (k == first ? 0 : s.geo.gap(k)) + token_width(tokens[k]);
            owns_body = owns_body || (k > first && tokens[k].immutable.syntax.starts_item &&
                                      line_breaker_detail::owns_statement_body(tokens[k]));
        }
        // A case item's line that fits is searched when its statement owns
        // a body (`A: if (c)` / `x = 1;`): the statement never is one line,
        // so it goes under its labels (the search's case statement rule).
        // Nothing else on a line that fits can change.
        const int indent = s.geo.line_indent(first);
        const bool case_item = tokens[first].immutable.syntax.item_kind == ItemKind::CaseItem;
        if (!code || (indent + width <= opts_.line_limit() && !(case_item && owns_body)))
            return;
        const BreakPlan plan =
            solve_segment(tokens, opts_, s.measure, Segment{first, last, indent}, lists_within(s, first, last));
        if (plan.placed.empty()) {
            refused();
            return;
        }
        overflowing_blocks(tokens, plan, overflow);
        if (!overflow.empty() || (plan.break_after.empty() && plan.expanded_lists.empty()))
            return;
        apply_plan(tokens, s, first, last, plan, apply_list);
    }

    // Writes the plan for [first, last]: the lists it breaks, laid out in
    // their layouts, the breaks it picks, and each line's column.
    template <class ApplyList>
    void apply_plan(TokenStream& tokens, const Search& s, size_t first, size_t last, const BreakPlan& plan,
                    ApplyList& apply_list) const {
        size_t end = last;
        const size_t item = tokens[first].immutable.syntax.item_first;
        while (item != npos && end + 1 < tokens.size() && tokens[end + 1].immutable.syntax.item_first == item)
            ++end;
        for (size_t n = 0; n < plan.expanded_lists.size(); ++n) {
            const size_t open = plan.expanded_lists[n];
            const ListCandidate& list = s.lists[static_cast<size_t>(s.list_of[open])];
            switch (plan.expanded_layouts[n]) {
            case ListLayout::OpenPacked: // only the line after the opener
                tokens[open].mutable_.wrap.must_break_after = true;
                break;
            case ListLayout::OpenEach:
                apply_list(open, list.broken_kind, true, false, true);
                break;
            default:
                apply_list(open, list.broken_kind, list.block, list.block, list.block);
                break;
            }
        }
        for (const size_t b : plan.break_after)
            tokens[b].mutable_.wrap.must_break_after = true;
        for (const auto& [k, column] : plan.indents)
            tokens[k].mutable_.wrap.line_indent = column;
        for (const auto& [k, anchor] : plan.anchors)
            tokens[k].mutable_.wrap.indent_anchor = anchor;
        for (const auto& [k, pad] : plan.pads)
            tokens[k].mutable_.wrap.pad_before = pad;
        s.geo.invalidate(first, end);
    }

    // A bracketed list the cost search lays out: a call's arguments, a
    // declaration's formals, any `#(` list (and a delay's), a concatenation
    // or pattern -- not a port list, an instance's connections, a modport's
    // ports, a gate's terminals, an enum, struct, constraint or statement
    // body, which their own options lay out -- with items.
    static bool list_candidate(const TokenStream& tokens, size_t open) {
        const Tok& o = tokens[open];
        const BracketKind bracket = o.immutable.syntax.bracket;
        const size_t close = o.immutable.syntax.matching_token;
        bool candidate = false;
        if (kind_is(o, TK::ApostropheOpenBrace))
            candidate = true;
        else if (kind_is(o, TK::OpenBrace))
            candidate = bracket != BracketKind::EnumBody &&
                        !(bracket == BracketKind::ConstraintBrace && !is_in_inline_brace_block(tokens, open)) &&
                        !opens_brace_body(o);
        else if (kind_is(o, TK::OpenParenthesis))
            candidate = is_parameter_list(bracket) || opens_delay(tokens, open) ||
                        o.immutable.topology.after_subroutine_keyword || bracket == BracketKind::SubroutineFormals ||
                        bracket == BracketKind::ArgList;
        return candidate && close != npos && !top_level_list_items(tokens, open + 1, close).empty();
    }

    // A concatenation's or pattern's brace right after another bracket's
    // opener or a comma (`f({`, `f(c, {`, `{a, {`): clang-format keeps it on
    // its first item's line (ContinuationIndenter::canBreak, "The opening
    // `{` of a braced list has to be on the same line as the first element
    // if it is nested in another braced init list or function call").
    static bool nested_brace_list(const TokenStream& tokens, size_t open) {
        if (!kind_is(tokens[open], TK::OpenBrace) && !kind_is(tokens[open], TK::ApostropheOpenBrace))
            return false;
        const size_t prev = layout_prev(tokens, open);
        return prev != npos && (kind_is(tokens[prev], TK::Comma) || kind_is(tokens[prev], TK::OpenParenthesis) ||
                                kind_is(tokens[prev], TK::OpenBrace) || kind_is(tokens[prev], TK::ApostropheOpenBrace));
    }

    // Token k sits directly inside the list `open` opens: at its depth.
    static bool at_list_depth(const TokenStream& tokens, size_t open, size_t k) {
        const SyntaxFacts& o = tokens[open].immutable.syntax;
        const SyntaxFacts& s = tokens[k].immutable.syntax;
        const bool paren = kind_is(tokens[open], TK::OpenParenthesis);
        return s.paren_depth == o.paren_depth + (paren ? 1 : 0) && s.bracket_depth == o.bracket_depth &&
               s.brace_depth == o.brace_depth + (paren ? 0 : 1);
    }

    // A `//` or own-line comment directly inside the list (at its own
    // depth), or one at any depth when `any_depth`.
    static bool comment_inside_list(const TokenStream& tokens, size_t open, bool any_depth) {
        const size_t close = tokens[open].immutable.syntax.matching_token;
        for (size_t k = open + 1; k < close; ++k) {
            const Tok& c = tokens[k];
            if (c.lex.comment_kind == CommentLexemeKind::None || is_passthrough(c))
                continue;
            if (!any_depth && !at_list_depth(tokens, open, k))
                continue;
            if (c.immutable.comment.role == CommentRole::OwnLine || c.lex.comment_kind == CommentLexemeKind::Line)
                return true;
        }
        return false;
    }

    // A comment right after the opener: nothing to hang the items from.
    static bool comment_after_open(const TokenStream& tokens, size_t open) {
        const size_t close = tokens[open].immutable.syntax.matching_token;
        return open + 1 < close && tokens[open + 1].lex.comment_kind != CommentLexemeKind::None &&
               !is_passthrough(tokens[open + 1]);
    }

    // Whether the list `open` opens (list_candidate()) must break, may, or
    // must not, by structure and the options -- never by length, which is
    // the search's.  MustBreak: a `//` or own-line comment or a conditional
    // directive at the list's depth, the user's break inside it with no
    // column limit (read_input_breaks()), a struct or union body, a
    // declaration's parameter list in the block layout or with more than one
    // parameter, an aligned instance with more than one named override.
    // MustNotBreak: a call under `break_policy = "never"`.
    ListChoice classify_list(const TokenStream& tokens, const FormatOptions& opts, size_t open) const {
        const Tok& o = tokens[open];
        const size_t close = o.immutable.syntax.matching_token;
        const bool user = open < user_broke_list_.size() && user_broke_list_[open];
        const BracketKind bracket = o.immutable.syntax.bracket;
        auto directive_at_depth = [&]() {
            for (size_t k = open + 1; k < close; ++k)
                if (is_conditional_preprocessor_directive(tokens[k]) && at_list_depth(tokens, open, k))
                    return true;
            return false;
        };
        auto holds_body = [&]() {
            for (size_t k = open + 1; k < close; ++k)
                if (tokens[k].immutable.syntax.bracket == BracketKind::StructBody)
                    return true;
            return false;
        };
        const size_t items = top_level_list_items(tokens, open + 1, close).size();
        // `'{8, // byte` / `16, // half` -- a comment that ends a line inside
        // a pattern or a concatenation breaks it there anyway, and a list
        // that breaks breaks at every element.
        if (kind_is(o, TK::ApostropheOpenBrace) || kind_is(o, TK::OpenBrace))
            return comment_inside_list(tokens, open, false) || directive_at_depth() || user ? ListChoice::MustBreak
                                                                                            : ListChoice::Free;
        if (is_parameter_list(bracket) || opens_delay(tokens, open)) {
            // A `#(` that is no parameter port list -- a specialization, an
            // instance's overrides, a parameterized type, a delay -- is a
            // list of values: it breaks when something inside ends a line
            // anyway (a `//` or own-line comment, a directive).  A parameter
            // port list takes a line per parameter.
            const bool declaration =
                find_header_keyword_before(tokens, open) != npos || bracket == BracketKind::ClassParameterPorts;
            const bool instance = bracket == BracketKind::InstanceParams;
            const bool directive = parameter_list_contains_directive(tokens, open, close);
            const bool breaks_inside = directive || user || comment_inside_list(tokens, open, true);
            if (declaration ? list_kind_is_block(broken_list_kind(tokens, open)) || items > 1 || directive ||
                                  user || holds_body()
                            : breaks_inside)
                return ListChoice::MustBreak;
            // Named overrides of an aligned instance take a line each, as
            // its ports do; a single one has nothing to align with.
            if (instance && opts.instance.align) {
                int named = 0;
                for (size_t k = open + 1; k < close; ++k)
                    named += tokens[k].immutable.topology.named_item_list == open;
                if (named > 1)
                    return ListChoice::MustBreak;
            }
            return ListChoice::Free;
        }
        if (o.immutable.topology.after_subroutine_keyword || bracket == BracketKind::SubroutineFormals) {
            // A comment or directive among the formals ends its lines, so the
            // list breaks at every formal; a struct or union body spans lines.
            bool directive = false;
            for (size_t k = open + 1; k < close && !directive; ++k)
                directive = tokens[k].lex.is_directive;
            return comment_after_open(tokens, open) || comment_inside_list(tokens, open, false) || directive ||
                           user || holds_body()
                       ? ListChoice::MustBreak
                       : ListChoice::Free;
        }
        // A call.
        if (opts.function_call.break_policy == "never")
            return ListChoice::MustNotBreak;
        // `foo( // why` / `a, b);` -- a comment right after the `(`;
        // `foo(a, // first` / `b, c);` -- one that ends a line between the
        // arguments; `fn(a,` / `` `ifdef Z `` / ... -- a directive among
        // them, laid out in a branch run of its own.
        return comment_after_open(tokens, open) || comment_inside_list(tokens, open, false) || user ||
                       directive_at_depth()
                   ? ListChoice::MustBreak
                   : ListChoice::Free;
    }

    // The layout the list `open` opens (list_candidate()) breaks in: its
    // option's, or a block when nothing is there to hang the items from (a
    // comment right after the opener, a directive at the list's edge).  A
    // concatenation or pattern hangs after its brace (clang-format's
    // AlignAfterOpenBracket: Align; the search may also break it right
    // after the brace, ListLayout).
    WrapListKind broken_list_kind(const TokenStream& tokens, size_t open) const {
        const Tok& o = tokens[open];
        const size_t close = o.immutable.syntax.matching_token;
        const BracketKind bracket = o.immutable.syntax.bracket;
        const bool after_open = comment_after_open(tokens, open);
        const bool edge = list_edge_is_directive(tokens, open, close);
        // `int b // last` / `)` -- nor can the closer end a hanging list on
        // a line a comment has ended (clang-format puts `'{` / `8, // byte`
        // / ... / `32 // word` / `}` as a block).
        const bool before_close = tokens[close - 1].lex.comment_kind != CommentLexemeKind::None &&
                                  !is_passthrough(tokens[close - 1]) &&
                                  (tokens[close - 1].lex.comment_kind == CommentLexemeKind::Line ||
                                   tokens[close - 1].immutable.comment.role == CommentRole::OwnLine);
        if (kind_is(o, TK::ApostropheOpenBrace) || kind_is(o, TK::OpenBrace))
            return after_open || edge || before_close ? WrapListKind::BraceBlock : WrapListKind::ConcatenationHanging;
        if (is_parameter_list(bracket) || opens_delay(tokens, open)) {
            const bool instance = bracket == BracketKind::InstanceParams;
            const std::string& layout = instance ? opts_.instance.parameter_layout : opts_.module.parameter_layout;
            const bool block = layout != "hanging" || after_open || edge;
            return instance ? (block ? WrapListKind::InstanceParametersBlock : WrapListKind::InstanceParametersHanging)
                            : (block ? WrapListKind::ModuleParametersBlock : WrapListKind::ModuleParametersHanging);
        }
        if (o.immutable.topology.after_subroutine_keyword || bracket == BracketKind::SubroutineFormals) {
            if (after_open || before_close || edge)
                return WrapListKind::FunctionDeclBlock;
            return opts_.function_declaration.layout == "hanging" ? WrapListKind::FunctionDeclHanging
                                                                  : WrapListKind::FunctionDeclBlock;
        }
        return opts_.function_call.layout == "hanging" && !after_open ? WrapListKind::FunctionHanging
                                                                       : WrapListKind::FunctionBlock;
    }

    // A block layout: a line after the opener, the `)` on a line of its own.
    static bool list_kind_is_block(WrapListKind kind) {
        return kind == WrapListKind::FunctionBlock || kind == WrapListKind::ModuleParametersBlock ||
               kind == WrapListKind::InstanceParametersBlock || kind == WrapListKind::FunctionDeclBlock ||
               kind == WrapListKind::BraceBlock;
    }

    // The search's view of the list `open` opens, broken in `kind`: where
    // its lines start (the line breaks apply_list() makes) and the columns
    // list_indent_rule() gives them.
    ListCandidate list_layout(const TokenStream& tokens, size_t open, WrapListKind kind, ListChoice choice) const {
        const size_t close = tokens[open].immutable.syntax.matching_token;
        ListCandidate list{open, close, kind, choice};
        list.block = list_kind_is_block(kind);
        list.item_offset = list_item_offset(kind, opts_);
        if (kind == WrapListKind::FunctionBlock) {
            list.anchor = callee_chain_start(tokens, open, [](size_t) { return size_t{0}; });
            if (list.anchor == npos)
                list.anchor = bracket_owner(tokens, open);
        }
        const auto items = top_level_list_items(tokens, open + 1, close);
        if (!list.block && !items.empty())
            list.first_item = items.front().first;
        if (list.block) {
            // `( /* a */` -- comments trailing the opener stay on its line.
            size_t start = open + 1;
            while (start < close && tokens[start].lex.comment_kind != CommentLexemeKind::None &&
                   tokens[start].immutable.comment.role == CommentRole::Trailing) {
                const bool line = tokens[start].lex.comment_kind == CommentLexemeKind::Line;
                ++start;
                if (line)
                    break;
            }
            list.line_starts.push_back(start);
        }
        for (size_t n = 1; n < items.size(); ++n) {
            const size_t comma = items[n - 1].comma;
            if (comma == npos || list_leading_comma(tokens, open, comma))
                list.line_starts.push_back(items[n].first);
            else
                list.line_starts.push_back(list_comma_break(tokens, kind, comma) + 1);
        }
        if (list.block)
            list.line_starts.push_back(close);
        return list;
    }

    //   parameter int W = 8
    // `ifdef WIDE
    //   , parameter int X = 64
    // A comma right after a conditional directive already starts a line; it
    // leads the item after it rather than ending the one before, so the two
    // share that line.
    static bool list_leading_comma(const TokenStream& tokens, size_t open, size_t comma) {
        if (comma == npos || comma >= tokens.size() || !kind_is(tokens[comma], TK::Comma))
            return false;
        for (size_t p = comma; p > open + 1; --p) {
            const Tok& t = tokens[p - 1];
            if (t.lex.is_directive)
                return true;
            // `input a // c` / `, input b` -- a `//` comment ends the line
            // the same way, and the comma after it would otherwise sit on a
            // line of its own.
            if (t.lex.comment_kind == CommentLexemeKind::Line)
                return true;
            if (is_code_token(t))
                return false;
        }
        return false;
    }

    // The line break after an item's comma goes after the comments that
    // trail the comma on its line: up to a `//` comment, one the input
    // ended its line with, or one an own-line comment follows.  An instance
    // port connection keeps its comma's first comment too, so the next
    // `.port` starts its line where aligned columns can reach it.
    static size_t list_comma_break(const TokenStream& tokens, WrapListKind kind, size_t comma) {
        size_t first = npos;
        for (size_t c = comma + 1; c < tokens.size(); ++c) {
            const Tok& t = tokens[c];
            if (t.lex.comment_kind == CommentLexemeKind::None) {
                if (is_code_token(t)) break;
                continue;
            }
            if (t.immutable.comment.role != CommentRole::Trailing)
                break;
            if (first == npos) first = c;
            if (t.lex.comment_kind == CommentLexemeKind::Line || t.immutable.comment.ends_line ||
                (c + 1 < tokens.size() && tokens[c + 1].lex.comment_kind != CommentLexemeKind::None &&
                 tokens[c + 1].immutable.comment.role == CommentRole::OwnLine))
                return c;
        }
        return first != npos && kind == WrapListKind::InstancePorts ? first : comma;
    }

    // The indent of each line of a list this pass broke, by
    // list_line_placement(), now that every break is decided; IndentPass
    // takes it.  Tokens go in source order, so a list's ListIndent is taken
    // from lines already placed.
    void assign_list_indents(TokenStream& tokens) const {
        auto line_start_of = [&](size_t idx) {
            for (size_t n = idx; n > 0; --n)
                if (tokens[n].mutable_.wrap.must_break_before || tokens[n - 1].mutable_.wrap.must_break_after ||
                    ends_verbatim_line(tokens[n - 1]))
                    return n;
            return size_t{0};
        };
        // The indent of `t` before continuation lines: the list line's this
        // pass set, else its scope's.
        auto block_indent = [&](size_t k) {
            const Tok& t = tokens[k];
            return t.mutable_.wrap.line_indent >= 0 ? t.mutable_.wrap.line_indent
                                                    : t.mutable_.indent.base_indent + t.mutable_.wrap.indent_shift;
        };
        auto line_indent = [&](size_t s) {
            return block_indent(s) + (tokens[s].mutable_.wrap.continuation ? opts_.indent_size : 0);
        };
        // The column `idx` prints at, with the blanks SpacingPass will put
        // between the tokens of its line.  An inline `/* c */` and a
        // directive occupy columns like any other token.
        auto column = [&](size_t idx) {
            const size_t s = line_start_of(idx);
            int col = line_indent(s);
            for (size_t k = s; k < idx && k < tokens.size(); ++k) {
                const Tok& tok = tokens[k];
                if (is_passthrough(tok)) {
                    const std::string_view text(tok.lex.text);
                    const size_t nl = last_newline_offset(text);
                    col = nl == std::string::npos ? col + text_columns(text) : last_line_columns(text);
                    continue;
                }
                if (k != s)
                    col += spacing_gap(tokens, k, opts_);
                // A block comment spanning lines leaves the column after its
                // last line break.
                const size_t nl = last_newline_offset(tok.lex.text);
                col = nl == std::string::npos ? col + token_width(tok) : last_line_columns(tok.lex.text);
            }
            if (idx != s && idx < tokens.size() && is_code_token(tokens[idx]))
                col += spacing_gap(tokens, idx, opts_);
            return col;
        };
        // A line the cost search placed keeps the column it measured.
        std::vector<bool> searched(tokens.size(), false);
        for (size_t k = 0; k < tokens.size(); ++k)
            searched[k] = tokens[k].mutable_.wrap.line_indent >= 0;
        ListPlacementCache cache;
        for (size_t k = 1; k < tokens.size(); ++k) {
            if (searched[k])
                continue;
            const LinePlacement p =
                list_line_placement(tokens, opts_, k, cache, line_start_of, column, line_indent, block_indent);
            if (p.indent >= 0) {
                tokens[k].mutable_.wrap.line_indent = p.indent;
                tokens[k].mutable_.wrap.indent_anchor = p.anchor;
            }
        }
    }

    // Every line the rule in line_continues() continues, once every break
    // is final.  LineGeometry measures with the same rule while the lists
    // are decided.
    // A line the cost search broke has its column already (line_indent).
    void mark_expression_continuations(TokenStream& tokens) const {
        for (size_t i = 0; i < tokens.size(); ++i)
            if (tokens[i].mutable_.wrap.line_indent < 0 && line_continues(tokens, opts_, i))
                tokens[i].mutable_.wrap.continuation = true;
    }

    // The first code token of the brace-less body the header holding `c`
    // owns (brace_less_body_starts()), or npos.
    static size_t body_of(const TokenStream& tokens, const std::vector<size_t>& bodies, size_t c) {
        const size_t header = tokens[c].immutable.syntax.item_first;
        return header == npos ? npos : bodies[header];
    }

    // A process's brace-less body starts its own line, so the controlled
    // statement is nested under the always/initial/final header.  One that
    // opens with `begin`/`fork` joined its header (`always_comb begin`).
    static void apply_procedural_block_wrap(TokenStream& tokens, const std::vector<size_t>& bodies) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].immutable.syntax.role != TokenRole::Process)
                continue;
            if (const size_t body = body_of(tokens, bodies, i); body != npos)
                tokens[body].mutable_.wrap.must_break_before = true;
        }
    }

    // The brace-less body of an `if`/`for`/`foreach`/`while`/`repeat`, an
    // `else`, a `forever` or a `do` starts its own line -- including a body
    // that is itself a control (`if (c) do ... while (d);`).  A case item's
    // and an assertion's stay on their header's line.
    static void apply_single_statement_control_wrap(TokenStream& tokens, const std::vector<size_t>& bodies) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            const Tok& t = tokens[i];
            // A control inside parentheses is text in a macro argument
            // (`` `FOO(if (a) x = 1; else x = 2;) ``); its body stays on the
            // argument's line with everything else there -- unless it sits
            // in a broken statement block (at_statement_level()).
            if (!is_code_token(t) || !at_statement_level(tokens, i) ||
                t.immutable.syntax.role == TokenRole::PropertyOperator)
                continue;
            if (!is_single_stmt_control(t) && !kind_is(t, TK::ElseKeyword) && !kind_is(t, TK::DoKeyword))
                continue;
            // In a broken block the item facts are the enclosing statement's
            // (the item parser crosses parentheses whole).
            const size_t body =
                in_broken_block(tokens, i) ? t.immutable.syntax.nested_body : body_of(tokens, bodies, i);
            if (body != npos)
                tokens[body].mutable_.wrap.must_break_before = true;
        }
    }

    // A based literal's value pieces must stay adjacent (see
    // LexemeFacts::continues_vector_literal); a line break is trivia too.
    static void freeze_vector_literals(TokenStream& tokens) {
        for (size_t i = 1; i < tokens.size(); ++i) {
            if (!tokens[i].lex.continues_vector_literal)
                continue;
            tokens[i].mutable_.wrap.must_break_before = false;
            tokens[i - 1].mutable_.wrap.must_break_after = false;
        }
    }

    // An attribute instance is an atom: `(* async_reg = "true" *)` annotates the
    // declaration that follows and is not a breakable list, however much its
    // OpenParenthesis looks like one.  Breaking it apart moves only trivia, so
    // the token-stream safety net cannot catch the damage -- and the result no
    // longer parses.  Clearing the flags here, after every rule above has run,
    // keeps the decision in one place instead of adding a guard to each.
    // A statement block inside parentheses (`assert (r.randomize() with {
    // a; b; })`) is laid out as clang-format lays out a lambda's body in a
    // call (WrapMetadata::breaks_block), decided innermost first: a block
    // holding a broken one (at any depth) breaks too, as clang does not join
    // a body whose lines do not join.  With no limit as the user wrote it --
    // broken when a line ends after its `{`, after one of its own
    // statements' `;` or before its `}`, else kept on its line; with a limit
    // broken when it holds more than one statement (clang never joins such a
    // body) or a statement of several lines (a nested block, a control whose
    // body starts its own line); one of one statement is kept here and
    // broken by break_long_lines() only if the line the search gives it
    // runs past the limit (clang joins a one-statement body only when it
    // fits there).  Broken, it is laid out as one outside parentheses: each
    // statement on a line of its own, the `}` too, at the column of the line
    // the block opens on (the search's), the body one indent in
    // (indent_shift).  A block directly inside a broken one is broken as
    // well, as outside parentheses.
    void mark_broken_blocks(TokenStream& tokens) const {
        auto statement_block = [&](size_t i) {
            const Tok& t = tokens[i];
            const size_t close = t.immutable.syntax.matching_token;
            return kind_is(t, TK::OpenBrace) && opens_statement_block(t) && t.immutable.syntax.paren_depth > 0 &&
                   close != npos && close > i + 1 && close < tokens.size();
        };
        // The statement block `i` sits in, nearest first, and whether a
        // bracket lies between.
        auto parent_block = [&](size_t i, bool& direct) {
            direct = true;
            for (size_t o = tokens[i].immutable.syntax.enclosing_open; o != npos;
                 o = tokens[o].immutable.syntax.enclosing_open) {
                if (kind_is(tokens[o], TK::OpenBrace) && opens_statement_block(tokens[o]))
                    return o;
                direct = false;
            }
            return npos;
        };
        // A block in a macro argument kept as text (kept_macro_arguments():
        // one holding statements, which the formatter keeps on its line, or
        // a whitespace-sensitive macro's), at any depth, is text of it, as
        // the argument's `begin`, `end` and `else` are.  `kept`: the opener
        // is inside such an argument, from the opener around it.
        std::vector<bool> kept(tokens.size(), false);
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (!is_code_token(tokens[i]) || !line_breaker_detail::is_open_scope(tokens[i].lex.kind))
                continue;
            const size_t o = tokens[i].immutable.syntax.enclosing_open;
            kept[i] = o != npos && (kept[o] || line_breaker_detail::kept_macro_arguments(tokens, o, i));
            tokens[i].mutable_.wrap.block_as_text = kept[i] && statement_block(i);
        }
        // Innermost first: in the order the blocks close.
        std::vector<size_t> blocks;
        for (size_t i = 0; i < tokens.size(); ++i)
            if (statement_block(i) && !tokens[i].mutable_.wrap.block_as_text)
                blocks.push_back(i);
        std::sort(blocks.begin(), blocks.end(), [&](size_t a, size_t b) {
            return tokens[a].immutable.syntax.matching_token < tokens[b].immutable.syntax.matching_token;
        });
        for (const size_t i : blocks) {
            Tok& t = tokens[i];
            const size_t close = t.immutable.syntax.matching_token;
            size_t statements = 0;
            bool header = false;
            bool user_broke = t.lex.ends_source_line;
            bool broken = t.mutable_.wrap.breaks_block; // a block inside it broke
            size_t last_code = i;
            for (size_t k = i + 1; k < close; ++k) {
                // A comment or a directive that ends its line: the body
                // cannot be one line.
                broken = broken || tokens[k].lex.is_directive ||
                         tokens[k].lex.comment_kind == CommentLexemeKind::Line ||
                         (tokens[k].lex.comment_kind != CommentLexemeKind::None &&
                          tokens[k].immutable.comment.role == CommentRole::OwnLine);
                if (!is_code_token(tokens[k]))
                    continue;
                last_code = k;
                const SyntaxFacts& f = tokens[k].immutable.syntax;
                // A block inside, decided already, says broken by itself.
                if (statement_block(k) && !tokens[k].mutable_.wrap.block_as_text)
                    last_code = f.matching_token;
                if (f.enclosing_open != i) {
                    k = last_code;
                    continue;
                }
                // A statement of several lines: a nested block, a control
                // whose brace-less body starts a line (nested_body).
                header = header || f.nested_body != npos ||
                         (kind_is(tokens[k], TK::OpenBrace) && opens_statement_block(tokens[k]));
                const bool ends_statement = f.role == TokenRole::BlockItemSemicolon ||
                                            (kind_is(tokens[k], TK::OpenBrace) && opens_statement_block(tokens[k]));
                if (ends_statement) {
                    ++statements;
                    user_broke = user_broke || tokens[k].lex.ends_source_line;
                }
                k = last_code;
            }
            user_broke = user_broke || tokens[last_code].lex.ends_source_line;
            if (!opts_.has_line_limit()) {
                broken = broken || user_broke;
            } else {
                // One statement kept on its line, unless the line the
                // search gives it runs past the limit (overflowing_blocks()).
                broken = broken || statements > 1 || header;
            }
            t.mutable_.wrap.breaks_block = broken;
            bool direct = false;
            if (const size_t parent = parent_block(i, direct); broken && parent != npos && statement_block(parent))
                tokens[parent].mutable_.wrap.breaks_block = true;
        }
        // Outermost first: a block directly inside a broken one breaks.
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (!statement_block(i))
                continue;
            bool direct = false;
            const size_t parent = parent_block(i, direct);
            if (parent != npos && direct && tokens[parent].mutable_.wrap.breaks_block)
                tokens[i].mutable_.wrap.breaks_block = true;
        }
    }

    static void freeze_attribute_instances(TokenStream& tokens) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (!tokens[i].lex.in_attribute_instance)
                continue;
            size_t end = i;
            while (end + 1 < tokens.size() && tokens[end + 1].lex.in_attribute_instance)
                ++end;

            // A break before the attribute and after it stays available; only
            // the inside of the span is frozen.
            for (size_t k = i; k <= end; ++k) {
                if (k != end)
                    tokens[k].mutable_.wrap.must_break_after = false;
                if (k != i)
                    tokens[k].mutable_.wrap.must_break_before = false;
            }
            // An attribute on a design unit has a line of its own, as do the
            // others stacked with it: `(* keep_hierarchy *)` above `module`.
            size_t n = layout_next(tokens, end + 1, tokens.size());
            while (n != npos && tokens[n].lex.in_attribute_instance)
                n = layout_next(tokens, n + 1, tokens.size());
            if (n != npos && tokens[n].immutable.syntax.role == TokenRole::DesignUnitOpen)
                tokens[end].mutable_.wrap.must_break_after = true;
            i = end;
        }
    }

    const FormatOptions& opts_;
    // With no column limit, the lists the user broke inside (by opener).
    std::vector<bool> user_broke_list_;
};

// IndentPass owns IndentMetadata and reads wrap/source facts.  The level is a
// deterministic stack over token kinds, so format(format(x)) recomputes the same
// levels from canonical output.
// An open indent scope: the token kind that opened it.  A macro scope
// (`` `uvm_object_utils_begin ``, a configured block macro) closes on any
// closer, as it always has: a macro's own closer is not a token kind.
struct IndentScope {
    TK opener;
    bool macro;
};

inline bool closer_matches(TK closer, TK opener) {
    switch (closer) {
    case TK::EndKeyword: return opener == TK::BeginKeyword;
    case TK::JoinKeyword:
    case TK::JoinAnyKeyword:
    case TK::JoinNoneKeyword: return opener == TK::ForkKeyword;
    case TK::CloseBrace: return opener == TK::OpenBrace;
    case TK::EndCaseKeyword:
        return opener == TK::CaseKeyword || opener == TK::CaseXKeyword || opener == TK::CaseZKeyword ||
               opener == TK::RandCaseKeyword;
    case TK::EndFunctionKeyword: return opener == TK::FunctionKeyword;
    case TK::EndTaskKeyword: return opener == TK::TaskKeyword;
    case TK::EndGenerateKeyword: return opener == TK::GenerateKeyword;
    case TK::EndGroupKeyword: return opener == TK::CoverGroupKeyword;
    case TK::EndPropertyKeyword: return opener == TK::PropertyKeyword;
    case TK::EndSequenceKeyword: return opener == TK::SequenceKeyword || opener == TK::RandSequenceKeyword;
    case TK::EndClockingKeyword: return opener == TK::ClockingKeyword;
    case TK::EndSpecifyKeyword: return opener == TK::SpecifyKeyword;
    case TK::EndTableKeyword: return opener == TK::TableKeyword;
    case TK::EndClassKeyword: return opener == TK::ClassKeyword;
    case TK::EndCheckerKeyword: return opener == TK::CheckerKeyword;
    case TK::EndConfigKeyword: return opener == TK::ConfigKeyword;
    case TK::EndPrimitiveKeyword: return opener == TK::PrimitiveKeyword;
    default: return false;
    }
}

// A `begin` never encloses these, so an `end` that would have to reach past
// one to find its `begin` is an extra `end`.
inline bool is_declaration_scope(TK opener) { return has_trait(opener, DeclarationScope); }

// How many of the open scopes above `floor` the closer `t` closes: its own
// opener and every scope left open inside it, or none when no open scope is
// its opener.
inline size_t scopes_closed_by(const std::vector<IndentScope>& scopes, size_t floor, const Tok& t) {
    if (scopes.size() <= floor)
        return 0;
    if (kind_is(t, TK::MacroUsage) || scopes.back().macro)
        return 1;
    const TK k = t.lex.kind;
    const bool generic = has_trait(k, GenericCloser);
    for (size_t n = scopes.size(); n > floor; --n) {
        const IndentScope& s = scopes[n - 1];
        if (closer_matches(k, s.opener))
            return scopes.size() - (n - 1);
        if (s.macro || (generic && is_declaration_scope(s.opener)))
            return 0;
    }
    return 0;
}

class IndentPass final {
public:
    explicit IndentPass(const FormatOptions& opts) : opts_(opts) {}
    // Block indentation: the level of every token from the scopes, unit
    // bodies and controlled bodies around it.  It depends on no line break,
    // so it runs before WrapPass, which measures lines with it.
    void run_blocks(TokenStream& tokens) {
        int level = 0;
        // Prototypes (`extern`/`pure virtual`/DPI `function`, `typedef class`)
        // open no scope: their role is Prototype, not ScopeOpen.

        // Every brace-less body the items give -- of `always`/`initial`/
        // `final`, `if`/`for`/`foreach`/`while`/`repeat`, `else`, `forever`,
        // `do`, a case item -- is one level deeper than its header until
        // its last item ends (one inside parentheses: nested_level).
        // Bodies nest (`for (...) if (...) return i;`),
        // so the levels are a stack: a single flag here once let the outer
        // body's level leak for the rest of the file.
        const auto body_extents = brace_less_bodies(tokens);
        std::vector<size_t> open_bodies; // body end token, innermost last

        // A design unit restores the level it started at, so a level leaked
        // inside one can never shift the next unit.
        // A nested unit (`module outer; module inner; ... endmodule`, IEEE
        // 1800 23.4) closes at its opener's column, so the opener is kept.
        struct OuterUnit { int level; size_t open_bodies; size_t opener; size_t scopes; };
        std::vector<OuterUnit> outer_units;
        // The indent scopes open now, innermost last.  A closer pops the
        // scope it names (`endfunction` pops a `begin` left open inside the
        // function too); one that names no open scope -- an extra `end` --
        // pops nothing, so it cannot dedent the rest of its unit.
        std::vector<IndentScope> scopes;

        for (size_t i = 0; i < tokens.size(); ++i) {
            auto& t = tokens[i];
            if (is_passthrough(t)) {
                // A format-off region is one token; the block keywords it
                // leaves unmatched still close and open scopes, as the
                // same keywords outside it would.
                for (const TK k : t.lex.disabled_region_scope_keywords) {
                    // A design unit, as the main loop below opens and
                    // closes one.
                    if (is_outer_open(k) || is_block_design_unit_open(k)) {
                        const bool nested = !outer_units.empty();
                        outer_units.push_back({level, open_bodies.size(), i, scopes.size()});
                        if (opts_.default_indent_level_inside_outmost_block > 0 || nested) {
                            ++level;
                        }
                        continue;
                    }
                    if (closes_design_unit(k) && !outer_units.empty()) {
                        level = outer_units.back().level;
                        open_bodies.resize(std::min(open_bodies.size(), outer_units.back().open_bodies));
                        scopes.resize(std::min(scopes.size(), outer_units.back().scopes));
                        outer_units.pop_back();
                        continue;
                    }
                    if (is_open_block(k)) {
                        ++level;
                        scopes.push_back({k, false});
                        continue;
                    }
                    Tok closer;
                    closer.lex.kind = k;
                    const size_t floor = outer_units.empty() ? 0 : outer_units.back().scopes;
                    const int popped = static_cast<int>(scopes_closed_by(scopes, floor, closer));
                    scopes.resize(scopes.size() - static_cast<size_t>(popped));
                    level = std::max(0, level - popped);
                }
                continue;
            }

            // Compute indent — close tokens first so they dedent before assignment
            bool closes = t.immutable.syntax.role == TokenRole::ScopeClose || is_outer_close(t.lex.kind) ||
                          t.lex.macro_role == MacroRole::BlockEndLike;
            if (closes) {
                // A unit's end restores the unit's level below, whatever
                // was left open inside it.
                const size_t floor = outer_units.empty() ? 0 : outer_units.back().scopes;
                const bool unit_end = closes_design_unit(t.lex.kind) && !outer_units.empty();
                const int popped = unit_end ? 1 : static_cast<int>(scopes_closed_by(scopes, floor, t));
                scopes.resize(unit_end ? std::min(scopes.size(), floor) : scopes.size() - popped);
                level = std::max(0, level - popped);
            }
            size_t closed_unit_opener = npos;
            if (closes_design_unit(t.lex.kind) && !outer_units.empty()) {
                level = outer_units.back().level;
                open_bodies.resize(std::min(open_bodies.size(), outer_units.back().open_bodies));
                closed_unit_opener = outer_units.back().opener;
                outer_units.pop_back();
            }

            if (auto it = body_extents.find(i); it != body_extents.end()) {
                ++level;
                open_bodies.push_back(it->second);
            }

            t.mutable_.indent.base_indent = (level + t.immutable.syntax.nested_level) * opts_.indent_size;
            // A header `import` indents one level from its header keyword; the
            // `#` of the header's parameter ports sits with it.
            if (const size_t hdr = t.immutable.topology.header_keyword;
                hdr != npos && kind_is(t, TK::ImportKeyword))
                t.mutable_.indent.base_indent =
                    tokens[hdr].mutable_.indent.base_indent + opts_.indent_size;
            if (const size_t hdr = t.immutable.topology.header_keyword; hdr != npos && kind_is(t, TK::Hash))
                t.mutable_.indent.base_indent = tokens[hdr].mutable_.indent.base_indent;
            // The port list's `(` -- on a line of its own after a header
            // `import` -- sits with its header, as a `#(` there does.
            if (kind_is(t, TK::OpenParenthesis) && t.immutable.syntax.bracket == BracketKind::PortList)
                if (size_t hdr = find_header_keyword_before(tokens, i); hdr != npos)
                    t.mutable_.indent.base_indent = tokens[hdr].mutable_.indent.base_indent;
            const bool design_unit = t.immutable.syntax.role == TokenRole::DesignUnitOpen;
            const bool nested_unit = design_unit && !outer_units.empty();
            // A unit a format-off region opened has no indent of its own:
            // its level is the one just restored.
            if (closes_design_unit(t.lex.kind))
                t.mutable_.indent.base_indent = closed_unit_opener == npos ? 0
                    : is_passthrough(tokens[closed_unit_opener]) ? level * opts_.indent_size
                    : tokens[closed_unit_opener].mutable_.indent.base_indent;
            else if (design_unit && !nested_unit &&
                     opts_.default_indent_level_inside_outmost_block == 0)
                t.mutable_.indent.base_indent = 0; // OuterOpen itself is at outer level
            if (is_conditional_preprocessor_directive(t))
                t.mutable_.indent.base_indent = 0;

            // Open scope after assigning indent to the opener token.
            // Suppress for function/task used as qualifiers in import/extern
            // declarations, and for class used in typedef forward declarations.
            if (design_unit)
                outer_units.push_back({level, open_bodies.size(), i, scopes.size()});
            if (!closes) {
                // default_indent_level_inside_outmost_block is about the
                // outermost unit; a nested one always indents its items.
                if (opens_scope(t) ||
                    (design_unit && (opts_.default_indent_level_inside_outmost_block > 0 || nested_unit)) ||
                    t.lex.macro_role == MacroRole::BlockBeginLike) {
                    ++level;
                    if (!design_unit)
                        scopes.push_back({t.lex.kind, kind_is(t, TK::MacroUsage)});
                }
            }

            // Several nested bodies can end on one token (`for (..) if (..) x;`).
            while (!open_bodies.empty() && open_bodies.back() <= i) {
                level = std::max(0, level - 1);
                open_bodies.pop_back();
            }
        }
    }

    // Line indentation, once WrapPass has broken the lines: continuation
    // lines, and the items and `)` of a list, which WrapPass measured.
    void run_lines(TokenStream& tokens) {
        for (auto& t : tokens) {
            if (t.mutable_.wrap.continuation)
                t.mutable_.indent.continuation_indent = opts_.indent_size;
            // WrapPass measured the lines of the lists it broke.
            if (t.mutable_.wrap.line_indent >= 0) {
                t.mutable_.indent.base_indent = t.mutable_.wrap.line_indent;
                t.mutable_.indent.anchor_token = t.mutable_.wrap.indent_anchor;
            } else {
                // A broken block's body, from its `}` (indent_shift).
                t.mutable_.indent.base_indent += t.mutable_.wrap.indent_shift;
            }
        }
    }
private: const FormatOptions& opts_;
};

// AlignPass owns AlignMetadata.  Groups consecutive lines with assignment
// operators at the same indent level and aligns them.
class AlignPass final {
public:
    explicit AlignPass(const FormatOptions& opts) : opts_(opts) {}

    // The first token of the line `k` is on, by the breaks WrapPass decided.
    static std::vector<size_t> line_starts(const TokenStream& tokens) {
        std::vector<size_t> start(tokens.size(), 0);
        for (size_t i = 1; i < tokens.size(); ++i) {
            const Tok& p = tokens[i - 1];
            start[i] = tokens[i].mutable_.wrap.must_break_before || tokens[i].mutable_.comment.force_own_line ||
                               p.mutable_.wrap.must_break_after || ends_verbatim_line(p) ||
                               p.lex.is_disabled_region_body
                           ? i : start[i - 1];
        }
        return start;
    }

    // Alignment gives way on the line starting at `line_first`: it ran past
    // column_limit with its columns, so the next run() leaves it out of
    // every group, which splits there.  Returns false if it already did.
    bool yield_line(size_t line_first) {
        if (yielded_.size() <= line_first)
            yielded_.resize(line_first + 1, false);
        if (yielded_[line_first])
            return false;
        yielded_[line_first] = true;
        return true;
    }

    void run(TokenStream& tokens) {
        for (auto& t : tokens)
            t.mutable_.align = AlignMetadata{};
        const std::vector<size_t> starts = line_starts(tokens);
        // True when `k`'s line gives way (yield_line()).
        auto yields = [&](size_t k) {
            return k < starts.size() && starts[k] < yielded_.size() && yielded_[starts[k]];
        };
        // Aligns each run of `rows` between the rows that give way, as a
        // group of its own.
        auto align_runs = [](const auto& rows, auto row_yields, auto align) {
            std::remove_cv_t<std::remove_reference_t<decltype(rows)>> run;
            for (const auto& r : rows) {
                if (row_yields(r)) {
                    if (!run.empty())
                        align(run);
                    run.clear();
                    continue;
                }
                run.push_back(r);
            }
            if (!run.empty())
                align(run);
        };
        struct Line {
            size_t first{npos};
            size_t end{npos};
            size_t assign_idx{npos};
            size_t lhs_first{npos};
            int    lhs_width{0};
            int    lhs_prefix_width{0};
            int    indent{0};
            bool   disabled{false};
            bool   yields{false};
        };

        std::vector<Line> lines;
        size_t cur_first = npos;
        size_t cur_start = 0;

        // Assignment alignment is intentionally disabled inside single-stmt
        // control blocks such as `for (...) begin ... end` because generated
        // loop bodies often contain repeated assignments where local vertical
        // alignment is noisier than useful.  Older code rediscovered this fact
        // by scanning backward from every rendered line to find a controlling
        // `begin`, which made large generated register files quadratic.
        //
        // Compute the same lexical containment once with a lightweight
        // begin/end stack.  This is approximate in the same direction as the
        // previous heuristic: it only tracks procedural `begin`/`end`, and it
        // only treats a begin as control-owned when it follows a parenthesized
        // for/foreach/while/repeat header.
        std::vector<bool> inside_control_begin(tokens.size(), false);
        std::vector<bool> begin_stack;
        int control_begin_depth = 0;
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (is_passthrough(tokens[i]))
                continue;
            inside_control_begin[i] = control_begin_depth > 0;
            if (kind_is(tokens[i], TK::BeginKeyword)) {
                bool control_owned = false;
                size_t close_paren = layout_prev(tokens, i);
                size_t open_paren = close_paren == npos ? npos : tokens[close_paren].immutable.syntax.matching_token;
                if (open_paren != npos && opens_loop_header(tokens[open_paren].immutable.syntax.role))
                    control_owned = true;
                begin_stack.push_back(control_owned);
                if (control_owned)
                    ++control_begin_depth;
            } else if (kind_is(tokens[i], TK::EndKeyword) && !begin_stack.empty()) {
                if (begin_stack.back())
                    control_begin_depth = std::max(0, control_begin_depth - 1);
                begin_stack.pop_back();
            }
        }
        auto push_line = [&](size_t end_idx) {
            Line ln;
            ln.first = cur_first;
            ln.end = end_idx;
            if (cur_first != npos)
                ln.indent = tokens[cur_first].mutable_.indent.base_indent;
            if (cur_first != npos && yields(cur_first))
                ln.yields = ln.disabled = true;
            // A declaration's columns belong to var_declaration.align, its
            // qualified forms (`const int c = 1;`, `automatic int e = 1;`,
            // `rand`, `static`, `var`, `local`, `protected`) included --
            // but not `local::x = 1;`, which assigns.  The item parser
            // says where one starts (DeclarationStart).
            const size_t decl_first = cur_first == npos ? npos : skip_attribute_instances(tokens, cur_first, end_idx);
            if (cur_first != npos &&
                ((decl_first != npos && tokens[decl_first].immutable.syntax.role == TokenRole::DeclarationStart) ||
                 is_port_direction(tokens[cur_first].lex.kind) ||
                 ((kind_is(tokens[cur_first], TK::ParameterKeyword) ||
                   kind_is(tokens[cur_first], TK::LocalParamKeyword) ||
                   kind_is(tokens[cur_first], TK::TypeKeyword)) &&
                  tokens[cur_first].immutable.syntax.paren_depth > 0)))
                ln.disabled = true;
            if (cur_first != npos && cur_first < inside_control_begin.size() &&
                inside_control_begin[cur_first])
                ln.disabled = true;
            // A line continuing an expression is part of the statement above.
            if (cur_first != npos && tokens[cur_first].mutable_.wrap.continuation)
                ln.disabled = true;
            // `import "DPI-C" c_name = function void f();` -- the `=` names
            // the C linkage; nothing is assigned.
            if (cur_first != npos && (kind_is(tokens[cur_first], TK::ImportKeyword) ||
                                      kind_is(tokens[cur_first], TK::ExportKeyword)))
                ln.disabled = true;
            // `parameter W = 8,` / `D = 4,` -- a later line of a wrapped
            // parameter or argument list is placed by the list's own layout;
            // its `=` is a default value, not a statement's assignment.
            // (A `)` closing the list carries its own depth and starts
            // whatever follows the list.)
            if (cur_first != npos && tokens[cur_first].immutable.syntax.paren_depth > 0 &&
                !kind_is(tokens[cur_first], TK::CloseParenthesis))
                ln.disabled = true;
            // `IDLE = 3'd0,` -- an enum member's `=` gives it a value.  Its
            // columns belong to `enum_declaration.align`.
            if (cur_first != npos) {
                const size_t list = tokens[cur_first].mutable_.wrap.list_open;
                if (list != npos && list < tokens.size() &&
                    tokens[list].mutable_.wrap.list_kind == WrapListKind::EnumBody)
                    ln.disabled = true;
            }
            // Find assignment op at depth 0
            size_t scan_start = (cur_first != npos ? cur_first : cur_start);
            if (scan_start < end_idx && kind_is(tokens[scan_start], TK::AssignKeyword)) {
                size_t after_assign = layout_next(tokens, scan_start + 1, end_idx);
                if (after_assign != npos) {
                    // Continuous assignments have a fixed `assign ` prefix.
                    // Align the net LHS after that prefix to the same
                    // lhs_min_width rule used by procedural assignments:
                    //
                    //   lhs_min_width = 10, spacing = both
                    //   assign d          = a;
                    //          ^^^^^^^^^^^ 10-column LHS field + one
                    //                       pre-operator space
                    ln.lhs_prefix_width = rendered_width(tokens, scan_start, after_assign) + 1;
                    scan_start = after_assign;
                }
            }
            // `4'h12: y = 5;` -- the case label is a prefix of the line, like
            // `assign `, so the assignment's LHS field starts after it.
            for (size_t k = scan_start; k < end_idx; ++k) {
                if (!is_code_token(tokens[k]))
                    continue;
                if (tokens[k].immutable.syntax.role == TokenRole::CaseItemColon) {
                    const size_t after_label = layout_next(tokens, k + 1, end_idx);
                    if (after_label != npos) {
                        ln.lhs_prefix_width = rendered_width(tokens, scan_start, after_label) + 1;
                        scan_start = after_label;
                    }
                    break;
                }
                if (kind_is(tokens[k], TK::Semicolon) || is_assignment_op(tokens[k].lex.kind))
                    break;
            }
            ln.lhs_first = scan_start;
            for (size_t k = scan_start; k < end_idx; ++k) {
                auto& tok = tokens[k];
                if (is_passthrough(tok) || tok.lex.comment_kind != CommentLexemeKind::None) continue;
                if (kind_is(tok, TK::OpenParenthesis) || kind_is(tok, TK::OpenBracket) ||
                    kind_is(tok, TK::OpenBrace)) {
                    k = group_close_before(tokens, k, end_idx);
                    if (k == npos)
                        break;
                    continue;
                }
                // A constraint's `size <= 8` compares: SpacingPass spaces it
                // as the binary operator it is, so it is no `=` column.
                if (!tok.mutable_.macro.suppress_alignment &&
                    is_assignment_op(tok.lex.kind) && tok.immutable.syntax.role != TokenRole::RelationalLessEqual) {
                    ln.assign_idx = k;
                    break;
                }
            }
            // Verbatim text before the operator (or on the line) keeps it out.
            for (size_t k = scan_start; k < (ln.assign_idx == npos ? end_idx : ln.assign_idx); ++k)
                if (is_passthrough(tokens[k]))
                    ln.disabled = true;
            // Compute LHS width
            if (ln.assign_idx != npos) {
                ln.lhs_width = rendered_width(tokens, scan_start, ln.assign_idx);
                // A comment or an escaped name keeps a blank before the
                // operator whatever assignment_operator_spacing says; the
                // blank is part of the field, as in escaped_name_gap().  Not
                // after a comment spanning lines, which the field leaves out.
                if (ln.assign_idx > scan_start && prints_inline(tokens[ln.assign_idx - 1]))
                    ln.lhs_width += tokens[ln.assign_idx].mutable_.space.spaces_before -
                                    (wants_before(opts_.spacing.assignment_operator_spacing) ? 1 : 0);
                // `l1: x = 1;` -- a labelled statement (LabelColon) keeps
                // out of the group; a statement whose target is scoped or
                // follows a timing control joins it (`p::x = 1;`, `#5 a =
                // b;`, `@e l : x = 3;`).
                for (size_t k = scan_start; k < ln.assign_idx; ++k)
                    if (tokens[k].immutable.syntax.role == TokenRole::LabelColon)
                        ln.disabled = true;
            }
            lines.push_back(ln);
            cur_first = npos;
            cur_start = end_idx;
        };

        for (size_t i = 0; i < tokens.size(); ++i) {
            auto& tok = tokens[i];
            if (is_passthrough(tok)) continue;
            // A format-off region -- its body through the `verilog_format: on`
            // line -- ends its line.  It is passthrough and carries no break,
            // which folded the statement after it into the region's line.
            if (i > 0 && (tok.mutable_.wrap.must_break_before ||
                          tokens[i - 1].mutable_.wrap.must_break_after ||
                          tokens[i - 1].lex.is_disabled_region_body)) {
                push_line(i);
            }
            if (cur_first == npos) cur_first = i;
        }
        if (cur_first != npos) push_line(tokens.size());

        if (opts_.statement.align) {
            // Group consecutive alignable lines and align
            const bool space_before = wants_before(opts_.spacing.assignment_operator_spacing);
            const int op_gap = space_before ? 1 : 0;

            size_t li = 0;
            while (li < lines.size()) {
                if (lines[li].disabled || lines[li].assign_idx == npos) { ++li; continue; }
                int base_indent = lines[li].indent;
                // Collect group of consecutive lines with same indent that have assign ops
                size_t j = li;
                while (j < lines.size() && !lines[j].disabled && lines[j].assign_idx != npos && lines[j].indent == base_indent)
                    ++j;
                if (j - li >= 2) {
                    // The column a line needs is its own prefix plus its own
                    // field.  The group takes the widest of those -- not the
                    // widest prefix plus the widest field, which belong to
                    // different lines: `assign a = 1;` beside
                    // `defparam u.P = 1;` put every `=` a whole `assign `
                    // right of the longest line.
                    auto line_extent = [&](const Line& ln) {
                        return ln.lhs_prefix_width + std::max(opts_.statement.lhs_min_width, ln.lhs_width);
                    };
                    int group_extent = 0;
                    for (size_t k = li; k < j; ++k)
                        group_extent = std::max(group_extent, line_extent(lines[k]));
                    for (size_t k = li; k < j; ++k) {
                        // Adaptive keeps each line's own prefix and field;
                        // otherwise every operator in the group shares one
                        // column, whatever case label stands in front of it.
                        const int extent = opts_.statement.align_adaptive ? line_extent(lines[k]) : group_extent;
                        const int target = opts_.tab_align
                            ? snap_to_grid(extent + op_gap, opts_.indent_size)
                            : extent + op_gap;
                        tokens[lines[k].assign_idx].mutable_.align.enabled = true;
                        tokens[lines[k].assign_idx].mutable_.align.target_column =
                            lines[k].indent + target;
                    }
                } else if (j - li == 1 && opts_.statement.lhs_min_width > 0) {
                    const int lhs_field = std::max(opts_.statement.lhs_min_width, lines[li].lhs_width);
                    int target = opts_.tab_align
                        ? snap_to_grid(lines[li].lhs_prefix_width + lhs_field + op_gap, opts_.indent_size)
                        : lines[li].lhs_prefix_width + lhs_field + op_gap;
                    tokens[lines[li].assign_idx].mutable_.align.enabled = true;
                    tokens[lines[li].assign_idx].mutable_.align.target_column =
                        lines[li].indent + target;
                }
                li = j;
            }
        }

        // The gap SpacingPass put before `=`; its column follows from it.
        auto gap_before = [&](size_t k) {
            return tokens[k].mutable_.space.spaces_before;
        };

        if (opts_.var_declaration.align) {

            std::vector<VarDeclItem> items;
            items.reserve(lines.size());
            // A line that gives way is neither a declaration of the group
            // nor a comment it continues past.
            for (const Line& ln : lines)
                items.push_back(ln.yields ? VarDeclItem{} : read_var_decl_line(tokens, ln.first, ln.end, ln.indent));

            auto rendered = [&](size_t a, size_t b) { return rendered_width(tokens, a, b); };

            for (size_t i = 0; i < items.size();) {
                if (!items[i].decl) {
                    ++i;
                    continue;
                }
                const size_t j = var_decl_group_end(tokens, items, i);
                VarDeclGroup group;
                // Section4 is the initializer after the name field, from the
                // `=` through the token before `;`.  For non-adaptive
                // alignment, semicolons line up with the longest initializer
                // in the group; a broken one carries its own `;` away:
                //
                //   a                ;
                //   b [1:0] = very_long_rhs;
                int group_trailing_width = 0;
                // `(* keep *) logic [3:0] a;` -- where the line's type
                // renders, past its attribute.  A line whose attribute
                // pushes its name past the group's shared name column lands
                // on none of the columns from there on, so it widens none
                // of them: it counts for the type column only.
                auto type_start = [&](size_t li) {
                    const VarDeclLine& vl = items[li].vl;
                    return rendered_width(tokens, items[li].start, vl.first + 1) - token_width(tokens[vl.first]);
                };
                std::vector<char> pushed(j - i, 0);
                auto collect = [&] {
                    group = VarDeclGroup{};
                    group_trailing_width = 0;
                    for (size_t li = i; li < j; ++li) {
                        if (!items[li].decl)
                            continue;
                        const VarDeclLine& vl = items[li].vl;
                        if (pushed[li - i]) {
                            group.type = std::max(
                                group.type, rendered(vl.first, vl.packed_dim != npos ? vl.packed_dim : vl.first_name));
                            continue;
                        }
                        add_var_decl_to_group(tokens, vl, group, rendered, gap_before);
                        if (vl.eq != npos && !vl.continued)
                            group_trailing_width = std::max(
                                group_trailing_width, rendered(vl.eq, vl.semi) + escaped_name_gap(tokens, vl.semi));
                    }
                };
                collect();
                bool any_pushed = false;
                {
                    const VarDeclSections all = var_decl_sections(group, opts_);
                    for (size_t li = i; li < j; ++li) {
                        if (!items[li].decl)
                            continue;
                        const int start = type_start(li);
                        if (start > 0 &&
                            var_decl_columns(tokens, items[li].vl, all, start, opts_, rendered, gap_before).name >
                                all.type + all.packed)
                            pushed[li - i] = any_pushed = true;
                    }
                }
                if (any_pushed)
                    collect();

                const VarDeclSections sec = var_decl_sections(group, opts_);
                const int section4 = var_decl_initializer_width(group_trailing_width, opts_);

                for (size_t li = i; li < j; ++li) {
                    if (!items[li].decl) continue; // comment line, no alignment tokens
                    const auto& vl = items[li].vl;
                    for (size_t k = vl.first; k < (vl.continued ? vl.end : vl.semi + 1) && k < tokens.size(); ++k) {
                        tokens[k].mutable_.align.enabled = false;
                        tokens[k].mutable_.align.target_column = -1;
                    }

                    // Where `vl.first` renders: past a leading attribute.
                    const size_t line_first = items[li].start;
                    const int start = rendered_width(tokens, line_first, vl.first + 1) - token_width(tokens[vl.first]);
                    const VarDeclColumns col =
                        var_decl_columns(tokens, vl, sec, start, opts_, rendered, gap_before);

                    if (vl.packed_dim != npos) {
                        tokens[vl.packed_dim].mutable_.align.enabled = true;
                        tokens[vl.packed_dim].mutable_.align.target_column = vl.indent + col.dim;
                    }
                    tokens[vl.first_name].mutable_.align.enabled = true;
                    tokens[vl.first_name].mutable_.align.target_column = vl.indent + col.name;
                    if (vl.eq != npos) {
                        tokens[vl.eq].mutable_.align.enabled = true;
                        tokens[vl.eq].mutable_.align.target_column = vl.indent + col.eq;
                    }

                    // Where `k` renders after the last column placed before
                    // it.  Adaptive sections keep their configured width, so
                    // a name wider than section3 + section4 overruns the
                    // preferred `;` column; the column then moves right
                    // instead of promising a spot the renderer cannot reach.
                    auto landing = [&](size_t k) {
                        for (size_t a = k; a-- > vl.first;)
                            if (tokens[a].mutable_.align.enabled)
                                return tokens[a].mutable_.align.target_column + rendered_width(tokens, a, k + 1) -
                                       token_width(tokens[k]);
                        return vl.indent + start + rendered_width(tokens, vl.first, k + 1) - token_width(tokens[k]);
                    };
                    if (!vl.continued) {
                        const int preferred_delim_col = vl.indent + sec.type + sec.packed + sec.name + section4;
                        tokens[vl.semi].mutable_.align.enabled = true;
                        tokens[vl.semi].mutable_.align.target_column = std::max(preferred_delim_col, landing(vl.semi));
                    }
                }
                i = j;
            }
        }

        if (opts_.port_declaration.align) {
            // Non-ANSI port declarations live as ordinary statements after the
            // module header, for example:
            //
            //   input logic [1:0] i_data [7:0];
            //   output packet_t [0:0] test, VSS;
            //
            // They are not list items inside the module-header parentheses, so
            // the ModulePorts list aligner below cannot own them.  Treat each
            // declaration line as a five-section record:
            //
            //   direction | type/signing | packed dim | first name | unpacked dim / separator
            //
            // The target columns are derived only from TokenKind structure and
            // formatter options.  We deliberately clear earlier declaration
            // alignment for the line because the generic var-declaration path
            // identifies the last identifier before ';' as the name, which is
            // wrong for comma-separated ports (`a, b`) and creates the compact
            // misalignment seen in memory_top.sv.
            struct NonAnsiPortDecl {
                bool valid{false};
                size_t line_index{npos};
                size_t first{npos};
                size_t semi{npos};
                size_t first_delim{npos};
                size_t first_name{npos};
                size_t type_first{npos};
                size_t packed_dim{npos};
                size_t unpacked_dim{npos};
                int indent{0};
                int direction_width{0};
                int type_width{0};
                int packed_width{0};
                int name_width{0};
            };


            auto parse_non_ansi_port_line = [&](size_t line_index) {
                NonAnsiPortDecl out;
                const auto& ln = lines[line_index];
                // A clocking block's `input v;` is a clocking signal, not a port.
                if (ln.first == npos || ln.yields || !is_port_direction(tokens[ln.first].lex.kind) ||
                    tokens[ln.first].immutable.syntax.paren_depth != 0 ||
                    tokens[ln.first].immutable.syntax.in_clocking_block)
                    return out;

                size_t eq_unused = npos;
                const size_t semi = var_decl_semicolon(tokens, ln.first + 1, ln.end, eq_unused);
                if (semi == npos)
                    return out;

                const size_t first_delim = first_comma_outside_brackets(tokens, ln.first + 1, semi);

                size_t first_name = previous_decl_name(tokens, ln.first + 1, first_delim);
                if (first_name == npos)
                    return out;

                size_t type_first = layout_next(tokens, ln.first + 1, first_name);
                size_t packed_dim = npos;
                for (size_t k = ln.first + 1; k < first_name; ++k) {
                    if (kind_is(tokens[k], TK::OpenBracket)) {
                        packed_dim = k;
                        break;
                    }
                }
                if (type_first != npos && packed_dim != npos && type_first >= packed_dim)
                    type_first = npos;
                if (type_first == first_name)
                    type_first = npos;

                size_t unpacked_dim = npos;
                for (size_t k = first_name + 1; k < first_delim; ++k) {
                    if (kind_is(tokens[k], TK::OpenBracket)) {
                        unpacked_dim = k;
                        break;
                    }
                }

                out.valid = true;
                out.line_index = line_index;
                out.first = ln.first;
                out.semi = semi;
                out.first_delim = first_delim;
                out.first_name = first_name;
                out.type_first = type_first;
                out.packed_dim = packed_dim;
                out.unpacked_dim = unpacked_dim;
                out.indent = tokens[ln.first].mutable_.indent.base_indent;
                out.direction_width = token_width(tokens[ln.first]);
                out.type_width = type_first == npos
                                     ? 0
                                     : rendered_width(tokens, type_first,
                                                       packed_dim != npos ? packed_dim : first_name);
                if (packed_dim != npos) {
                    size_t packed_close = tokens[packed_dim].immutable.syntax.matching_token;
                    if (packed_close != npos && packed_close < first_name)
                        out.packed_width = rendered_width(tokens, packed_dim, first_name);
                }
                out.name_width = token_width(tokens[first_name]);
                return out;
            };

            std::vector<NonAnsiPortDecl> port_lines(lines.size());
            for (size_t li = 0; li < lines.size(); ++li)
                port_lines[li] = parse_non_ansi_port_line(li);

            for (size_t li = 0; li < lines.size();) {
                if (!port_lines[li].valid) {
                    ++li;
                    continue;
                }

                size_t j = li;
                int indent = port_lines[li].indent;
                bool group_has_packed = false;
                int group_direction_width = 0;
                int group_type_width = 0;
                int group_packed_width = 0;
                int group_name_width = 0;
                // A name an unpacked dimension follows keeps the blank before
                // it; a name its delimiter follows does not.
                int group_name_gap_width = 0;
                while (j < lines.size() && port_lines[j].valid && port_lines[j].indent == indent) {
                    const auto& pl = port_lines[j];
                    if (pl.unpacked_dim != npos)
                        group_name_gap_width = std::max(group_name_gap_width, pl.name_width + 1);
                    group_has_packed = group_has_packed || pl.packed_dim != npos;
                    group_direction_width = std::max(group_direction_width, pl.direction_width);
                    group_type_width = std::max(group_type_width, pl.type_width);
                    group_packed_width = std::max(group_packed_width, pl.packed_width);
                    group_name_width = std::max(
                        group_name_width,
                        pl.name_width + (pl.unpacked_dim == npos ? escaped_name_gap(tokens, pl.first_delim) : 0));
                    ++j;
                }

                const int s1 = option_width(opts_.port_declaration.section1_min_width, opts_);
                const int s2 = option_width(opts_.port_declaration.section2_min_width, opts_);
                const int s3 = option_width(opts_.port_declaration.section3_min_width, opts_);
                const int s4 = option_width(opts_.port_declaration.section4_min_width, opts_);
                const int s5 = option_width(opts_.port_declaration.section5_min_width, opts_);

                const int effective_s1 = opts_.port_declaration.align_adaptive
                                             ? s1
                                             : option_width(std::max(opts_.port_declaration.section1_min_width,
                                                                     group_direction_width + 1), opts_);
                const int effective_s2 = opts_.port_declaration.align_adaptive
                                             ? s2
                                             : option_width(std::max(opts_.port_declaration.section2_min_width,
                                                                     empty_or_gap(group_type_width)), opts_);
                const int effective_s3 = opts_.port_declaration.align_adaptive
                                             ? s3
                                             : option_width(std::max(opts_.port_declaration.section3_min_width,
                                                                     empty_or_gap(group_packed_width)), opts_);
                const int effective_s4 = opts_.port_declaration.align_adaptive
                                             ? s4
                                             : option_width(std::max({opts_.port_declaration.section4_min_width,
                                                                      group_name_width, group_name_gap_width}), opts_);
                // Section5 holds the unpacked dimension.  Non-adaptive widens it
                // to the group's widest one so the separator column stays common.
                int group_unpacked_width = 0;
                for (size_t gi = li; gi < j; ++gi) {
                    const size_t open = port_lines[gi].unpacked_dim;
                    if (open == npos) continue;
                    const size_t close = tokens[open].immutable.syntax.matching_token;
                    if (close != npos)
                        group_unpacked_width = std::max(group_unpacked_width,
                                                        rendered_width(tokens, open, close + 1));
                }
                const int effective_s5 = opts_.port_declaration.align_adaptive
                                             ? s5
                                             : std::max(s5, group_unpacked_width);

                for (size_t gi = li; gi < j; ++gi) {
                    const auto& pl = port_lines[gi];
                    for (size_t k = pl.first; k <= pl.semi && k < tokens.size(); ++k) {
                        tokens[k].mutable_.align.enabled = false;
                        tokens[k].mutable_.align.target_column = -1;
                    }

                    const int base = pl.indent;
                    const int preferred_type_col = base + effective_s1;
                    const int preferred_packed_col = preferred_type_col + effective_s2;
                    // Preserve the five-section port-declaration model even
                    // for lines with omitted type or packed-dimension text.
                    // Empty sections still occupy their section width; later
                    // sections must not be renumbered leftward just because an
                    // earlier section has no token on this line or in this
                    // group.  Each boundary uses its preferred column unless
                    // actual text on this line would overlap it.
                    const int preferred_name_col = preferred_packed_col + effective_s3;
                    const int trailing_gap = 0;
                    const int preferred_unpacked_col = preferred_name_col + effective_s4 + trailing_gap;
                    const int preferred_first_sep_col = preferred_unpacked_col + effective_s5;

                    const int type_col = std::max(preferred_type_col,
                                                  base + pl.direction_width + 1);
                    if (pl.type_first != npos) {
                        tokens[pl.type_first].mutable_.align.enabled = true;
                        tokens[pl.type_first].mutable_.align.target_column = type_col;
                    }

                    int packed_col = preferred_packed_col;
                    if (pl.packed_dim != npos) {
                        // `output [7:0] q` -- with no type the dimension
                        // follows the direction itself.
                        packed_col = pl.type_first != npos
                                         ? std::max(packed_col, type_col + pl.type_width + 1)
                                         : std::max(packed_col, base + pl.direction_width + 1);
                        tokens[pl.packed_dim].mutable_.align.enabled = true;
                        tokens[pl.packed_dim].mutable_.align.target_column = packed_col;
                    }

                    int name_col = preferred_name_col;
                    if (pl.packed_dim != npos) {
                        size_t packed_close = tokens[pl.packed_dim].immutable.syntax.matching_token;
                        if (packed_close != npos && packed_close < pl.first_name)
                            name_col = std::max(name_col,
                                                packed_col + rendered_width(tokens, pl.packed_dim,
                                                                              pl.first_name) + 1);
                    } else if (pl.type_first != npos) {
                        name_col = std::max(name_col, type_col + pl.type_width + 1);
                    } else {
                        name_col = std::max(name_col, base + pl.direction_width + 1);
                    }
                    tokens[pl.first_name].mutable_.align.enabled = true;
                    tokens[pl.first_name].mutable_.align.target_column = name_col;

                    const int unpacked_col = std::max(preferred_unpacked_col,
                                                      name_col + pl.name_width + 1);
                    if (pl.unpacked_dim != npos) {
                        tokens[pl.unpacked_dim].mutable_.align.enabled = true;
                        tokens[pl.unpacked_dim].mutable_.align.target_column = unpacked_col;
                    }
                    // The separator returns to its preferred column whenever
                    // this line's text ends before it; an overflow moves only
                    // the boundaries it actually overlaps.
                    int text_end = name_col + pl.name_width;
                    if (pl.unpacked_dim != npos) {
                        const size_t close = tokens[pl.unpacked_dim].immutable.syntax.matching_token;
                        if (close != npos)
                            text_end = unpacked_col + rendered_width(tokens, pl.unpacked_dim, close + 1);
                    }
                    tokens[pl.first_delim].mutable_.align.enabled = true;
                    tokens[pl.first_delim].mutable_.align.target_column =
                        std::max(preferred_first_sep_col, text_end);

                    // Subsequent comma declarators on the same non-ANSI line
                    // are still aligned relative to the previous separator.
                    // This keeps `input logic a, b;` readable without trying
                    // to fold secondary names into the cross-line section
                    // model, which only describes the first declarator.
                    int next_name_col = tokens[pl.first_delim].mutable_.align.target_column + 2;
                    size_t delim = pl.first_delim;
                    size_t item_begin = delim + 1;
                    while (delim != pl.semi) {
                        const size_t next_delim = first_comma_outside_brackets(tokens, item_begin, pl.semi);
                        size_t name = previous_decl_name(tokens, item_begin, next_delim);
                        if (name != npos) {
                            tokens[name].mutable_.align.enabled = true;
                            tokens[name].mutable_.align.target_column = next_name_col;
                            tokens[next_delim].mutable_.align.enabled = true;
                            tokens[next_delim].mutable_.align.target_column =
                                std::max(next_name_col + effective_s4 + s5,
                                         next_name_col + rendered_width(tokens, name, next_delim));
                        }
                        delim = next_delim;
                        item_begin = delim + 1;
                        next_name_col = name != npos ? tokens[next_delim].mutable_.align.target_column + 2
                                                     : next_name_col + effective_s4 + s5 + 2;
                    }
                }

                li = j;
            }

            for (const auto& ln : lines) {
                if (ln.first == npos || ln.yields || !is_port_direction(tokens[ln.first].lex.kind) ||
                    tokens[ln.first].immutable.syntax.paren_depth == 0)
                    continue;
                // Module ports only: a hanging function or task argument list
                // (`f(input logic [7:0] a,` / `input logic [7:0] b,`) has
                // direction-led lines too, and its layout places them.
                const size_t list_delim = layout_prev(tokens, ln.first);
                if (list_delim == npos || tokens[list_delim].mutable_.wrap.list_kind != WrapListKind::ModulePorts)
                    continue;
                size_t dim = npos;
                for (size_t k = ln.first + 1; k < ln.end; ++k) {
                    if (kind_is(tokens[k], TK::Semicolon) || kind_is(tokens[k], TK::Comma) ||
                        kind_is(tokens[k], TK::OpenBrace))
                        break;
                    if (kind_is(tokens[k], TK::OpenBracket)) {
                        dim = k;
                        break;
                    }
                }
                if (dim == npos)
                    continue;
                size_t type_first = layout_next(tokens, ln.first + 1, dim);
                if (type_first == npos || type_first >= dim)
                    continue;
                int base = tokens[ln.first].mutable_.indent.base_indent;
                int type_col = base + token_width(tokens[ln.first]) + 1;
                tokens[type_first].mutable_.align.enabled = true;
                tokens[type_first].mutable_.align.target_column = type_col;
                int type_width = rendered_width(tokens, type_first, dim);
                int dim_target = type_col + type_width + 1;
                if (!opts_.port_declaration.align_adaptive)
                    dim_target = std::max(dim_target, base + opts_.port_declaration.section1_min_width +
                                                      opts_.port_declaration.section2_min_width);
                tokens[dim].mutable_.align.enabled = true;
                tokens[dim].mutable_.align.target_column = dim_target;
            }
        }

        // `input logic clk, rst_n,` -- WrapPass keeps the bare names of one
        // declaration on its row.  True when `item` sits on the row of the
        // item before it.
        auto shares_row = [&](const auto& prev, const auto& item) {
            if (prev.comma == npos || tokens[item.first].mutable_.wrap.must_break_before ||
                tokens[prev.comma].mutable_.wrap.must_break_after)
                return false;
            // A `//` comment or a directive ends the row whatever the flags say.
            for (size_t k = prev.last + 1; k < item.first; ++k)
                if (tokens[k].lex.is_directive || tokens[k].lex.comment_kind == CommentLexemeKind::Line)
                    return false;
            return true;
        };

        auto align_declaration_items = [&](WrapListKind list_kind) {
            for (size_t open = 0; open < tokens.size(); ++open) {
                if (tokens[open].mutable_.wrap.list_kind != list_kind ||
                    tokens[open].mutable_.wrap.list_open != open)
                    continue;
                size_t close = tokens[open].immutable.syntax.matching_token;
                if (close == npos) continue;
                auto items = top_level_list_items(tokens, open + 1, close);
                struct Decl {
                    size_t first;
                    size_t type_first;
                    size_t packed_dim;
                    size_t name;
                    size_t unpacked_dim;
                    size_t comma;
                    int namew;      // section4: the name, or the run `clk, rst_n` sharing its row
                    int typew;
                    int leadw;      // section1 as rendered: direction, or a whole interface type,
                                    // a leading `/* c */` included (it moves its own row only)
                    bool directed;  // false: `bus_if.master m`, `my_t x` -- no direction
                };
                // Width of the row from `first` (its first code token) through
                // `last`, a leading `/* c */` included -- rendered_width()
                // skips comments.
                auto row_width_through = [&](size_t first, size_t last) {
                    size_t row = first;
                    while (row > 0 && !tokens[row].mutable_.wrap.must_break_before &&
                           !tokens[row - 1].mutable_.wrap.must_break_after &&
                           tokens[row - 1].lex.comment_kind == CommentLexemeKind::Block)
                        --row;
                    int w = 0;
                    for (size_t k = row; k <= last; ++k) {
                        if (k != row)
                            w += tokens[k].mutable_.space.spaces_before;
                        w += token_width(tokens[k]);
                    }
                    return w;
                };
                std::vector<Decl> decls;
                for (size_t n = 0; n < items.size(); ++n) {
                    // `` `PORTS `` / `output logic bb` -- a macro row that
                    // ends an item of its own (MacroPass: the user's line
                    // break after it starts a new item) is not part of the
                    // port after it: the port's row starts on the next line.
                    auto item = items[n];
                    for (size_t k = item.last; k-- > item.first;) {
                        if (tokens[k].immutable.syntax.role != TokenRole::MacroItemEnd)
                            continue;
                        const size_t rest = layout_next(tokens, k + 1, item.last + 1);
                        if (rest == npos)
                            break;
                        // A trailing comment may sit between the macro and
                        // the line break (`` `PORTS // c ``).
                        bool breaks = false;
                        for (size_t j = k; j < rest && !breaks; ++j)
                            breaks = tokens[j].mutable_.wrap.must_break_after ||
                                     tokens[j + 1].mutable_.wrap.must_break_before;
                        if (breaks)
                            item.first = rest;
                        break;
                    }
                    // The names after the first are one field with it: the
                    // row's comma is the one that ends the last of them.
                    size_t run = n;
                    while (run + 1 < items.size() && shares_row(items[run], items[run + 1]))
                        ++run;
                    const bool has_run = run != n;
                    const size_t row_comma = items[run].comma;
                    const size_t row_last = items[run].last;
                    n = run;
                    const bool directed = is_port_direction(tokens[item.first].lex.kind);
                    // `input struct packed { logic a; } p` -- the body's
                    // lines are declarations, not ports: no section of the
                    // port lines fits them, so the port is left as written.
                    bool has_body = false;
                    for (size_t k = item.first; k <= item.last && !has_body; ++k)
                        has_body = tokens[k].immutable.syntax.bracket == BracketKind::StructBody;
                    if (has_body)
                        continue;
                    // A port that spans lines (`input logic [` / `` `ifdef W ``
                    // / ... / `:0] a,`) is left as written too, as the var
                    // aligner leaves a broken declaration: its sections are
                    // not on one row, and padding its last line to the name
                    // column measures text that is not on that line.
                    bool spans_lines = false;
                    for (size_t k = item.first + 1; k <= row_last && !spans_lines; ++k)
                        spans_lines = tokens[k].mutable_.wrap.must_break_before ||
                                      tokens[k - 1].mutable_.wrap.must_break_after;
                    if (spans_lines)
                        continue;
                    // An interface port (`intf.mp bus`, `interface.slave b`) or
                    // a typed port with no direction: its type takes section1.
                    if (!directed && !kind_is(tokens[item.first], TK::InterfaceKeyword) &&
                        !kind_is(tokens[item.first], TK::Identifier))
                        continue;
                    // `input .named({a, b})`, `output .o(y[1])` -- an explicit
                    // port has no type and no dimension.  From its `.` to its
                    // `)` it is the name field; read as a declaration, the `.`
                    // was the type and a `[` inside the expression an
                    // unpacked dimension, padded apart from what it indexes.
                    if (const size_t dot = layout_next(tokens, item.first + 1, item.last + 1);
                        directed && dot != npos && kind_is(tokens[dot], TK::Dot)) {
                        decls.push_back({item.first, npos, npos, dot, npos, row_comma,
                                         rendered_width(tokens, dot, row_last + 1), 0,
                                         row_width_through(item.first, item.first), true});
                        continue;
                    }
                    // `input int a = DEF`: the name comes before the default's `=`.
                    size_t name_end = item.last + 1;
                    for (size_t k = item.first + 1; k <= item.last; ++k) {
                        if (is_assignment_op(tokens[k].lex.kind) &&
                            tokens[k].immutable.syntax.paren_depth == tokens[item.first].immutable.syntax.paren_depth &&
                            tokens[k].immutable.syntax.bracket_depth == tokens[item.first].immutable.syntax.bracket_depth &&
                            tokens[k].immutable.syntax.brace_depth == tokens[item.first].immutable.syntax.brace_depth) {
                            name_end = k;
                            break;
                        }
                    }
                    // The last name outside any group: a group is one step
                    // back, to its opener; one opened before the item hides
                    // every name.
                    size_t name = npos;
                    for (size_t n = name_end; n > item.first + 1; --n) {
                        size_t k = n - 1;
                        if (!is_code_token(tokens[k])) continue;
                        if (kind_is(tokens[k], TK::CloseParenthesis) || kind_is(tokens[k], TK::CloseBracket) ||
                            kind_is(tokens[k], TK::CloseBrace)) {
                            const size_t open = group_open_from(tokens, k, item.first + 1);
                            if (open == npos)
                                break;
                            n = open + 1;
                            continue;
                        }
                        if (is_identifier_like(tokens[k])) {
                            name = k;
                            break;
                        }
                    }
                    if (name == npos || name <= item.first)
                        continue;
                    if (!directed) {
                        size_t unpacked_dim = npos;
                        for (size_t k = name + 1; k < std::min(item.last, name_end); ++k) {
                            if (kind_is(tokens[k], TK::OpenBracket)) {
                                unpacked_dim = k;
                                break;
                            }
                        }
                        const bool name_field_through_end = has_run || (name_end <= item.last && unpacked_dim == npos);
                        decls.push_back({item.first, npos, npos, name, has_run ? npos : unpacked_dim, row_comma,
                                         name_field_through_end ? rendered_width(tokens, name, row_last + 1)
                                                                : token_width(tokens[name]),
                                         0, row_width_through(item.first, layout_prev(tokens, name)), false});
                        continue;
                    }
                    size_t type_first = layout_next(tokens, item.first + 1, name);
                    size_t packed_dim = npos;
                    for (size_t k = item.first + 1; k < name; ++k) {
                        if (kind_is(tokens[k], TK::OpenBracket)) {
                            packed_dim = k;
                            break;
                        }
                    }
                    // `input [7:0] a` -- the dimension is no type.
                    if (type_first == packed_dim)
                        type_first = npos;
                    int tw = type_first == npos
                                 ? 0
                                 : rendered_width(tokens, type_first, packed_dim != npos ? packed_dim : name);
                    size_t unpacked_dim = npos;
                    for (size_t k = name + 1; k < std::min(item.last, name_end); ++k) {
                        if (kind_is(tokens[k], TK::OpenBracket)) {
                            unpacked_dim = k;
                            break;
                        }
                    }
                    // A default value with no unpacked dimension rides in the name field.
                    const bool name_field_through_end = has_run || (name_end <= item.last && unpacked_dim == npos);
                    decls.push_back({item.first, type_first, packed_dim, name, has_run ? npos : unpacked_dim,
                                     row_comma,
                                     name_field_through_end ? rendered_width(tokens, name, row_last + 1)
                                                            : token_width(tokens[name]),
                                     tw, row_width_through(item.first, item.first), true});
                }
                align_runs(decls, [&](const Decl& d) { return yields(d.first); }, [&](const std::vector<Decl>& decls) {
                    int base = decls.empty() ? 0 : tokens[decls.front().first].mutable_.indent.base_indent;
                    const int s1 = option_width(opts_.port_declaration.section1_min_width, opts_);
                    const int s2 = option_width(opts_.port_declaration.section2_min_width, opts_);
                    const int s3 = option_width(opts_.port_declaration.section3_min_width, opts_);
                    const int s4 = option_width(opts_.port_declaration.section4_min_width, opts_);
                    const int s5 = option_width(opts_.port_declaration.section5_min_width, opts_);
                    // The configured section widths describe fixed semantic
                    // fields.  Section5 is reserved whenever its minimum width is
                    // enabled, even on ANSI port lines that have no trailing text
                    // after the port name.
                    bool group_has_packed = false;
                    int group_direction_width = 0;
                    int group_type_width = 0;
                    int group_packed_width = 0;
                    int group_name_width = 0;
                    int group_name_gap_width = 0;   // a name an unpacked dimension follows, and its blank
                    int group_undirected_width = 0; // `intf.mp` spans sections 1-3
                    for (const auto& d : decls) {
                        group_name_width = std::max(
                            group_name_width, d.namew + (d.unpacked_dim == npos ? escaped_name_gap(tokens, d.comma) : 0));
                        if (d.unpacked_dim != npos)
                            group_name_gap_width = std::max(group_name_gap_width, d.namew + 1);
                        if (!d.directed) {
                            group_undirected_width = std::max(group_undirected_width, d.leadw);
                            continue;
                        }
                        group_direction_width = std::max(group_direction_width, token_width(tokens[d.first]));
                        group_type_width = std::max(group_type_width, d.typew);
                        if (d.packed_dim != npos) {
                            group_has_packed = true;
                            size_t packed_close = tokens[d.packed_dim].immutable.syntax.matching_token;
                            if (packed_close != npos && packed_close < d.name)
                                group_packed_width =
                                    std::max(group_packed_width,
                                             rendered_width(tokens, d.packed_dim, d.name));
                        }
                    }
                    // `align_adaptive=true` preserves the historical behavior:
                    // each later boundary may adapt to the current declaration's
                    // actual text, while still sharing the common base columns.
                    //
                    // `align_adaptive=false` is stricter.  Each configured section
                    // width is widened once for the whole group based on the
                    // longest content in that section, then every declaration uses
                    // those same section starts.  This prevents a long packed
                    // dimension on one port from shifting only that port's name
                    // column while shorter packed dimensions keep the old column.
                    const int effective_s1 =
                        opts_.port_declaration.align_adaptive
                            ? s1
                            : option_width(std::max(opts_.port_declaration.section1_min_width,
                                                    group_direction_width + 1), opts_);
                    const int effective_s2 =
                        opts_.port_declaration.align_adaptive
                            ? s2
                            // Historical ANSI alignment keeps a wider visual gap
                            // between a long type and the name when there is no
                            // packed-dimension section.  Preserve that behavior
                            // for no-packed groups, but use the ordinary single
                            // separating space when section2 is followed by an
                            // explicit packed-dimension section.
                            : option_width(std::max(opts_.port_declaration.section2_min_width,
                                                    empty_or_gap(group_type_width)), opts_);
                    const int effective_s3 =
                        opts_.port_declaration.align_adaptive
                            ? s3
                            : option_width(std::max(opts_.port_declaration.section3_min_width,
                                                    empty_or_gap(group_packed_width)), opts_);
                    // A non-adaptive group widens for an interface type the way it
                    // widens for a long direction: the type section takes the rest.
                    const int undirected_extra =
                        opts_.port_declaration.align_adaptive
                            ? 0
                            : option_width(std::max(0, group_undirected_width + 1 -
                                                           (effective_s1 + effective_s2 + effective_s3)), opts_);

                    const int preferred_type_col = base + effective_s1;
                    const int preferred_packed_col = preferred_type_col + effective_s2 + undirected_extra;
                    // The port name is section4.  It always begins after the
                    // direction, type, and packed-dimension sections.  A missing
                    // section2 or section3 token is an empty field with preserved
                    // width; it must not cause section4 to collapse into an
                    // earlier column.  Long text repairs only the boundary it
                    // would overlap; later section boundaries keep their own
                    // preferred columns whenever possible.
                    const int preferred_name_col = preferred_packed_col + effective_s3;
                    const int preferred_trailing_col = preferred_name_col +
                        (opts_.port_declaration.align_adaptive ? s4
                                                               : option_width(std::max({opts_.port_declaration.section4_min_width,
                                                                                        group_name_width, group_name_gap_width}), opts_));
                    // Section5 holds the unpacked dimension.  Non-adaptive widens it
                    // to the group's widest one so the `,` column stays common.
                    int group_unpacked_width = 0;
                    for (const auto& d : decls) {
                        if (d.unpacked_dim == npos) continue;
                        const size_t close = tokens[d.unpacked_dim].immutable.syntax.matching_token;
                        if (close != npos)
                            group_unpacked_width = std::max(group_unpacked_width,
                                                            rendered_width(tokens, d.unpacked_dim, close + 1));
                    }
                    const int effective_s5 = opts_.port_declaration.align_adaptive
                                                 ? s5
                                                 : std::max(s5, group_unpacked_width);
                    const int preferred_comma_col = preferred_trailing_col + effective_s5;

                    for (const auto& d : decls) {
                        int type_target = std::max(preferred_type_col, base + d.leadw + 1);
                        if (d.type_first != npos) {
                            tokens[d.type_first].mutable_.align.enabled = true;
                            tokens[d.type_first].mutable_.align.target_column = type_target;
                        }

                        int packed_col = preferred_packed_col;
                        if (d.packed_dim != npos) {
                            // With no type the dimension follows the direction.
                            packed_col = std::max(packed_col, d.type_first != npos
                                                                  ? type_target + d.typew + 1
                                                                  : base + d.leadw + 1);
                            tokens[d.packed_dim].mutable_.align.enabled = true;
                            tokens[d.packed_dim].mutable_.align.target_column = packed_col;
                        }

                        int decl_name_target = preferred_name_col;
                        if (d.packed_dim != npos) {
                            size_t packed_close = tokens[d.packed_dim].immutable.syntax.matching_token;
                            if (packed_close != npos && packed_close < d.name) {
                                decl_name_target = std::max(
                                    decl_name_target,
                                    packed_col + rendered_width(tokens, d.packed_dim, d.name) + 1);
                            }
                        } else if (d.type_first != npos) {
                            decl_name_target = std::max(decl_name_target, type_target + d.typew + 1);
                        } else {
                            decl_name_target = std::max(decl_name_target, base + d.leadw + 1);
                        }
                        tokens[d.name].mutable_.align.enabled = true;
                        tokens[d.name].mutable_.align.target_column = decl_name_target;

                        // Section5/trailing begins at its preferred column when
                        // possible.  A long section4 name repairs this boundary,
                        // and the comma returns to its own preferred column as
                        // soon as this line's text ends before it: an overflow
                        // moves only the boundaries it actually overlaps.
                        const int name_end = decl_name_target + d.namew;
                        const int trailing_start = std::max(preferred_trailing_col, name_end + 1);
                        int text_end = name_end;

                        if (d.unpacked_dim != npos) {
                            size_t close = tokens[d.unpacked_dim].immutable.syntax.matching_token;
                            if (close == npos)
                                continue;
                            text_end = trailing_start + rendered_width(tokens, d.unpacked_dim, close + 1);
                        }
                        const int comma_target = std::max(preferred_comma_col, text_end);

                        if (d.unpacked_dim != npos) {
                            tokens[d.unpacked_dim].mutable_.align.enabled = true;
                            tokens[d.unpacked_dim].mutable_.align.target_column = trailing_start;
                            if (d.comma != npos && s5 > 0) {
                                tokens[d.comma].mutable_.align.enabled = true;
                                tokens[d.comma].mutable_.align.target_column = comma_target;
                            }
                        } else if (d.comma != npos) {
                            if (s5 <= 0) {
                                tokens[d.comma].mutable_.align.enabled = false;
                                tokens[d.comma].mutable_.align.target_column = -1;
                                continue;
                            }
                            tokens[d.comma].mutable_.align.enabled = true;
                            tokens[d.comma].mutable_.align.target_column = comma_target;
                        }
                        // The last item has no comma; its trailing comment goes
                        // where it would sit after one, in line with the comments
                        // of the items above.
                        if (d.comma == npos && s5 > 0) {
                            const size_t last = layout_prev(tokens, close);
                            const size_t c = last == npos ? npos : last + 1;
                            if (c != npos && c < close && last >= d.name &&
                                tokens[c].lex.comment_kind != CommentLexemeKind::None &&
                                tokens[c].immutable.comment.role == CommentRole::Trailing &&
                                !tokens[c].mutable_.wrap.must_break_before) {
                                tokens[c].mutable_.align.enabled = true;
                                tokens[c].mutable_.align.target_column = comma_target + 2;
                            }
                        }
                    }
                });
            }
        };

        if (opts_.port_declaration.align)
            align_declaration_items(WrapListKind::ModulePorts);

        // Instance named-port and parameter alignment.  WrapPass owns the decision to expand
        // the list; AlignPass only assigns target columns for the connection
        // parens and optional inside padding.
        for (size_t open = 0; open < tokens.size(); ++open) {
            if (!opts_.instance.align)
                break;
            const WrapListKind list_kind = tokens[open].mutable_.wrap.list_kind;
            const bool parameters = list_kind == WrapListKind::InstanceParametersBlock ||
                                    list_kind == WrapListKind::InstanceParametersHanging;
            if (!(parameters || list_kind == WrapListKind::InstancePorts) ||
                tokens[open].mutable_.wrap.list_open != open)
                continue;
            const int min_name_width = parameters ? opts_.instance.instance_parameter_name_width
                                                  : opts_.instance.instance_port_name_width;
            const int min_paren_width = parameters ? opts_.instance.instance_parameter_between_paren_width
                                                   : opts_.instance.instance_port_between_paren_width;
            size_t close = tokens[open].immutable.syntax.matching_token;
            if (close == npos) continue;
            auto items = top_level_list_items(tokens, open + 1, close);
            struct Conn { size_t name, op, cl; int namew, sigw, shift; bool multiline; };
            std::vector<Conn> conns;
            for (const auto& item : items) {
                size_t dot = item.first;
                size_t name = layout_next(tokens, dot + 1, item.last + 1);
                size_t op = name == npos ? npos : layout_next(tokens, name + 1, item.last + 1);
                if (name == npos || op == npos || !kind_is(tokens[dot], TK::Dot) ||
                    !kind_is(tokens[op], TK::OpenParenthesis))
                    continue;
                size_t cl = tokens[op].immutable.syntax.matching_token;
                if (cl == npos || cl > item.last) continue;
                int nw = token_width(tokens[name]);
                // `, .rst_n(rst_n)` -- a comma that had to stay in front of
                // its connection (after a `//` comment or a directive) shares
                // the row, so the name field starts that much later.
                // `/* c */ .A(1)` -- a comment that leads the row shifts that
                // row's fields and no other's.
                auto starts_row = [&](size_t k) {
                    return tokens[k].mutable_.wrap.must_break_before || tokens[k - 1].mutable_.wrap.must_break_after;
                };
                size_t row = dot;
                while (row > open + 1 && !starts_row(row) &&
                       tokens[row - 1].lex.comment_kind != CommentLexemeKind::None)
                    --row;
                const size_t lead = layout_prev(tokens, dot);
                const bool after_comma = lead != npos && lead > open && kind_is(tokens[lead], TK::Comma) &&
                                         !starts_row(row);
                // `, /* a */ .P1(1)` -- with the comments after that comma,
                // measured as they render.
                // Only the last line of a comment is on the row.
                if (after_comma) {
                    int prefix = 1;
                    for (size_t k = lead + 1; k <= dot; ++k) {
                        prefix += tokens[k].mutable_.space.spaces_before;
                        if (k == dot)
                            break;
                        const size_t nl = last_newline_offset(tokens[k].lex.text);
                        prefix = nl == std::string_view::npos
                            ? prefix + token_width(tokens[k])
                            : last_line_columns(tokens[k].lex.text) -
                                  tokens[dot].mutable_.indent.base_indent;
                    }
                    nw += prefix;
                }
                int shift = 0;
                for (size_t k = row; k < dot && !after_comma; ++k) {
                    // Only the last line of a comment is on the row.
                    const size_t nl = last_newline_offset(tokens[k].lex.text);
                    shift = nl == std::string_view::npos
                        ? shift + token_width(tokens[k])
                        : last_line_columns(tokens[k].lex.text) -
                              tokens[dot].mutable_.indent.base_indent;
                    shift += tokens[k + 1].mutable_.space.spaces_before;
                }
                // Measured as it will render, from `(` to `)` less the two
                // parens: a select or a call inside the connection (`a[n]`,
                // `f(x, y)`) is narrower than a private spacing estimate
                // makes it, which padded the widest row, and the padding
                // space_inside_parens puts inside the parens is part of the
                // field, or the widest row overran the column.
                int sw = rendered_width(tokens, op, cl + 1) - 2;
                // `.a({` / `x, // hi` / `y` / `})` -- a connection WrapPass
                // has broken over lines has no width on this row to align.
                // Measured as if it were flat, it widened every other row's
                // field and padded its own `)`, which is on another line.
                bool multiline = false;
                for (size_t k = op + 1; k <= cl && !multiline; ++k)
                    multiline = !is_passthrough(tokens[k]) &&
                                (tokens[k].mutable_.wrap.must_break_before ||
                                 tokens[k - 1].mutable_.wrap.must_break_after);
                conns.push_back({name, op, cl, nw, sw, shift, multiline});
            }
            align_runs(conns, [&](const Conn& c) { return yields(c.name); }, [&](const std::vector<Conn>& conns) {
            int max_namew = 0;
            AlignField sig_field(min_paren_width, opts_.instance.align_adaptive);
            for (const auto& c : conns) {
                max_namew = std::max(max_namew, c.namew);
                if (!c.multiline)
                    sig_field.add(c.sigw);
            }
            for (const auto& c : conns) {
                int item_indent = tokens[layout_prev(tokens, c.name)].mutable_.indent.base_indent + c.shift;
                const int sig_width = sig_field.width(c.sigw);
                tokens[c.op].mutable_.align.enabled = true;
                // The field runs from `.` to `(`: the dot, the name and at
                // least one space.  Non-adaptive sizes every row by the
                // widest name so the `(` share one column.
                const int configured_port_width = option_width(min_name_width, opts_);
                const int namew = opts_.instance.align_adaptive ? c.namew : max_namew;
                tokens[c.op].mutable_.align.target_column =
                    item_indent + option_width(std::max(configured_port_width, namew + 2), opts_);
                if (c.multiline)
                    continue;
                tokens[c.cl].mutable_.align.enabled = true;
                tokens[c.cl].mutable_.align.target_column =
                    tokens[c.op].mutable_.align.target_column + option_width(1 + sig_width, opts_);
            }
            });
        }

        for (size_t open = 0; open < tokens.size(); ++open) {
            if (tokens[open].mutable_.wrap.list_open != open)
                continue;
            size_t close = tokens[open].immutable.syntax.matching_token;
            if (close == npos) continue;
            auto items = top_level_list_items(tokens, open + 1, close);
            if (items.empty()) continue;

            if (tokens[open].mutable_.wrap.list_kind == WrapListKind::EnumBody &&
                opts_.enum_declaration.align) {
                struct E { size_t first, last, eq, comma; int namew, valw; bool multiline; };
                std::vector<E> es;
                const bool adaptive = opts_.enum_declaration.align_adaptive;
                const bool has_values = std::any_of(items.begin(), items.end(), [&](const ListItem& item) {
                    return std::any_of(tokens.begin() + item.first, tokens.begin() + item.last + 1,
                                       [](const Tok& t) { return kind_is(t, TK::Equals); });
                });
                for (const auto& item : items) {
                    size_t eq = npos;
                    for (size_t k = item.first; k <= item.last; ++k)
                        if (kind_is(tokens[k], TK::Equals)) { eq = k; break; }
                    int nw = eq == npos ? rendered_width(tokens, item.first, item.last + 1)
                                         : rendered_width(tokens, item.first, eq);
                    int vw = eq == npos ? 0 : rendered_width(tokens, eq + 1, item.last + 1);
                    if (!has_values)
                        nw += escaped_name_gap(tokens, item.comma);
                    // `Name =` / `long_value,` -- an item whose value WrapPass
                    // broke over lines has no value width on its first line,
                    // and its comma is on another: measured as if flat, its
                    // value widened every row's field and padded the commas
                    // past the limit.  Its name still lines up.  (A break
                    // before the `=` -- a macro line the item starts with --
                    // is no broken value.)
                    bool multiline = false;
                    for (size_t k = eq == npos ? item.last + 1 : eq + 1; k <= item.last && !multiline; ++k)
                        multiline = !is_passthrough(tokens[k]) &&
                                    (tokens[k].mutable_.wrap.must_break_before ||
                                     tokens[k - 1].mutable_.wrap.must_break_after);
                    es.push_back({item.first, item.last, eq, item.comma, nw, vw, multiline});
                }
                int base = tokens[items.front().first].mutable_.indent.base_indent;
                // The gaps around `=` follow assignment_operator_spacing.
                auto gap_before = [&](size_t k) {
                    return tokens[k].mutable_.space.spaces_before;
                };
                int eq_gap = 1, value_gap = 1;
                for (const auto& e : es) {
                    const size_t value = e.eq == npos ? npos : layout_next(tokens, e.eq + 1, e.last + 1);
                    if (value != npos) {
                        eq_gap = gap_before(e.eq);
                        value_gap = gap_before(value);
                        break;
                    }
                }
                align_runs(es, [&](const E& e) { return yields(e.first); }, [&](const std::vector<E>& es) {
                AlignField namew(option_width(opts_.enum_declaration.enum_name_min_width, opts_), adaptive);
                AlignField valw(option_width(opts_.enum_declaration.enum_value_min_width, opts_), adaptive);
                for (const auto& e : es) {
                    namew.add(e.namew);
                    if (!e.multiline)
                        valw.add(e.valw);
                }
                for (const auto& e : es) {
                    const int local_namew = namew.width(e.namew);
                    const int local_valw = valw.width(e.valw);
                    int eq_target = base + (opts_.tab_align ? snap_to_grid(local_namew + 1, opts_.indent_size)
                                                            : local_namew + eq_gap);
                    if (e.eq != npos) {
                        tokens[e.eq].mutable_.align.enabled = true;
                        tokens[e.eq].mutable_.align.target_column = eq_target;
                    }
                    if (e.multiline)
                        continue;
                    // `= 3'd4` is 1 + value_gap + the value wide.  tab_align
                    // puts the comma just before a grid column, one indent
                    // past the value -- but never inside `= 3'd4` itself,
                    // where that rule left it at indent 2.
                    // With no value column the comma follows the name field;
                    // there is no `=` to keep a blank for.
                    const bool no_value_column = e.eq == npos && local_valw == 0;
                    const int value_span = no_value_column ? 0 : 1 + value_gap + local_valw;
                    const int comma_target =
                        no_value_column ? base + (adaptive ? local_namew : option_width(local_namew, opts_))
                        : opts_.tab_align
                            ? eq_target + std::max(snap_to_grid(std::max(1, local_valw) + opts_.indent_size,
                                                                opts_.indent_size),
                                                   snap_to_grid(value_span + 1, opts_.indent_size)) - 1
                            : eq_target + value_span;
                    if (e.comma != npos) {
                        tokens[e.comma].mutable_.align.enabled = true;
                        tokens[e.comma].mutable_.align.target_column = comma_target;
                    } else {
                        // The last item has no comma; its trailing comment
                        // goes where it would sit after one, in line with
                        // the comments of the items above.
                        const size_t c = e.last + 1;
                        if (c < close && tokens[c].lex.comment_kind != CommentLexemeKind::None &&
                            tokens[c].immutable.comment.role == CommentRole::Trailing &&
                            !tokens[c].mutable_.wrap.must_break_before) {
                            tokens[c].mutable_.align.enabled = true;
                            tokens[c].mutable_.align.target_column = comma_target + 2;
                        }
                    }
                }
                });
            }

            if (tokens[open].mutable_.wrap.list_kind == WrapListKind::ModportBody &&
                opts_.modport.align) {
                struct M { size_t dir, sig, comma; int dirw, sigw; bool column; };
                std::vector<M> ms;
                for (const auto& item : items) {
                    size_t sig = layout_next(tokens, item.first + 1, item.last + 1);
                    if (sig == npos) continue;
                    int dw = token_width(tokens[item.first]);
                    int sw = rendered_width(tokens, sig, item.last + 1);
                    // `import task send(` ... `),` -- a prototype WrapPass
                    // broke over several lines has no width to put in the
                    // signal column: its comma follows the `)` that ends it,
                    // and it must not widen the column for the other items.
                    bool multi_line = false;
                    for (size_t k = sig + 1; k <= item.last && !multi_line; ++k)
                        multi_line = tokens[k].mutable_.wrap.must_break_before ||
                                     tokens[k - 1].mutable_.wrap.must_break_after;
                    // `output addr, wdata, valid,` -- names sharing the row
                    // are no column either; their commas stay with them.
                    const size_t n = static_cast<size_t>(&item - items.data());
                    if (multi_line || (n + 1 < items.size() && shares_row(item, items[n + 1]))) {
                        ms.push_back({item.first, sig, npos, dw, 0, false});
                        continue;
                    }
                    ms.push_back({item.first, sig, item.comma, dw, sw, true});
                }
                int base = tokens[items.front().first].mutable_.indent.base_indent;
                align_runs(ms, [&](const M& m) { return yields(m.dir); }, [&](const std::vector<M>& ms) {
                int dirw = option_width(opts_.modport.direction_min_width, opts_);
                AlignField sigw(option_width(opts_.modport.signal_min_width, opts_), opts_.modport.align_adaptive);
                for (const auto& m : ms) {
                    dirw = std::max(dirw, m.dirw + 1);
                    if (m.column)
                        sigw.add(m.sigw);
                }
                dirw = option_width(dirw, opts_);
                // Only the shared column goes on the grid: an adaptive comma
                // snapped per row would stand apart from its name (`a ,`).
                sigw.widest = option_width(sigw.widest, opts_);
                for (const auto& m : ms) {
                    const int local_sigw = sigw.width(m.sigw);
                    tokens[m.sig].mutable_.align.enabled = true;
                    tokens[m.sig].mutable_.align.target_column = base + dirw;
                    if (m.comma != npos) {
                        tokens[m.comma].mutable_.align.enabled = true;
                        tokens[m.comma].mutable_.align.target_column = base + dirw + local_sigw;
                    }
                }
                });
            }
        }
        shift_column_anchored_lines(tokens, opts_.blank_lines_between_items);
    }
private:
    // WrapPass measures a hanging list's column (and a block call's name
    // column) from the spacing alone, before any padding exists:
    //
    //   y          = f(a,
    //         b);          <- measured from `y = f(`
    //
    // Walk the lines the way render_tokens() will, tracking how far each
    // token has been pushed right of where WrapPass measured it, and move
    // each line whose indent was measured from a column by the drift of that
    // column's token.  The drift carries the anchor line's own shift, so a
    // list nested in a shifted list moves with it.  Alignment targets on a
    // shifted line move with the line, keeping their padding.
    static void shift_column_anchored_lines(TokenStream& tokens, int blank_lines_between_items) {
        std::vector<int> drift(tokens.size(), 0);
        int col = 0;     // column as rendered
        int natural = 0; // column as WrapPass measured it
        int line_shift = 0;
        bool at_line_start = true;
        for (size_t i = 0; i < tokens.size(); ++i) {
            Tok& tok = tokens[i];
            // BlankLinePass runs later; a blank line it will emit breaks the line too.
            if (i > 0 && (tok.mutable_.wrap.must_break_before || tok.mutable_.comment.force_own_line ||
                          (blank_lines_between_items > 0 && is_blank_line_boundary(tokens, i))))
                at_line_start = true;
            if (is_passthrough(tok)) {
                // Emitted verbatim with no indent, as render_tokens() does.
                if (at_line_start) {
                    col = natural = 0;
                    line_shift = 0;
                }
                drift[i] = col - natural;
                std::string_view text(tok.lex.text);
                const size_t nl = last_newline_offset(text);
                if (nl == std::string_view::npos) {
                    col += text_columns(text);
                    natural += text_columns(text);
                    at_line_start = false;
                } else {
                    col = natural = last_line_columns(text);
                    line_shift = 0;
                    at_line_start = col == 0;
                }
                if (tok.mutable_.wrap.must_break_after) at_line_start = true;
                continue;
            }
            if (at_line_start) {
                const int indent = tok.mutable_.indent.base_indent + tok.mutable_.indent.continuation_indent;
                const size_t anchor = tok.mutable_.indent.anchor_token;
                line_shift = (anchor != npos && anchor < i) ? drift[anchor] : 0;
                tok.mutable_.align.indent_shift = line_shift;
                natural = std::max(0, indent);
                col = std::max(0, indent + line_shift);
                at_line_start = false;
            } else {
                const int spaces = tok.mutable_.space.spaces_before;
                natural += spaces;
                int gap = spaces;
                if (tok.mutable_.align.enabled && tok.mutable_.align.target_column >= 0) {
                    tok.mutable_.align.target_column += line_shift;
                    if (col < tok.mutable_.align.target_column)
                        gap = std::max(gap, tok.mutable_.align.target_column - col);
                }
                col += gap;
            }
            drift[i] = col - natural;
            // A block comment spanning lines ends on a line no padding reached.
            if (const size_t nl = last_newline_offset(tok.lex.text); nl != std::string::npos) {
                col = natural = last_line_columns(tok.lex.text);
                line_shift = 0;
            } else {
                col += token_width(tok);
                natural += token_width(tok);
            }
            if (tok.mutable_.wrap.must_break_after) at_line_start = true;
        }
    }
    const FormatOptions& opts_;
    std::vector<bool> yielded_; // by a line's first token: the line gives way (yield_line())
};

// CommentPass owns CommentMetadata and reads stable syntax comment roles.
class CommentPass final {
public:
    void run(TokenStream& tokens) {
        for (auto& t : tokens) {
            if (t.lex.comment_kind == CommentLexemeKind::None)
                continue;
            if (t.immutable.comment.role == CommentRole::OwnLine)
                t.mutable_.comment.force_own_line = true;
        }
    }
};

// The spaces SpacingPass puts before token `i` on a line it shares with
// `i - 1`.  It reads only lexer and SyntaxPass facts (and the list kinds
// WrapPass has set), so WrapPass measures a line with it before SpacingPass
// runs and its estimate is the printed width.
inline int spacing_gap(const TokenStream& tokens, size_t i, const FormatOptions& opts) {
    const Tok& t = tokens[i];
    const Tok& L = tokens[i - 1];
    int spaces = 1;

    // An escaped identifier is delimited by whitespace, so the token
    // after it can never be closed up against it -- `\\esc` + `;` would
    // re-lex as the single identifier `\\esc;`.  This outranks every
    // no-space rule below, so decide it before any of them run.
    if (L.lex.is_escaped_identifier) {
        return 1;
    }

    // `` `DV_CHECK_FATAL(a == b, "msg") `` with a listed macro: the
    // lexer froze everything between the parentheses, the gap before
    // `)` included, so the `)` binds to it as the `(` side already
    // does.  Padding it grew the gap by one on every format.
    if (L.lex.is_whitespace_sensitive && kind_is(t, TK::CloseParenthesis)) {
        return 0;
    }

    // `(*` and `*)` are single lexemes in the LRM.  Letting the ordinary
    // paren rules put a space between the halves turns an attribute into
    // a parenthesised expression, so keep them closed up.  The text
    // between the delimiters spaces like any other expression.
    if (t.lex.in_attribute_instance && L.lex.in_attribute_instance &&
        ((kind_is(L, TK::OpenParenthesis) && kind_is(t, TK::Star)) ||
         (kind_is(L, TK::Star) && kind_is(t, TK::CloseParenthesis)))) {
        return 0;
    }

    // Slang represents based literals as multiple tokens -- `12'h7c4`
    // is `12`, `'h`, `7`, `c4` and `4'b1??0` is `4`, `'b`, `1`, `?`,
    // `?`, `0`.  Keep the size against its base and the value pieces
    // closed up; a space before a `?` digit re-lexes it as the
    // conditional operator, so no later rule may reopen the gap.
    // A macro can be the size: `` `WIDTH'h3 ``, `` `W(8)'d1 ``.
    auto is_macro_size = [&]() {
        if (kind_is(L, TK::MacroUsage))
            return true;
        return kind_is(L, TK::CloseParenthesis) && L.immutable.syntax.matching_token != npos &&
               tokens[L.immutable.syntax.matching_token].immutable.syntax.role == TokenRole::MacroArguments;
    };
    if ((kind_is(t, TK::IntegerBase) && (kind_is(L, TK::IntegerLiteral) || is_macro_size())) ||
        t.lex.continues_vector_literal) {
        return 0;
    }

    // SVA repetition `b[->1]`, `b[*1:3]`, `b[=2:$]` is an operator,
    // not a dimension: everything inside its brackets binds, and the
    // dimension options (padding, range-colon spacing) do not apply.
    {
        const size_t li = layout_prev(tokens, i);
        const size_t lli = li == npos ? npos : layout_prev(tokens, li);
        size_t enclosing = npos;
        if (kind_is(t, TK::CloseBracket)) {
            enclosing = t.immutable.syntax.matching_token;
        } else if (t.immutable.syntax.bracket_depth > 0) {
            // The innermost `[` around it.
            for (size_t o = t.immutable.syntax.enclosing_open; o != npos && enclosing == npos;
                 o = tokens[o].immutable.syntax.enclosing_open)
                if (kind_is(tokens[o], TK::OpenBracket))
                    enclosing = o;
        }
        if ((enclosing != npos && enclosing < tokens.size() && is_code_token(t) &&
             tokens[enclosing].immutable.syntax.bracket == BracketKind::Repetition) ||
            (li != npos && kind_is(tokens[li], TK::OpenBracket) &&
             tokens[li].immutable.syntax.bracket == BracketKind::Repetition) ||
            (lli != npos && kind_is(tokens[lli], TK::OpenBracket) &&
             tokens[lli].immutable.syntax.bracket == BracketKind::Repetition)) {
            return 0;
        }
    }

    // An inline conditional directive is delimited by whitespace:
    // `` `else31 `` would re-lex as a macro named `else31`.
    if (L.lex.is_directive || (t.lex.is_directive && !kind_is(L, TK::OpenBracket))) {
        return 1;
    }

    // Basic no-space rules
    if (no_space_before(t.lex.kind) || no_space_after(L.lex.kind)) spaces = 0;
    // `( /*autoinst*/` keeps its space before the list.  A block
    // comment that is the parens' only content is padded like any
    // other first token, symmetric with its `)`: `.o(/* unused */)`.
    if (t.lex.comment_kind != CommentLexemeKind::None && kind_is(L, TK::OpenParenthesis)) {
        const bool sole_content = t.lex.comment_kind == CommentLexemeKind::Block &&
            L.immutable.syntax.matching_token != npos &&
            layout_next(tokens, i + 1, tokens.size()) == L.immutable.syntax.matching_token;
        if (!sole_content) spaces = 1;
    }
    // `typedef enum { // open` -- a comment after a `{` keeps its
    // space too, as it does after a block brace.
    if (t.lex.comment_kind != CommentLexemeKind::None && kind_is(L, TK::OpenBrace) &&
        layout_next(tokens, i + 1, tokens.size()) != L.immutable.syntax.matching_token)
        spaces = 1;
    // Empty positional argument: `, ,` — keep one space so the slot is visible
    if (kind_is(t, TK::Comma) && kind_is(L, TK::Comma)) spaces = 1;

    // Unary ops: no space after.
    // Exception: `~ &a`, `~ |a`, `~ ^a` — tilde followed by a
    // reduction operator must keep a space so it isn't read as
    // the compound `~&` / `~|` / `~^` operator.
    //
    // Which tokens are unary depends on position: `-a`, `&c` and
    // prefix `++x` bind to their operand, while binary `b ^~ c` and
    // postfix `x++ > 3` space like any binary operator.
    const size_t li = layout_prev(tokens, i);
    const bool L_prefix = li != npos && li == i - 1 && L.immutable.syntax.role == TokenRole::PrefixOperator;
    const bool L_unary =
        (is_unary_op(L.lex.kind) || is_sign_or_reduction_op(L.lex.kind)) &&
        (L_prefix || kind_is(L, TK::Tilde) || kind_is(L, TK::Exclamation));
    if (L_unary) {
        if (!unary_pair_merges(L.lex.kind, t.lex.kind)) {
            return 0;
        }
        spaces = 1;
    }

    // Hierarchy: . and ::
    if (kind_is(L, TK::Dot) || kind_is(L, TK::DoubleColon)) {
        return 0;
    }
    // function_call.space_inside_paren pads an argument list (a
    // constructor's `new(` is one), and instance.space_inside_paren an
    // instance's `.port(x)`.
    auto pads_call_open = [&](size_t at) {
        if (!(opts.function_call.space_inside_paren || opts.instance.space_inside_paren) ||
            !kind_is(tokens[at], TK::OpenParenthesis))
            return false;
        // `.clk(` in an instance's ports, `.WIDTH(` in a `#(...)`.
        const size_t named_in = tokens[at].immutable.topology.named_item_list;
        if (named_in != npos && (is_parameter_list(tokens[named_in].immutable.syntax.bracket) ||
                                 tokens[named_in].immutable.syntax.bracket == BracketKind::InstancePorts))
            return opts.instance.space_inside_paren;
        if (!opts.function_call.space_inside_paren)
            return false;
        // `module m(.a(x));`, `modport mp(input .a(x));` and `and g(y, a);`
        // call nothing either.
        if ((named_in != npos && (tokens[named_in].immutable.syntax.bracket == BracketKind::PortList ||
                                  tokens[at].immutable.syntax.in_modport)) ||
            tokens[at].immutable.syntax.bracket == BracketKind::GateTerminals)
            return false;
        const BracketKind list_kind = tokens[at].immutable.syntax.bracket;
        return list_kind == BracketKind::ArgList || list_kind == BracketKind::InstancePorts ||
               list_kind == BracketKind::PortList || list_kind == BracketKind::SubroutineFormals ||
               list_kind == BracketKind::ModportPorts;
    };
    auto pads_call_close = [&](size_t at) {
        if (!kind_is(tokens[at], TK::CloseParenthesis))
            return false;
        const size_t match = tokens[at].immutable.syntax.matching_token;
        return match != npos && pads_call_open(match);
    };
    // `#( .WIDTH(8) )` -- a padded `(` pads before a named connection
    // too, as it does before any other first token.
    const bool padded_open = kind_is(L, TK::OpenParenthesis) &&
        (opts.spacing.space_inside_parens ||
         (pads_call_open(i - 1)));
    // `sub u ((* keep *) .p(x));` -- an attribute keeps a space on each
    // side, before the connection it annotates as before anything else.
    const bool after_attribute = kind_is(L, TK::CloseParenthesis) &&
                                 L.lex.in_attribute_instance;
    // A named item's `.` right after its `(` takes the paren's spacing.
    const size_t dot_prev = kind_is(t, TK::Dot) ? layout_prev(tokens, i) : npos;
    const bool dot_spaced = kind_is(t, TK::Dot) &&
        ((t.immutable.syntax.role == TokenRole::NamedItemDot &&
          !(dot_prev != npos && kind_is(tokens[dot_prev], TK::OpenParenthesis))) ||
         padded_open || after_attribute);
    if (dot_spaced) {
        spaces = 1;
    } else if (kind_is(t, TK::Dot) || kind_is(t, TK::DoubleColon)) {
        return 0;
    }

    // # hash: no space before next token.  `##` is the cycle delay
    // (`a ##1 b`, `##[1:3]`) and binds the same way.  A comment
    // after it is no operand and keeps its space: `# /* d */ 5`.
    if (kind_is(L, TK::Hash) || kind_is(L, TK::DoubleHash)) {
        const bool comment = t.lex.comment_kind != CommentLexemeKind::None;
        return comment ? 1 : 0;
    }

    // No space before '[' when it's an index/dimension on an identifier or closer
    if (kind_is(t, TK::OpenBracket) &&
        (is_identifier_like(L) || kind_is(L, TK::CloseBracket) || kind_is(L, TK::CloseParenthesis) ||
         kind_is(L, TK::NewKeyword) ||
         // `{b, c}[3:0]` -- a select on a concatenation.  A `}` that
         // closes a block or a struct body ends no expression.
         (kind_is(L, TK::CloseBrace) && L.immutable.syntax.matching_token != npos &&
          L.immutable.syntax.role != TokenRole::ScopeClose)) &&
        L.immutable.syntax.bracket != BracketKind::Strength)
        spaces = 0;
    if (kind_is(t, TK::OpenBracket) && is_identifier_like(L) &&
        t.immutable.syntax.matching_token != npos) {
        size_t after_dim = layout_next(tokens, t.immutable.syntax.matching_token + 1, tokens.size());
        if (after_dim != npos && is_identifier_like(tokens[after_dim]))
            spaces = 1;
        else if (t.immutable.syntax.role == TokenRole::TrailingDimensionOpen)
            spaces = 1;
    }

    // Function/task declaration spacing has its own option because many
    // codebases prefer `foo (...)` for calls but `function foo(...)` for
    // declarations (or vice versa).  Check it before the generic
    // call-like rule below; wrapped and unwrapped declarations both
    // pass through this spacing pass.
    // An empty port list (`sub u0 ();`) is no list to WrapPass, so it
    // is recognised by its shape here.
    const bool empty_instance_ports =
        kind_is(t, TK::OpenParenthesis) && t.immutable.syntax.matching_token != npos &&
        layout_next(tokens, i + 1, tokens.size()) == t.immutable.syntax.matching_token &&
        t.immutable.syntax.bracket == BracketKind::InstancePorts;
    // WrapPass measures this gap before it has decided the port list, so the
    // instance's shape decides, as for an empty one.
    const bool instance_ports =
        kind_is(t, TK::OpenParenthesis) &&
        (t.mutable_.wrap.list_kind == WrapListKind::InstancePorts ||
         t.immutable.syntax.bracket == BracketKind::InstancePorts);
    // A function's or task's formals -- a sequence's or property's take the
    // call spacing below.
    if (kind_is(t, TK::OpenParenthesis) && t.immutable.syntax.bracket == BracketKind::SubroutineFormals &&
        t.immutable.topology.after_subroutine_keyword)
        spaces = opts.function_declaration.space_before_paren ? 1 : 0;
    // Function/task call spacing.  `new` lexes as its own keyword rather
    // than an identifier, but `new(...)` is a constructor call and must
    // follow the same option -- otherwise every class constructor
    // renders as `new (name)`.
    // `type(x)` and `binsof(cp)` are call-shaped keywords too.
    else if (kind_is(t, TK::OpenParenthesis) && (kind_is(L, TK::Identifier) || kind_is(L, TK::SystemIdentifier) || kind_is(L, TK::MacroUsage) || kind_is(L, TK::NewKeyword) ||
                                                kind_is(L, TK::TypeKeyword) || kind_is(L, TK::BinsOfKeyword) ||
                                                // `q.unique()`, `q.and()` -- a member named by a keyword
                                                // is still a method.  Nothing but a name follows a `.`.
                                                (is_code_token(L) && i >= 2 && kind_is(tokens[i - 2], TK::Dot))))
        spaces = opts.function_call.space_before_paren ? 1 : 0;
    // `new[10](init)` -- the initializer is the constructor's argument
    // list, so it spaces like `new(...)`.
    else if (kind_is(t, TK::OpenParenthesis) && kind_is(L, TK::CloseBracket) &&
             L.immutable.syntax.matching_token != npos) {
        if (t.immutable.syntax.role == TokenRole::ArrayNewInit)
            spaces = opts.function_call.space_before_paren ? 1 : 0;
        // `u_arr[3:0](...)` -- an instance array's connections space
        // like the plain instance's `u_one(...)`.
        else if (instance_ports || t.immutable.syntax.bracket == BracketKind::GateTerminals ||
                 empty_instance_ports)
            spaces = opts.function_call.space_before_paren ? 1 : 0;
    }
    // `rand join (0.5) a b` -- the lexer hands a production's `join`
    // over as a plain word; it is still a keyword and calls nothing.
    if (kind_is(t, TK::OpenParenthesis) && L.immutable.syntax.role == TokenRole::RandJoin)
        spaces = 1;
    if (kind_is(t, TK::OpenParenthesis) && opts.instance.align &&
        (instance_ports || t.immutable.syntax.bracket == BracketKind::GateTerminals ||
         empty_instance_ports))
        spaces = 1;
    if (kind_is(t, TK::OpenParenthesis) && t.mutable_.wrap.list_kind == WrapListKind::ModportBody)
        spaces = 1;
    if (kind_is(t, TK::OpenParenthesis) && t.immutable.syntax.bracket == BracketKind::PortList &&
        kind_is(L, TK::CloseParenthesis))
        spaces = 0;
    if (kind_is(t, TK::OpenParenthesis) && is_control_keyword(L.lex.kind))
        spaces = opts.spacing.control_keyword_space ? 1 : 0;
    if ((kind_is(L, TK::OpenParenthesis) || kind_is(t, TK::CloseParenthesis)) && opts.spacing.space_inside_parens) spaces = 1;
    // function_call / instance.space_inside_paren: inside argument-list and
    // connection parens only
    if (kind_is(L, TK::OpenParenthesis) && pads_call_open(i - 1)) spaces = 1;
    if (kind_is(t, TK::CloseParenthesis) && pads_call_close(i)) spaces = 1;
    if ((kind_is(L, TK::OpenBracket) || kind_is(t, TK::CloseBracket)) && opts.spacing.space_inside_dimension_brackets) spaces = 1;

    // } brace: 1 space after (unless followed by ; or ,).  Only a brace
    // that closes a statement block takes this; an expression brace's
    // `}` spaces like any other closing token, so a nested
    // concatenation renders `{f, {g, h}}` rather than `{f, {g, h} }`.
    if (kind_is(L, TK::CloseBrace) && L.immutable.syntax.role == TokenRole::ScopeClose &&
        !kind_is(t, TK::Semicolon) && !kind_is(t, TK::Comma)) spaces = 1;
    // A statement block kept on one line, `with { a < 5; b == 3; }`,
    // is padded inside its braces like `begin ... end`.
    if (L.immutable.syntax.role == TokenRole::ScopeOpen && kind_is(L, TK::OpenBrace))
        spaces = 1;
    if (t.immutable.syntax.role == TokenRole::ScopeClose && kind_is(t, TK::CloseBrace))
        spaces = 1;
    // An empty block has nothing to pad: `constraint c {}`.
    if (kind_is(t, TK::CloseBrace) && is_empty_brace_pair(tokens, i - 1))
        spaces = 0;
    // A padded `)` keeps its pad after a `}` as after anything else.
    if (kind_is(L, TK::CloseBrace) && kind_is(t, TK::CloseParenthesis) &&
        !opts.spacing.space_inside_parens &&
        !(pads_call_close(i)))
        spaces = 0;

    // Apostrophe / cast: no space
    if (kind_is(t, TK::Apostrophe) || kind_is(L, TK::Apostrophe)) spaces = 0;
    // Apostrophe-open-brace assignment patterns / casts.  Only a
    // cast's type (`pkt_t'{...}`) and an opening delimiter bind to the
    // pattern; after a comma, a pattern key's `:` or a `?` it is an
    // operand like any other (`data: '{raw: 0}`, `c ? '{1} : '{2}`).
    // A padded `(` or `[` keeps its pad before a pattern as before
    // any other first token: `fn( '{1, 2}, x )`.
    if (kind_is(t, TK::ApostropheOpenBrace) &&
        (is_identifier_like(L) || is_type_keyword(L.lex.kind) ||
         kind_is(L, TK::CloseParenthesis) || kind_is(L, TK::CloseBracket) ||
         (kind_is(L, TK::OpenParenthesis) && !padded_open) ||
         (kind_is(L, TK::OpenBracket) && !opts.spacing.space_inside_dimension_brackets) ||
         kind_is(L, TK::OpenBrace) || kind_is(L, TK::ApostropheOpenBrace)))
        spaces = 0;
    // `tagged Pair '{.a, .b}` -- the name is a union member's tag and
    // the pattern its value, as in `tagged Valid .n`; it is not the
    // cast `Pair'{...}`.
    if (kind_is(t, TK::ApostropheOpenBrace) && L.immutable.syntax.role == TokenRole::TaggedMember)
        spaces = 1;

    // Postfix ++ / --: no space before when attached to an identifier, ], or )
    if ((kind_is(t, TK::DoublePlus) || kind_is(t, TK::DoubleMinus)) &&
        (is_identifier_like(L) || kind_is(L, TK::CloseBracket) || kind_is(L, TK::CloseParenthesis)))
        spaces = 0;

    // Assignment operators.  A RelationalLessEqual `<=` compares: it is a
    // binary operator like any other.
    auto is_assign = [&](size_t at) {
        return is_assignment_op(tokens[at].lex.kind) &&
               tokens[at].immutable.syntax.role != TokenRole::RelationalLessEqual;
    };
    const bool t_assign = is_assign(i);
    const bool L_assign = is_assign(i - 1);
    if (t_assign) spaces = wants_before(opts.spacing.assignment_operator_spacing) ? 1 : 0;
    if (L_assign) spaces = wants_after(opts.spacing.assignment_operator_spacing) ? 1 : 0;

    // Binary operators (non-assignment).
    // Closing brackets carry depth=1 (before decrement), so exclude them from the
    // L-side dim check to avoid treating tokens after ] as inside a dimension.
    bool in_dim = t.immutable.syntax.bracket_depth > 0 ||
                  (L.immutable.syntax.bracket_depth > 0 && !kind_is(L, TK::CloseBracket));
    const std::string& bop_mode = in_dim ? opts.spacing.dimension_binary_operator_spacing : opts.spacing.binary_operator_spacing;
    // A sign or reduction in unary position is not a binary operator:
    // `f(-a)`, `y = &c`.  Its own gap after it was settled above.
    const bool t_unary = is_sign_or_reduction_op(t.lex.kind) && t.immutable.syntax.role == TokenRole::PrefixOperator;
    if (is_binary_op(t.lex.kind) && !t_assign && !t_unary)
        spaces = wants_before(bop_mode) ? 1 : 0;
    if (is_binary_op(L.lex.kind) && !L_assign && !L_unary)
        spaces = wants_after(bop_mode) ? 1 : 0;
    if (is_binary_op(L.lex.kind) && !L_assign &&
        can_begin_unary_expression(t.lex.kind)) {
        // Do not concatenate a binary operator with the unary operator
        // that starts its right-hand operand.  SystemVerilog has many
        // multi-character operator tokens, so removing this separator
        // can change the token stream on the next pass:
        //
        //   a && &b  -> a&&&b  // lexes as the single &&& token
        //   a + +b   -> a++b   // prefix/postfix increment ambiguity
        //   a - -b   -> a--b   // decrement ambiguity
        //   a ^ ~b   -> a^~b   // xnor token
        //
        // Keep one syntactic separator independent of the configured
        // binary_operator_spacing style -- where one is needed.
        // `a*-b` and `c&~d` lex as written.
        if (operators_would_merge(L.lex.text, t.lex.text))
            spaces = std::max(spaces, 1);
    }
    // `@(*)` -- the `*` is the implicit event list, not a multiplication,
    // so the `(` before it spaces like the one before any first token.
    if (kind_is(t, TK::Star) && kind_is(L, TK::OpenParenthesis) &&
        L.immutable.syntax.bracket == BracketKind::EventList)
        spaces = (opts.spacing.space_inside_parens || opts.spacing.space_inside_event_control_parens) ? 1 : 0;
    // `inside` is a keyword operator — always needs spaces regardless of bop_mode
    if (kind_is(t, TK::InsideKeyword)) spaces = 1;
    if (kind_is(L, TK::InsideKeyword)) spaces = 1;

    // Range/part-select
    // A min:typ:max triple (`#(1:2:3)`) is one value, spaced as a range, and
    // so is a conditional's `:` inside brackets (`a[c ? 1 : 0]`).  A
    // pattern's key colon in an index, `m[p_t'{x: 1}]`, is no range's.
    auto range_colon = [&](const Tok& tok) {
        const TokenRole r = tok.immutable.syntax.role;
        return r == TokenRole::RangeColon || r == TokenRole::MinTypMaxColon ||
               (r == TokenRole::TernaryColon && tok.immutable.syntax.bracket_depth > 0);
    };
    const bool t_range_colon = range_colon(t);
    const bool L_range_colon = range_colon(L);
    if (t_range_colon) spaces = wants_before(opts.spacing.range_colon_spacing) ? 1 : 0;
    if (L_range_colon) spaces = wants_after(opts.spacing.range_colon_spacing) ? 1 : 0;
    if (kind_is(t, TK::PlusColon) || kind_is(t, TK::MinusColon)) spaces = wants_before(opts.spacing.indexed_part_select_spacing) ? 1 : 0;
    if (kind_is(L, TK::PlusColon) || kind_is(L, TK::MinusColon)) spaces = wants_after(opts.spacing.indexed_part_select_spacing) ? 1 : 0;

    // wait keyword: no space before ( (like a function call, not a control keyword)
    if (kind_is(t, TK::OpenParenthesis) && kind_is(L, TK::WaitKeyword)) spaces = 0;
    // `first_match(s)` is an operator applied to its argument, written
    // like a call.  So are `strong(s)` and `weak(s)`.
    if (kind_is(t, TK::OpenParenthesis) &&
        (kind_is(L, TK::FirstMatchKeyword) || kind_is(L, TK::StrongKeyword) ||
         kind_is(L, TK::WeakKeyword)))
        spaces = 0;

    // @ event control spacing.  `always @(e)`, a statement `@(e);` and
    // `@(e) x = 1;` are one construct and follow the same options,
    // whatever the event expression holds.  A covergroup's sampling
    // event is not procedural and keeps its own spacing.
    if (kind_is(t, TK::At)) {
        // After a `;` the `@` starts a statement: the `;` decides.
        spaces = kind_is(L, TK::Semicolon) ||
                         wants_before(opts.spacing.procedural_event_control_at_spacing)
                     ? 1 : 0;
        // `assert property (@(posedge clk) ...)` -- right after a
        // `(` the parenthesis spacing decides, not the event rule.
        if (kind_is(L, TK::OpenParenthesis))
            spaces = opts.spacing.space_inside_parens ? 1 : 0;
        // The option is about the keyword the event control follows
        // (`always @(e)`).  An intra-assignment event takes the
        // operator's spacing (`q <= @(e) d;`), and a control's `)`
        // or delay is always separated from the `@` after it
        // (`wait (a) @(e) x = 1;`, `#5 @(e) x = 1;`,
        // `q <= repeat (2) @(e) d;`).
        const size_t before_L = layout_prev(tokens, i - 1);
        const size_t L_open = kind_is(L, TK::CloseParenthesis) ? L.immutable.syntax.matching_token : npos;
        const size_t L_owner = L_open == npos ? npos : bracket_owner(tokens, L_open);
        if (L_assign)
            spaces = wants_after(opts.spacing.assignment_operator_spacing) ? 1 : 0;
        else if (closes_control_header(tokens, i - 1) ||
                 (before_L != npos && tokens[before_L].immutable.syntax.role == TokenRole::DelayHash) ||
                 (L_owner != npos && tokens[L_owner].immutable.syntax.role == TokenRole::IntraAssignRepeat))
            spaces = 1;
        // `clocking cb @(e);`, `covergroup cg @(e);` -- the event
        // follows the name being declared, not a keyword, and a name
        // is separated from what comes after it.
        else if (t.immutable.syntax.role == TokenRole::SamplingEvent)
            spaces = 1;
        // `A: @(e) x = 1;`, `lbl: @(e);` -- nor is a label a keyword.
        else if (L.immutable.syntax.role == TokenRole::CaseItemColon ||
                 L.immutable.syntax.role == TokenRole::LabelColon)
            spaces = 1;
    }
    // A covergroup's sampling event keeps no space after its `@`; a clocking
    // block's spaces as an event control's does.
    auto covergroup_event = [](const Tok& at) {
        return at.immutable.syntax.role == TokenRole::SamplingEvent && at.immutable.syntax.in_covergroup;
    };
    if (kind_is(L, TK::At))
        spaces = (!covergroup_event(L) && wants_after(opts.spacing.procedural_event_control_at_spacing)) ? 1 : 0;
    // `@@(begin f)` -- a covergroup's block event, spaced as its `@(e)` is.
    if (kind_is(t, TK::DoubleAt))
        spaces = 1;
    if (kind_is(L, TK::DoubleAt))
        spaces = 0;
    // space_inside_event_control_parens: add space inside ( ) of procedural event control.
    // Only applies when ( directly follows @ which is not a standalone delay control.
    if (opts.spacing.space_inside_event_control_parens) {
        // Only where the `(` stands right after its `@`.
        if (L.immutable.syntax.bracket == BracketKind::EventList && kind_is(L, TK::OpenParenthesis) &&
            layout_prev(tokens, i - 1) == i - 2) {
            if (!covergroup_event(tokens[i - 2])) spaces = 1;
        }
        if (t.immutable.syntax.bracket == BracketKind::EventList && kind_is(t, TK::CloseParenthesis)) {
            const size_t j = t.immutable.syntax.matching_token;
            if (layout_prev(tokens, j) == j - 1 && !covergroup_event(tokens[j - 1])) spaces = 1;
        }
    }

    // An attribute `(* keep *)` is one delimited unit: a space on
    // each side of it, and one inside each delimiter under every
    // config -- its `*` are not multiplications, and its `(` is not
    // a call's (`sub (* keep *) u`, `function (* noinline *) int f`).
    if (t.lex.in_attribute_instance) {
        const bool attr_open = kind_is(t, TK::OpenParenthesis) && i + 1 < tokens.size() &&
                               tokens[i + 1].lex.in_attribute_instance &&
                               kind_is(tokens[i + 1], TK::Star);
        const bool attr_close_star = kind_is(t, TK::Star) && i + 1 < tokens.size() &&
                                     tokens[i + 1].lex.in_attribute_instance &&
                                     kind_is(tokens[i + 1], TK::CloseParenthesis);
        const bool after_attr_open = i >= 2 && kind_is(L, TK::Star) && L.lex.in_attribute_instance &&
                                     kind_is(tokens[i - 2], TK::OpenParenthesis) &&
                                     tokens[i - 2].lex.in_attribute_instance;
        if (attr_open && !L.lex.in_attribute_instance &&
            !(kind_is(L, TK::OpenParenthesis) || kind_is(L, TK::OpenBracket) ||
              kind_is(L, TK::OpenBrace) || no_space_after(L.lex.kind) ||
              is_binary_op(L.lex.kind) || is_assignment_op(L.lex.kind) || L_unary))
            spaces = 1;
        if (attr_close_star || after_attr_open)
            spaces = 1;
    }

    // "No space" around an operator or `@` is about its operands.  A
    // comment beside one is not an operand: `a+ // carry-in`,
    // `a&& /* gate */ b`, `always_ff /* c */ @(...)`.
    {
        auto operator_like = [&](const Tok& tok) {
            return is_code_token(tok) && !tok.lex.in_attribute_instance &&
                   (is_binary_op(tok.lex.kind) || is_assignment_op(tok.lex.kind) ||
                    kind_is(tok, TK::At));
        };
        if ((t.lex.comment_kind != CommentLexemeKind::None && operator_like(L)) ||
            (L.lex.comment_kind != CommentLexemeKind::None && operator_like(t)))
            spaces = std::max(spaces, 1);
    }

    // End-label colon: `endclass: Foo`, `endfunction: bar`, etc. — no space before `:`
    if (t.immutable.syntax.role == TokenRole::BlockNameColon)
        spaces = 0;
    // Case item labels are `label: stmt` whatever the label ends in.
    // Deciding from the left token alone gave `8'b0111:` but
    // `4'hc4 :`, `` `OP :`` and `default :` -- and closed up the
    // conditional in `c ? 4'd1 : 4'd2`, whose colon also follows a
    // number.
    if (t.immutable.syntax.role == TokenRole::CaseItemColon)
        spaces = 0;
    // `a_x: assert property ...`, `cp: coverpoint x;`, `g: if (P)`
    // -- a label names the statement or item that follows it.
    if (t.immutable.syntax.role == TokenRole::LabelColon)
        spaces = 0;
    // `'{default: 0}`, `'{hi: a, lo: b}` -- a pattern's key names the value
    // that follows it.
    if (t.immutable.syntax.role == TokenRole::PatternKeyColon)
        spaces = 0;
    // `instance top.a use lib.cell:cfg;` -- in a config's `use` clause
    // the colon joins a cell to the configuration that binds it.  It is
    // part of the name, not a conditional's or a label's.  `use` is a
    // keyword of config blocks and nothing else.
    if (t.immutable.syntax.role == TokenRole::UseClauseColon || L.immutable.syntax.role == TokenRole::UseClauseColon)
        spaces = 0;

    // semicolon_spacing: controls space before/after `;` inside for-loop headers.
    // A brace block's own `;` inside parentheses (`with { a; b; }`) ends a
    // statement, not a header clause: it is a BlockItemSemicolon.
    auto header_semicolon = [](const Tok& tok) {
        return tok.immutable.syntax.role == TokenRole::ForHeaderSemicolon;
    };
    if (header_semicolon(t))
        spaces = wants_before(opts.spacing.semicolon_spacing) ? 1 : 0;
    if (header_semicolon(L))
        spaces = wants_after(opts.spacing.semicolon_spacing) ? 1 : 0;
    // An empty clause adds no padding: `for (;;)`, `for (i = 0;;)`.
    // Without this the `;` beside `(` took its before-space and the
    // one beside `)` did not, or the other way round.
    if ((header_semicolon(t) && (kind_is(L, TK::OpenParenthesis) || header_semicolon(L))) ||
        (header_semicolon(L) && kind_is(t, TK::CloseParenthesis)))
        spaces = 0;

    if ((kind_is(t, TK::Semicolon) && !header_semicolon(t)) ||
        (kind_is(t, TK::Comma) && !kind_is(L, TK::Comma)) ||
        (kind_is(t, TK::Dot) && !dot_spaced) || kind_is(t, TK::DoubleColon))
        spaces = 0;
    if (kind_is(t, TK::CloseParenthesis) &&
        !opts.spacing.space_inside_parens &&
        !(pads_call_close(i))) {
        bool event_control_close = false;
        if (opts.spacing.space_inside_event_control_parens)
            event_control_close = t.immutable.syntax.bracket == BracketKind::EventList;
        if (!event_control_close)
        spaces = 0;
    }
    // ... and the `)` after the implicit event list mirrors that `(`.
    if (kind_is(t, TK::CloseParenthesis) && kind_is(L, TK::Star) &&
        t.immutable.syntax.matching_token == i - 2 && t.immutable.syntax.bracket == BracketKind::EventList)
        spaces = (opts.spacing.space_inside_parens || opts.spacing.space_inside_event_control_parens) ? 1 : 0;
    // Empty parens have nothing to pad: `f()`, `new()`, `sub u();`.
    if (kind_is(t, TK::CloseParenthesis) && t.immutable.syntax.matching_token == i - 1)
        spaces = 0;

    // `{4{a}}` -- the multiplier binds to its replicated braces.
    if (kind_is(t, TK::OpenBrace) && t.immutable.syntax.bracket == BracketKind::Replication)
        spaces = 0;

    // Stream concatenation header: `{`, the stream operator, an optional
    // slice size, then the braces holding the operand (StreamOperand,
    // whatever the slice size's shape: `{<<8{x}}`, `{<<(W + 1){x}}`) all
    // bind tightly.  This runs last because the operator-spacing rules above
    // would otherwise re-separate `<<` as the binary shift it is spelled like.
    {
        auto stream_operator = [&](size_t k) {
            return k != npos && tokens[k].immutable.syntax.role == TokenRole::StreamOperator;
        };
        const size_t pc = layout_prev(tokens, i);
        if (stream_operator(i) || stream_operator(pc) || t.immutable.syntax.role == TokenRole::StreamOperand)
            spaces = 0;
    }

    return std::max(0, spaces);
}

// SpacingPass owns SpaceMetadata.  It reads upstream wrap/comment metadata to
// avoid assigning in-line spaces before tokens that will start a line.
class SpacingPass final {
public:
    explicit SpacingPass(const FormatOptions& opts) : opts_(opts) {}
    void run(TokenStream& tokens) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            auto& t = tokens[i];
            if (i == 0 || t.mutable_.wrap.must_break_before || t.mutable_.comment.force_own_line || is_passthrough(t)) {
                // A line break terminates an escaped identifier just as a space
                // does, so only the same-line case needs the separator kept.
                const bool after_escaped_on_same_line =
                    i > 0 && tokens[i - 1].lex.is_escaped_identifier &&
                    !t.mutable_.wrap.must_break_before && !t.mutable_.comment.force_own_line;
                t.mutable_.space.spaces_before = after_escaped_on_same_line ? 1 : 0;
                continue;
            }
            // WrapPass's padding (a nested ternary's `?`) is part of the gap.
            t.mutable_.space.spaces_before = spacing_gap(tokens, i, opts_) + t.mutable_.wrap.pad_before;
        }
    }
private: const FormatOptions& opts_;
};

// BlankLinePass owns BlankLineMetadata.  It intentionally does not copy the
// original source's blank-line count: once a syntactic blank-line boundary is
// accepted, the rendered amount is canonical and config-driven.
class BlankLinePass final {
public:
    explicit BlankLinePass(const FormatOptions& opts) : opts_(opts) {}
    void run(TokenStream& tokens) {
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (is_blank_line_boundary(tokens, i))
                tokens[i].mutable_.blank.before = std::max(0, opts_.blank_lines_between_items);
        }
    }
private:
    const FormatOptions& opts_;
};

} // namespace svfmt
