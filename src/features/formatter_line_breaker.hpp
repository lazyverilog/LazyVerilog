#pragma once

// Cost model of the cost-based line breaker: a port of clang-format's
// TokenAnnotator::splitPenalty (clang/lib/Format/TokenAnnotator.cpp), the
// parts that apply to SystemVerilog tokens, with the LLVM style's penalties.
// It reads a token stream SyntaxPass has run on, and classifies no token
// itself: what clang-format's annotator decides (TT_UnaryOperator,
// TT_ConditionalExpr, a Verilog `<=` that assigns, a `for`/`if` header) is a
// SyntaxPass fact here -- a TokenRole, the enclosing bracket, the item.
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

inline TokenRole role_of(const Tok& t) { return t.immutable.syntax.role; }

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

inline bool is_open_scope(TK k) {
    return k == TK::OpenParenthesis || k == TK::OpenBracket || k == TK::OpenBrace ||
           k == TK::ApostropheOpenBrace;
}

// clang's TT_UnaryOperator: SyntaxPass's PrefixOperator (an operator with no
// left operand) on a kind that binds to its operand -- the role also goes on
// a binary-only kind there (`@*`) and on a `<=` that still assigns, which
// are no unary operators.
inline bool binds_as_prefix(const Tok& t) {
    return role_of(t) == TokenRole::PrefixOperator && (is_unary_op(t.lex.kind) || is_sign_or_reduction_op(t.lex.kind));
}

// clang's TT_ConditionalExpr: a conditional's `?` (not a digit of `4'b1?0`)
// and the `:` answering it, inside `[...]` too.
inline bool is_conditional(const Tok& t) {
    return role_of(t) == TokenRole::TernaryQuestion || role_of(t) == TokenRole::TernaryColon;
}

// The token is inside the `(...)` of a `for`, at any depth: clang's
// `Line.startsWith(tok::kw_for)` (TokenAnnotator.cpp:4638), the loop's body
// being a line of its own there.  Walks the enclosing brackets out.
inline bool within_for_header(const TokenStream& t, size_t i) {
    for (size_t o = t[i].immutable.syntax.enclosing_open; o != npos; o = t[o].immutable.syntax.enclosing_open)
        if (role_of(t[o]) == TokenRole::ForHeaderOpen)
            return true;
    return false;
}

// FormatToken.h getPrecedence() with the Verilog lexing of FormatTokenLexer.cpp
// (265-346), by kind; precedence_at() adds the `<=` that assigns.
inline int precedence_of(TK kind) {
    switch (kind) {
    case TK::Comma:
        return kComma; // OperatorPrecedence.cpp: tok::comma
    case TK::Question:
        return kConditional; // OperatorPrecedence.cpp: tok::question
    case TK::LessThanEquals:
        return kRelational; // precedence_at() makes the one that assigns an assignment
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

// With context: a `<=` that is its item's assignment (NonblockingAssign, or
// a PrefixOperator `<=`, which still assigns) is an assignment, any other
// (RelationalLessEqual) compares -- TokenAnnotator.cpp:2514-2519, where a
// Verilog `<=` assigns at the line's own level when no assignment came first.
// A `?` is a conditional's only with its TernaryQuestion role.
inline int precedence_at(const TokenStream& t, size_t i) {
    if (t[i].lex.kind == TK::LessThanEquals)
        return role_of(t[i]) == TokenRole::RelationalLessEqual ? kRelational : kAssignment;
    if (t[i].lex.kind == TK::Question) // a digit of `4'b1?0` is no operator
        return role_of(t[i]) == TokenRole::TernaryQuestion ? kConditional : kUnknown;
    return precedence_of(t[i].lex.kind);
}

// The index of this `<<` among the shift operators before it in its operand
// (clang OperatorIndex).  clang's ExpressionParser::parse(Precedence)
// (TokenAnnotator.cpp, class ExpressionParser) numbers the operators of one
// precedence level within one call, and returns at "an operator with lower
// precedence" -- so a `,`, a conditional's `?`/`:`, `&&`, `||`, a comparison,
// an assignment or a for header's `;` starts the count again, and in
// `f(a) << b, g(c) << d` the second `<<` is index 0.  Counted forward over
// the tokens at the `<<`'s own bracket level, from the later of its item's
// first token and its enclosing bracket (facts).
inline int shift_operator_index(const TokenStream& t, size_t i) {
    const SyntaxFacts& s = t[i].immutable.syntax;
    size_t j = s.item_first == npos ? 0 : s.item_first;
    if (s.enclosing_open != npos && s.enclosing_open > j)
        j = s.enclosing_open; // itself at the level outside: skipped below
    int n = 0;
    for (; j < i; ++j) {
        const Tok& x = t[j];
        if (x.immutable.syntax.enclosing_open != s.enclosing_open || is_comment_tok(x))
            continue;
        const int level = is_conditional(x) ? kConditional : precedence_at(t, j);
        if (level == kShift)
            ++n;
        else if ((level != kUnknown && level < kShift) || x.lex.kind == TK::Semicolon)
            n = 0;
    }
    return n;
}

} // namespace line_breaker_detail

// clang-format prec::Level of a binary operator token, 0 if `kind` is none.
// `,`, `?` and the assignments are included as clang's getPrecedence() has
// them (Comma 1, Conditional 3, Assignment 2).  `<=` is reported as
// Relational: whether it assigns is its TokenRole, which split_penalty()
// reads.
inline int binary_precedence(TK kind) {
    return line_breaker_detail::precedence_of(kind);
}

// Cost of a line break before `tokens[right]`: TokenAnnotator::splitPenalty.
// `tokens` is a stream SyntaxPass has run on.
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
    if (lk == TK::Equals && within_for_header(tokens, left)) // 4638: for-loop `=`
        return 4;
    // 4665: `(` after kw_for or isIf().
    if (role_of(L) == TokenRole::ForHeaderOpen || role_of(L) == TokenRole::IfHeaderOpen)
        return 1000;
    if (rk == TK::CloseBrace) // 4671
        return 1;
    if (lk == TK::Equals && (rk == TK::OpenBrace || rk == TK::ApostropheOpenBrace)) // 4581
        return 160;
    if (is_open_scope(lk)) // 4675: ParameterCount > 1 ? 19 (Format.cpp:2105) : 19
        return BreakCost::kBeforeFirstCallParameter;
    if (binds_as_prefix(L)) // 4693
        return 60;
    if (lk == TK::Comma) // 4704
        return BreakCost::kComma;
    if (rk == TK::LeftShift || rk == TK::TripleLeftShift) { // 4710: breaking at a << is cheap
        if (lk != TK::CloseParenthesis || shift_operator_index(tokens, right) > 0)
            return 2;
        return 1;
    }
    if (is_conditional(L)) // 4722 TT_ConditionalExpr
        return BreakCost::kConditional;
    int level = precedence_at(tokens, left); // 4724 Left.getPrecedence()
    if (level == kUnknown)
        level = is_conditional(R) ? kConditional : precedence_at(tokens, right);
    if (level == kAssignment) // 4728 PenaltyBreakAssignment
        return BreakCost::kAssignment;
    if (level != kUnknown)
        return level;
    return BreakCost::kOther; // 4732
}

} // namespace svfmt
