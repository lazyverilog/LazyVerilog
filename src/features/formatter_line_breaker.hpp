#pragma once

// Cost model of the cost-based line breaker: a port of clang-format's
// TokenAnnotator::splitPenalty (clang/lib/Format/TokenAnnotator.cpp), the
// parts that apply to SystemVerilog tokens, with the LLVM style's penalties.
// Standalone: it reads only the token stream of formatter_token.hpp and
// needs no pass to have run (it uses the `is_*_colon` facts when SyntaxPass
// has set them, and decides ternary-ness from the tokens when it has not).
//
// Skipped on purpose, as C++/Java/JS/ObjC-only or needing facts SV lacks:
//   * StartOfName / FunctionDeclarationName / PointerOrReference / lambda /
//     cast / template / trailing-annotation / inheritance-colon branches;
//   * `Left.is(tok::equal) && InFunctionDecl` (110): no function-decl fact;
//   * the NextOperator cap of the member-access penalty (35): no call-chain
//     model;
//   * PenaltyBreakOpenParenthesis (LLVM: 0) and PenaltyBreakTemplateDeclaration.

#include "formatter_token.hpp"

namespace svfmt {

using TK = slang::parsing::TokenKind;

// The penalties the breaker adds to a layout, as clang-format's LLVM style.
struct BreakCost {
    // Format.cpp:2113 LLVMStyle.PenaltyExcessCharacter
    static constexpr long long kExcessChar = 1000000;
    // Format.cpp:2104 LLVMStyle.PenaltyBreakAssignment = prec::Assignment
    static constexpr int kAssignment = 2;
    // Format.cpp:2105 LLVMStyle.PenaltyBreakBeforeFirstCallParameter
    static constexpr int kBeforeFirstCallParameter = 19;
    // prec::Comma
    static constexpr int kComma = 1;
    // prec::Conditional
    static constexpr int kConditional = 3;
    // TokenAnnotator.cpp:4732 the fall-through `return 3`
    static constexpr int kOther = 3;
    // UnwrappedLineFormatter.cpp: the analyzer's state-count cutoff
    static constexpr int kMaxStates = 10000;
    // Format.cpp: LLVMStyle.ContinuationIndentWidth is 4
    static constexpr int kContinuationIndent = 4;
};

namespace line_breaker_detail {

// clang/include/clang/Basic/OperatorPrecedence.h prec::Level.
enum Prec {
    kUnknown = 0, kComma = 1, kAssignment = 2, kConditional = 3, kLogicalOr = 4, kLogicalAnd = 5,
    kInclusiveOr = 6, kExclusiveOr = 7, kAnd = 8, kEquality = 9, kRelational = 10, kSpaceship = 11,
    kShift = 12, kAdditive = 13, kMultiplicative = 14, kPointerToMember = 15
};

inline bool is_comment_tok(const Tok& t) { return t.lex.comment_kind != CommentLexemeKind::None; }

inline bool is_assignment_kind(TK k) {
    switch (k) {
    case TK::Equals: case TK::PlusEqual: case TK::MinusEqual: case TK::StarEqual:
    case TK::SlashEqual: case TK::PercentEqual: case TK::AndEqual: case TK::OrEqual:
    case TK::XorEqual: case TK::LeftShiftEqual: case TK::RightShiftEqual:
    case TK::TripleLeftShiftEqual: case TK::TripleRightShiftEqual:
    // FormatTokenLexer.cpp:296-305 `:=` and `:/` (dist weights) are ForcedPrecedence = Assignment.
    case TK::ColonEquals: case TK::ColonSlash:
        return true;
    default:
        return false;
    }
}

// The nearest token before `i` that is not a comment (npos: none).
inline size_t prev_code(const TokenStream& t, size_t i) {
    while (i-- > 0)
        if (!is_comment_tok(t[i]))
            return i;
    return npos;
}

inline bool is_open_scope(TK k) {
    return k == TK::OpenParenthesis || k == TK::OpenBracket || k == TK::OpenBrace ||
           k == TK::ApostropheOpenBrace;
}
inline bool is_close_scope(TK k) {
    return k == TK::CloseParenthesis || k == TK::CloseBracket || k == TK::CloseBrace;
}

// The token ends an operand, so a following `+`/`-`/`&`... is binary.
inline bool ends_operand(TK k) {
    switch (k) {
    case TK::Identifier: case TK::SystemIdentifier: case TK::MacroUsage:
    case TK::IntegerLiteral: case TK::RealLiteral: case TK::TimeLiteral: case TK::StringLiteral:
    case TK::UnbasedUnsizedLiteral: case TK::CloseParenthesis: case TK::CloseBracket:
    case TK::CloseBrace: case TK::ThisKeyword: case TK::NullKeyword: case TK::SuperKeyword:
        return true;
    default:
        return false;
    }
}

// The token at `i` is a prefix (unary) operator -- clang's TT_UnaryOperator.
inline bool is_unary_operator(const TokenStream& t, size_t i) {
    switch (t[i].lex.kind) {
    case TK::Tilde: case TK::Exclamation: case TK::TildeAnd: case TK::TildeOr:
        return true;
    case TK::Plus: case TK::Minus: case TK::And: case TK::Or: case TK::Xor: case TK::TildeXor:
    case TK::XorTilde: case TK::DoublePlus: case TK::DoubleMinus: {
        const size_t p = prev_code(t, i);
        return p == npos || !ends_operand(t[p].lex.kind);
    }
    default:
        return false;
    }
}

// Walks back over the tokens of the statement that holds `i`.  `visit(j)` sees
// each token at the statement's own nesting depth (paren groups before `i`
// are skipped whole); returning true stops.  Returns false when `i` sits
// inside an enclosing `(`/`[`/`{` (npos-style "not at depth 0").
template <class F>
inline bool scan_statement_back(const TokenStream& t, size_t i, F visit) {
    int depth = 0;
    for (size_t j = i; j-- > 0;) {
        const TK k = t[j].lex.kind;
        if (is_comment_tok(t[j]))
            continue;
        if (is_close_scope(k)) {
            ++depth;
        } else if (is_open_scope(k)) {
            if (depth == 0)
                return false;
            --depth;
        } else if (depth == 0) {
            if (k == TK::Semicolon || k == TK::BeginKeyword || k == TK::EndKeyword)
                return true;
            if (visit(j))
                return true;
        }
    }
    return true;
}

// clang's TT_ConditionalExpr for the `?` / `:` of a ternary.  A `:` is the
// ternary's when an unmatched `?` precedes it in the same expression; the
// SyntaxPass facts exclude the other colons when they are present.
inline bool is_ternary_colon(const TokenStream& t, size_t i) {
    const auto& topo = t[i].immutable.topology;
    if (topo.is_case_item_colon || topo.is_block_name_colon || topo.is_item_label_colon ||
        topo.is_pattern_key_colon || topo.is_use_clause_colon || topo.is_min_typ_max_colon)
        return false;
    int pending = 0;
    bool found = false;
    scan_statement_back(t, i, [&](size_t j) {
        if (t[j].lex.kind == TK::Colon) {
            ++pending;
        } else if (t[j].lex.kind == TK::Question) {
            if (pending == 0) {
                found = true;
                return true;
            }
            --pending;
        }
        return false;
    });
    return found;
}

// A `<=` that ends a statement-level assignment, not a comparison.
// TokenAnnotator.cpp:2514-2519: Verilog `<=` is an assignment when it is at
// the statement's own level (Contexts.size() == 1) and no assignment came first.
inline bool is_nonblocking_assignment(const TokenStream& t, size_t i) {
    bool earlier = false;
    const bool top = scan_statement_back(t, i, [&](size_t j) {
        if (is_assignment_kind(t[j].lex.kind)) {
            earlier = true;
            return true;
        }
        return false;
    });
    return top && !earlier;
}

// The token is inside the `(...)` of a `for`.  TokenAnnotator.cpp:4638.
inline bool in_for_header(const TokenStream& t, size_t i) {
    int depth = 0;
    int semicolons = 0; // a `for (...)` header holds at most two `;`
    for (size_t j = i; j-- > 0;) {
        const TK k = t[j].lex.kind;
        if (is_close_scope(k)) {
            ++depth;
        } else if (is_open_scope(k)) {
            if (depth > 0) {
                --depth;
                continue;
            }
            const size_t p = prev_code(t, j);
            if (k == TK::OpenParenthesis && p != npos && t[p].lex.kind == TK::ForKeyword)
                return true;
        } else if (depth == 0) {
            // Bounded by the statement: stop at its start.
            if (k == TK::BeginKeyword || k == TK::EndKeyword || (k == TK::Semicolon && ++semicolons > 2))
                return false;
        }
    }
    return false;
}

// FormatToken.h getPrecedence() with the Verilog lexing of FormatTokenLexer.cpp
// (265-346); `i` is the token's index for the context-dependent `<=` and `:`.
inline int precedence_of(TK kind) {
    switch (kind) {
    case TK::Comma:
        return kComma; // OperatorPrecedence.cpp: tok::comma
    case TK::Question:
        return kConditional; // OperatorPrecedence.cpp: tok::question
    case TK::LessThanEquals:
        return kRelational; // precedence_at() makes it an assignment at statement level
    case TK::OrMinusArrow: case TK::OrEqualsArrow:
        // `|->`, `|=>`: FormatTokenLexer.cpp:316-330 ForcedPrecedence = prec::Comma.
        return kComma;
    case TK::StarArrow: case TK::EqualsArrow:
        return kComma; // `*>`, `=>` module paths, FormatTokenLexer.cpp:316-330
    case TK::DoubleOr:
        return kLogicalOr; // tok::pipepipe
    case TK::DoubleAnd:
        return kLogicalAnd; // tok::ampamp
    case TK::Or:
        return kInclusiveOr; // tok::pipe
    case TK::Xor:
        return kExclusiveOr; // tok::caret
    case TK::XorTilde: case TK::TildeXor:
        // `^~`, `~^` merge into a caret token, FormatTokenLexer.cpp:279-285.
        return kExclusiveOr;
    case TK::And:
        return kAnd; // tok::amp
    case TK::DoubleEquals: case TK::ExclamationEquals:
        return kEquality; // tok::equalequal, exclaimequal
    case TK::TripleEquals: case TK::ExclamationDoubleEquals:
    case TK::DoubleEqualsQuestion: case TK::ExclamationEqualsQuestion:
        // `===` `!==` `==?` `!=?` merge onto equalequal / exclaimequal,
        // FormatTokenLexer.cpp:312-318.
        return kEquality;
    case TK::LessThanMinusArrow:
        // `<->` is merged and re-kinded tok::equalequal, FormatTokenLexer.cpp:332-335.
        return kEquality;
    case TK::MinusArrow:
        // `->` (implication): `Tokens.back()->is(tok::arrow)` is re-kinded
        // tok::equalequal, FormatTokenLexer.cpp:332-335.
        return kEquality;
    case TK::LessThan: case TK::GreaterThan: case TK::GreaterThanEquals:
        return kRelational; // tok::less, greater, greaterequal
    case TK::InsideKeyword: case TK::DistKeyword:
        // clang assigns `inside`/`dist` no precedence (identifiers); the LRM
        // (IEEE 1800 Table 11-2) puts them with `<` `<=` `>` `>=`: Relational.
        return kRelational;
    case TK::LeftShift: case TK::RightShift: case TK::TripleLeftShift: case TK::TripleRightShift:
        // `<<<`, `>>>` merge onto lessless / greatergreater, FormatTokenLexer.cpp:290-314.
        return kShift;
    case TK::Plus: case TK::Minus:
        return kAdditive; // tok::plus, minus
    case TK::Star: case TK::Slash: case TK::Percent:
        return kMultiplicative; // tok::star, slash, percent
    case TK::DoubleStar:
        // `**` merges star+star and keeps tok::star, FormatTokenLexer.cpp:312-318.
        return kMultiplicative;
    default:
        return is_assignment_kind(kind) ? kAssignment : kUnknown;
    }
}

// With context: a `<=` at statement level assigns (TokenAnnotator.cpp:2514).
inline int precedence_at(const TokenStream& t, size_t i) {
    if (t[i].lex.kind == TK::LessThanEquals)
        return is_nonblocking_assignment(t, i) ? kAssignment : kRelational;
    return precedence_of(t[i].lex.kind);
}

inline bool is_condition_paren(const TokenStream& t, size_t open) {
    const size_t p = prev_code(t, open);
    // TokenAnnotator.cpp:4665 kw_for / isIf before `(`.
    return p != npos && (t[p].lex.kind == TK::ForKeyword || t[p].lex.kind == TK::IfKeyword);
}

// The index of this `<<` among the `<<` of its expression (clang OperatorIndex).
inline int shift_operator_index(const TokenStream& t, size_t i) {
    int n = 0;
    scan_statement_back(t, i, [&](size_t j) {
        const TK k = t[j].lex.kind;
        n += (k == TK::LeftShift || k == TK::TripleLeftShift);
        return false;
    });
    return n;
}

} // namespace line_breaker_detail

// clang-format prec::Level of a binary operator token, 0 if `kind` is none.
// `,`, `?` and the assignments are included as clang's getPrecedence() has
// them (Comma 1, Conditional 3, Assignment 2).  `<=` is reported as
// Relational: whether it assigns depends on its place in the statement,
// which split_penalty() decides.
inline int binary_precedence(TK kind) {
    return line_breaker_detail::precedence_of(kind);
}

// Cost of a line break before `tokens[right]`: TokenAnnotator::splitPenalty.
inline int split_penalty(const TokenStream& tokens, size_t right) {
    using namespace line_breaker_detail;
    if (right == 0 || right >= tokens.size())
        return 0;
    const size_t left = right - 1;
    const Tok& L = tokens[left];
    const Tok& R = tokens[right];
    const TK lk = L.lex.kind;
    const TK rk = R.lex.kind;

    if (lk == TK::Semicolon) // 4520: Left.is(tok::semi)
        return 0;
    if (rk == TK::OpenBracket) { // 4552: Right.is(tok::l_square)
        if (lk == TK::CloseBracket)
            return 200;
        return 500;
    }
    if (lk == TK::DoubleColon) // 4565: PenaltyBreakScopeResolution (Format.cpp:2110)
        return 500;
    if (lk == TK::ClassKeyword || lk == TK::StructKeyword || lk == TK::UnionKeyword) // 4585
        return 5000;
    if (is_comment_tok(L)) // 4587
        return 1000;
    if (rk == TK::Dot) { // 4595 Right.isMemberAccess(): PenaltyBreakBeforeMemberAccess (Format.cpp:2106)
        // Only a `.` after `,` or `{` is designated (TT_DesignatedInitializerPeriod,
        // TokenAnnotator.cpp:2586-2591); after `(` it is a member access (checked
        // before Left.opensScope(), 4675), so it costs 150 as in clang.
        if (lk != TK::Comma && lk != TK::OpenBrace && lk != TK::ApostropheOpenBrace)
            return 150;
    }
    if (lk == TK::Equals && in_for_header(tokens, left)) // 4638: for-loop `=`
        return 4;
    if (lk == TK::OpenParenthesis && is_condition_paren(tokens, left)) // 4665
        return 1000;
    if (rk == TK::CloseBrace) // 4671
        return 1;
    if (lk == TK::Equals && (rk == TK::OpenBrace || rk == TK::ApostropheOpenBrace)) // 4581
        return 160;
    if (is_open_scope(lk)) // 4675: ParameterCount > 1 ? 19 (Format.cpp:2105) : 19
        return BreakCost::kBeforeFirstCallParameter;
    if (is_unary_operator(tokens, left)) // 4693
        return 60;
    if (lk == TK::Comma) // 4704
        return BreakCost::kComma;
    if (rk == TK::LeftShift || rk == TK::TripleLeftShift) { // 4710: breaking at a << is cheap
        if (lk != TK::CloseParenthesis || shift_operator_index(tokens, right) > 0)
            return 2;
        return 1;
    }
    if (lk == TK::Question || (lk == TK::Colon && is_ternary_colon(tokens, left))) // 4722 TT_ConditionalExpr
        return BreakCost::kConditional;
    int level = precedence_at(tokens, left); // 4724 Left.getPrecedence()
    if (level == kUnknown)
        level = rk == TK::Colon && is_ternary_colon(tokens, right) ? kConditional
                                                                    : precedence_at(tokens, right);
    if (level == kAssignment) // 4728 PenaltyBreakAssignment
        return BreakCost::kAssignment;
    if (level != kUnknown)
        return level;
    return BreakCost::kOther; // 4732
}

} // namespace svfmt
