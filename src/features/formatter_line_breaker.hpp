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

#include "formatter_breaks.hpp"
#include "formatter_token.hpp"
#include <algorithm>
#include <deque>
#include <functional>
#include <optional>
#include <queue>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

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
    // UnwrappedLineFormatter.cpp: the analyzer's cut-off, past which it
    // compares states without their stack (IgnoreStackForComparison)
    static constexpr int kMaxStates = 10000;
    // Past it, the states examined at each token, the cheapest first.
    // clang-format has no such bound (it stops at 25 million states).
    // With 8, more large statements get a longer line than the full search
    // gives them; with 128 the search examines about four times the states on deep nests.
    static constexpr int kMaxStatesAtToken = 32;
    // Format.cpp: LLVMStyle.ContinuationIndentWidth is 4
    static constexpr int kContinuationIndent = 4;
    // ContinuationIndenter::addTokenOnNewLine: the first line break in a
    // paren state (a bracket or an operator's expression) costs 15 more, so
    // the breaks of one layout keep to few levels.
    static constexpr int kFirstBreakOnLevel = 15;
    // TokenAnnotator::calculateFormattingInformation: a break's penalty adds
    // 20 per binding strength of the token after it -- 1 at the line's own
    // level, +1 per `(` / `{` around it, +10 per `[` (an array subscript).
    static constexpr int kPerBindingStrength = 20;
    static constexpr int kSubscriptBinding = 10;
};

namespace line_breaker_detail {

// clang/include/clang/Basic/OperatorPrecedence.h prec::Level.
enum Prec {
    kUnknown = 0, kComma = 1, kAssignment = 2, kConditional = 3, kLogicalOr = 4, kLogicalAnd = 5,
    kInclusiveOr = 6, kExclusiveOr = 7, kAnd = 8, kEquality = 9, kRelational = 10, kSpaceship = 11,
    kShift = 12, kAdditive = 13, kMultiplicative = 14, kPointerToMember = 15
};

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

inline bool is_conditional(const Tok& t) { return svfmt::is_conditional(role_of(t)); }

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
// A `?` is a conditional's only with its TernaryQuestion role.  The `or` or `,`
// between two events binds looser than any operator in one.
inline int precedence_at(const TokenStream& t, size_t i) {
    if (role_of(t[i]) == TokenRole::EventSeparator)
        return kComma;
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
        if (x.immutable.syntax.enclosing_open != s.enclosing_open || is_comment(x))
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
    if (is_comment(L)) // 4587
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

// ---------------------------------------------------------------------------
// The search: clang-format's UnwrappedLineFormatter::analyzeSolutionSpace
// over one segment -- a statement whose lines WrapPass's fixed breaks
// (comments, directives, statement ends, macro rules, the lists that must
// break) and the user's kept breaks leave, or a line past the limit.  Each
// state places the next token on the line or after a break; the cheapest
// complete state is the layout.  The segment's lists (ListCandidate) are the
// search's to keep on their line or break one item per line in their
// layout: each opener of a list that may break adds both states.  The state's
// stack (LevelStack) and the columns breaks take are ContinuationIndenter's, for the tokens SV has.
// ---------------------------------------------------------------------------

// What a token takes on its lines and the gap before it on a shared line, as
// WrapPass measures (LineGeometry: display columns, unaligned).
struct LineMeasure {
    std::function<TokenExtent(size_t)> extent;
    std::function<int(size_t)> gap;
};
enum class ListChoice : uint8_t { Free, MustBreak, MustNotBreak };
// How the search lays a list out: kept on its line (Whole), broken one item
// per line in its kind's layout (Broken), or -- a hanging list, clang-format's
// AlignAfterOpenBracket: Align -- broken right after its opener, the items
// on the next line at its ContinuationIndent, all on that line
// (OpenPacked: AllowAllArgumentsOnNextLine) or one per line (OpenEach:
// BinPackArguments: false), the closer after the last item.
enum class ListLayout : uint8_t { Whole, Broken, OpenPacked, OpenEach };

// The layouts in the order a list tries them (first_layout()).
inline constexpr ListLayout kListLayouts[] = {ListLayout::Whole, ListLayout::Broken, ListLayout::OpenPacked,
                                              ListLayout::OpenEach};

// A bracketed list the search lays out (WrapPass's classify_list()): kept
// on its line, or broken one item per line in `broken_kind`'s layout.  A
// MustBreak list is broken already (its lines are fixed starts); a Free one
// the search may break.  How a broken list's lines stand, as
// list_indent_rule() places them: `line_starts` are the tokens that then
// start a line (each item's line, and the `)` for a block list); a hanging
// list's items line up after the bracket, a block list's at `item_offset`
// past `anchor`'s column (npos: the indent of the opener's line), its `)`
// at that column.  `first_item`: a hanging list's first item, the line the
// layouts broken after the opener start.
struct ListCandidate {
    size_t open;
    size_t close;
    WrapListKind broken_kind;
    ListChoice choice;
    bool block{false};
    size_t anchor{npos};
    int item_offset{0};
    std::vector<size_t> line_starts{};
    size_t first_item{npos};
};
// Tokens [first, end).
struct TokenRange {
    size_t first;
    size_t end;
};
// Tokens [first, last]; `first` starts a line at column `indent`.  A
// statement whose lines a fixed break ends (a trailing `//` comment, a kept
// macro break, a directive) is one segment: `fixed_starts` are the tokens
// in it that start a line whatever the search does -- breaks it must take,
// whose lines take the column a break there would -- and `skipped` the
// tokens it does not place (a directive's own lines, a broken block's body),
// in order.
struct Segment {
    size_t first;
    size_t last;
    int indent;
    std::vector<size_t> fixed_starts{};
    std::vector<TokenRange> skipped{};
};
// A token the plan places: the column after it, and whether it starts a line.
struct PlacedToken {
    size_t index;
    int column_after;
    bool starts_line;
};
struct BreakPlan {
    std::vector<size_t> break_after;                // tokens that end a line
    std::vector<size_t> expanded_lists;             // `open` of each list laid out broken
    std::vector<ListLayout> expanded_layouts;       // ... and how (parallel to expanded_lists)
    std::vector<std::pair<size_t, size_t>> anchors; // line-start token -> token it lines up with
    std::vector<std::pair<size_t, int>> indents;    // line-start token -> its column
    std::vector<std::pair<size_t, int>> pads;       // token -> extra spaces before it (nested ternary)
    std::vector<PlacedToken> placed;                // each token placed, in order
    long long cost{0};
    bool state_limit{false}; // the search passed BreakCost::kMaxStates
};

namespace line_breaker_detail {

// FormatToken.h: the levels ExpressionParser recurses to past the binary
// operators.
constexpr int kUnaryLevel = 16;          // PrecedenceUnaryOperator: PointerToMember + 1
constexpr int kArrowAndPeriodLevel = 17; // PrecedenceArrowAndPeriod
// getCurrentPrecedence() of a token that is no operator.
constexpr int kOperand = -1;

inline bool opens_bracket(TK k) { return is_open_scope(k); }

// getCurrentPrecedence() of t[i], a code token: a binary operator's level,
// kConditional for a ternary's `?` and `:`, kUnknown for what ends an
// expression on the line (`;`, a label's or case item's `:`), kOperand for
// anything else.
inline int operator_level_at(const TokenStream& t, size_t i) {
    const Tok& x = t[i];
    if (is_conditional(x))
        return kConditional;
    // TokenAnnotator.cpp (getCurrentPrecedence): `;` and, in Verilog, a
    // colon that is no ternary's end an expression.
    if (x.lex.kind == TK::Semicolon || x.lex.kind == TK::Colon)
        return kUnknown;
    // verilogGroupDecl() starts a continuous assignment's group after
    // `assign`: the target, not the keyword, is the expression's start.
    if (x.lex.kind == TK::AssignKeyword)
        return kUnknown;
    // Nor is a case item's `default`, which ends its labels when no colon
    // follows (`default x = 0;`): the statement starts after it.
    if (x.lex.kind == TK::DefaultKeyword && x.immutable.syntax.item_kind == ItemKind::CaseItem)
        return kUnknown;
    // The `<<` of a stream concatenation is spelled like a shift and is none.
    if (role_of(x) == TokenRole::PrefixOperator || role_of(x) == TokenRole::StreamOperator)
        return kOperand;
    const int level = precedence_at(t, i);
    return level == kUnknown ? kOperand : level;
}

// A `,` between two labels of a case item (`A, B: x = 1;`): in the item's
// CaseItem part, at the level of the item's first token -- not one inside a
// label's own brackets.
inline bool separates_case_labels(const TokenStream& t, size_t i) {
    const SyntaxFacts& s = t[i].immutable.syntax;
    return t[i].lex.kind == TK::Comma && s.item_kind == ItemKind::CaseItem && s.item_first != npos &&
           s.enclosing_open == t[s.item_first].immutable.syntax.enclosing_open;
}

// The line `i` starts is an item's first, a member's, or a case item's label's:
// each label stands at the item's column, as the first does, and its later
// lines continue it the same way (`A, // c` / `B &` / `    C: x = 1;`).
inline bool starts_item_or_label(const TokenStream& t, size_t i) {
    const SyntaxFacts& s = t[i].immutable.syntax;
    if (s.starts_item || s.member_kind != ItemKind::None)
        return true;
    const size_t prev = layout_prev(t, i);
    return prev != npos && separates_case_labels(t, prev);
}

// On an item's first token: the item owns a block or a brace-less statement
// body (`if (c)`, a loop, `case (s)`), which starts a line of its own -- not
// an assertion's action, which stands at the assertion's level.
inline bool owns_statement_body(const Tok& first) {
    const ItemBody body = first.immutable.syntax.item_body;
    return body == ItemBody::Block || body == ItemBody::BraceLess;
}

// clang's TT_BinaryOperator for a token of getCurrentPrecedence() `level`:
// an assignment or any binary operator above it, and the operators Verilog
// lexing forces to prec::Comma (`|->`, `|=>`, `*>`, `=>`;
// FormatTokenLexer.cpp:316-330) -- a break goes after any of them.  Not a
// `,` nor a conditional's `?`/`:`.  What parts two events is one, an `or` or a
// `,`: our choice, clang-format does not break `@(posedge a or posedge b)`.
inline bool is_binary_level(const Tok& x, int level) {
    if (is_conditional(x))
        return false;
    return level >= kAssignment ||
           (level == kComma && (x.lex.kind != TK::Comma || role_of(x) == TokenRole::EventSeparator));
}

// The macro arguments `open` opens, around t[i], are no call's: they hold
// statements (SyntaxPass's holds_statements: `` `M(case (s) 1: a = 1; ...)
// ``, a constraint block), which the parser does not split into items, or
// are a whitespace-sensitive macro's, which MacroPass froze
// (suppress_wrapping on every token inside).
// No break inside them is the search's.  Any other macro's arguments are a
// call's (BracketKind::ArgList) and break as a call's do.
inline bool kept_macro_arguments(const TokenStream& t, size_t open, size_t i) {
    return role_of(t[open]) == TokenRole::MacroArguments &&
           (t[open].immutable.syntax.holds_statements || t[i].mutable_.macro.suppress_wrapping);
}
inline bool in_kept_macro_arguments(const TokenStream& t, size_t i) {
    for (size_t o = t[i].immutable.syntax.enclosing_open; o != npos; o = t[o].immutable.syntax.enclosing_open)
        if (kept_macro_arguments(t, o, i))
            return true;
    return false;
}

// A bracket whose insides the search breaks as any expression's: parentheses
// that group an expression (Grouping), a control header's -- `if (`,
// `while (`, `for (`, `repeat (`, `wait (`, `case (` -- whose condition
// breaks as clang-format breaks an `if (` condition (its lines after the
// `(`), and a select or dimension's `[` (clang breaks inside a subscript at
// its binding strength).  A list's insides break as the list does
// (ListCandidate).
inline bool breaks_inside(const Tok& open) {
    const BracketKind k = open.immutable.syntax.bracket;
    return k == BracketKind::Grouping || k == BracketKind::ControlHeader ||
           k == BracketKind::EventList || k == BracketKind::Dimension;
}

// The segment's tokens by position (0 = Segment::first, skipped tokens
// left out), and the facts of each the search reads, read once.
class SegmentTokens {
public:
    SegmentTokens(const TokenStream& t, const LineMeasure& m, const Segment& seg) : t_(t) {
        read(m, seg);
    }

    size_t size() const { return n_; }
    size_t index(size_t p) const { return idx_[p]; }
    const Tok& tok(size_t p) const { return t_[idx_[p]]; }
    // The position starts a line whatever the search does.
    bool fixed_start(size_t p) const { return fixed_[p]; }
    TK kind(size_t p) const { return tok(p).lex.kind; }
    TokenRole role(size_t p) const { return role_of(tok(p)); }
    bool comment(size_t p) const { return is_comment(tok(p)); }
    bool line_comment(size_t p) const { return is_line_comment(tok(p)); }
    const TokenExtent& extent(size_t p) const { return extent_[p]; }
    int width(size_t p) const { return extent_[p].first; }
    int gap(size_t p) const { return gap_[p]; }
    size_t code_before(size_t p) const { return code_before_[p]; }
    // The line ends between the comment `p` and the code after it.
    bool ends_before_code(size_t p) const { return ends_before_code_[p]; }
    size_t code_after(size_t p) const { return code_after_[p]; }
    // ExpressionParser's getCurrentPrecedence(): a binary operator's level,
    // kConditional for a ternary's `?` and `:`, 0 for what ends an
    // expression on the line (`;`, a label's or case item's `:`), kOperand
    // for anything else.
    int level(size_t p) const { return level_[p]; }
    bool question(size_t p) const { return p != npos && role(p) == TokenRole::TernaryQuestion; }
    bool ternary_colon(size_t p) const { return p != npos && role(p) == TokenRole::TernaryColon; }
    bool conditional(size_t p) const { return p != npos && is_conditional(tok(p)); }
    // clang's TT_BinaryOperator: assignments and `|->` included, `,` and
    // `?:` not.
    bool binary(size_t p) const { return p != npos && !comment(p) && is_binary_level(tok(p), level_[p]); }
    bool comma(size_t p) const { return p != npos && kind(p) == TK::Comma; }
    bool opens(size_t p) const { return p != npos && opens_bracket(kind(p)); }
    bool closes(size_t p) const {
        return p != npos && closes_bracket(kind(p)) && tok(p).immutable.syntax.matching_token != npos;
    }
    // The position of a bracket's closer inside the segment, else npos.
    size_t closer(size_t p) const {
        const size_t c = tok(p).immutable.syntax.matching_token;
        return c == npos ? npos : position(c);
    }
    // The position of token `k`, npos when the segment does not place it.
    size_t position(size_t k) const {
        const auto after =
            std::upper_bound(placed_.begin(), placed_.end(), k,
                             [](size_t key, const Placed& run) { return key < run.first; });
        if (after == placed_.begin())
            return npos;
        const Placed& run = *(after - 1);
        const size_t p = run.position + (k - run.first);
        return p < (after == placed_.end() ? n_ : after->position) ? p : npos;
    }
    // The column position `p` prints at on a line that starts with `first` at `column`.
    int column_on_line(size_t first, int column, size_t p) const {
        const size_t comment = spans_before_[p]; // the text before it is on other lines
        if (comment == npos || comment < first)
            return column + offset_[p] - offset_[first];
        return extent_[comment].move.from(column_on_line(first, column, comment)) +
               offset_[p] - offset_[comment] - width(comment);
    }

private:
    // Reads the segment's positions and their facts, in order.
    void read(const LineMeasure& m, const Segment& seg) {
        auto place = [&](size_t first, size_t end) {
            if (first < end)
                placed_.push_back({first, idx_.size()});
            for (size_t k = first; k < end; ++k)
                idx_.push_back(k);
        };
        size_t next = seg.first;
        for (const TokenRange& out : seg.skipped) {
            place(next, out.first);
            next = out.end;
        }
        place(next, seg.last + 1);
        n_ = idx_.size();
        fixed_.assign(n_, false);
        for (const size_t k : seg.fixed_starts)
            if (const size_t p = position(k); p != npos && p > 0)
                fixed_[p] = true;
        extent_.resize(n_);
        gap_.assign(n_, 0);
        level_.assign(n_, kOperand);
        code_before_.assign(n_, npos);
        code_after_.assign(n_, npos);
        offset_.assign(n_, 0);
        spans_before_.assign(n_, npos);
        size_t last_spanning = npos;
        size_t last_code = npos;
        for (size_t p = 0; p < n_; ++p) {
            const Tok& x = tok(p);
            extent_[p] = m.extent(index(p));
            if (p > 0) {
                gap_[p] = m.gap(index(p));
                offset_[p] = offset_[p - 1] + width(p - 1) + gap_[p];
            }
            spans_before_[p] = last_spanning;
            if (extent_[p].spans_lines)
                last_spanning = p;
            code_before_[p] = last_code;
            if (!is_comment(x)) {
                level_[p] = operator_level(p);
                last_code = p;
            }
        }
        ends_before_code_.assign(n_, false);
        size_t after = npos;
        bool ends = true; // a line starts at `after` or at a comment before it
        for (size_t q = n_; q-- > 0;) {
            code_after_[q] = after;
            ends_before_code_[q] = ends;
            ends = fixed_[q] || (ends && is_comment(tok(q)));
            if (!is_comment(tok(q)))
                after = q;
        }
    }

    int operator_level(size_t p) const { return operator_level_at(t_, index(p)); }

    // Tokens in a row the segment places: the first one and its position.
    struct Placed {
        size_t first;
        size_t position;
    };

    const TokenStream& t_;
    size_t n_{0};
    std::vector<size_t> idx_; // position -> token index
    std::vector<Placed> placed_; // the rows between what the segment skips, in order
    std::vector<bool> fixed_;
    std::vector<TokenExtent> extent_;
    std::vector<int> gap_;
    std::vector<int> offset_; // the widths and gaps before each position
    std::vector<size_t> spans_before_; // the last token spanning lines before each position, npos: none
    std::vector<int> level_;
    std::vector<size_t> code_before_;
    std::vector<size_t> code_after_;
    std::vector<bool> ends_before_code_;
};

// clang's ExpressionParser: the fake parentheses around each binary
// expression and conditional of the segment, by precedence.  A token's
// `lparens` are innermost first, as clang's FakeLParens.
class ExpressionShape {
public:
    explicit ExpressionShape(const SegmentTokens& s) : s_(s) {
        const size_t n = s.size();
        lparens.resize(n);
        rparens.assign(n, 0);
        ends_binary.assign(n, false);
        operator_index.assign(n, 0);
        next_operator.assign(n, false);
        question_of_colon.assign(n, npos);
        colon_of_question.assign(n, npos);
        question_of_start.assign(n, npos);
        cur_ = first_code();
        // A closer whose opener is before the segment ends every level; the
        // tokens after it parse on.
        while (cur_ < n) {
            parse(kUnknown);
            if (cur_ < n)
                advance();
        }
    }

    std::vector<std::vector<int>> lparens;
    std::vector<int> rparens;
    std::vector<bool> ends_binary; // EndsBinaryExpression: ends a fake paren above kUnknown
    std::vector<int> operator_index;
    std::vector<bool> next_operator;
    std::vector<size_t> question_of_colon;
    std::vector<size_t> colon_of_question;
    std::vector<size_t> question_of_start; // a conditional's first token -> its `?`

    // The token starts a conditional as its outermost expression
    // (`FakeLParens.back() == prec::Conditional`).
    bool starts_conditional(size_t p) const {
        return p != npos && !lparens[p].empty() && lparens[p].back() == kConditional;
    }

private:
    size_t first_code() const {
        size_t p = 0;
        while (p < s_.size() && s_.comment(p))
            p = s_.code_after(p) == npos ? s_.size() : s_.code_after(p);
        return p;
    }
    // At the segment's end it stays there: a bracket the segment opens but
    // does not close ends the parse at the end, not past it.
    void advance() {
        if (at_end())
            return;
        prev_ = cur_;
        cur_ = s_.code_after(cur_) == npos ? s_.size() : s_.code_after(cur_);
    }
    bool at_end() const { return cur_ >= s_.size(); }

    void add_fake_paren(size_t start, int level) {
        lparens[start].push_back(level);
        if (prev_ != npos) {
            ++rparens[prev_];
            if (level > kUnknown)
                ends_binary[prev_] = true;
        }
    }

    // An expression being parsed.  clang's parse() and
    // parseConditionalExpr() call themselves for what they hold; the input
    // sets how deep that goes, so the expressions open around the current
    // token are kept here, not on the call stack.
    struct Expression {
        int level;
        // Where it goes on once the expression it asked for is parsed.
        enum class At : uint8_t { Start, Operand, Bracket, Question, Colon, End } at{At::Start};
        size_t start{npos};
        size_t latest{npos}; // the last operator at `level`; a conditional's `?`
        int index{0};
    };

    void parse(int level) {
        std::vector<Expression> open{{level}};
        while (!open.empty()) {
            if (const std::optional<int> inner = go_on(open.back()))
                open.push_back({*inner});
            else
                open.pop_back();
        }
    }

    // Parses `e` up to the next expression inside it, whose level it
    // returns; nullopt when `e` is done.
    std::optional<int> go_on(Expression& e) {
        using At = Expression::At;
        if (e.at == At::Start) {
            while (!at_end() && s_.kind(cur_) == TK::ReturnKeyword)
                advance();
            if (at_end() || e.level > kArrowAndPeriodLevel)
                return std::nullopt;
            e.start = cur_;
            e.at = e.level == kConditional ? At::Question : At::Operand;
            return e.level + 1;
        }
        if (e.level == kConditional)
            return go_on_conditional(e);
        if (at_end())
            return end(e);
        if (e.at == At::Bracket) {
            if (!s_.closes(cur_)) {
                advance();
                return kUnknown;
            }
        } else {
            const int current = s_.level(cur_);
            if (s_.closes(cur_) || (current != kOperand && current < e.level) ||
                (current == kConditional && e.level == kAssignment && s_.ternary_colon(cur_)))
                return end(e);
            if (s_.opens(cur_)) {
                e.at = At::Bracket;
                advance();
                return kUnknown;
            }
            if (current == e.level) {
                if (e.latest != npos)
                    next_operator[e.latest] = true;
                e.latest = cur_;
                operator_index[cur_] = e.index;
                ++e.index;
            }
        }
        advance();
        if (at_end())
            return end(e);
        e.at = At::Operand;
        return e.level + 1;
    }

    std::nullopt_t end(const Expression& e) {
        if (e.latest != npos && (!at_end() || e.level > kUnknown))
            add_fake_paren(e.start, e.level);
        return std::nullopt;
    }

    std::optional<int> go_on_conditional(Expression& e) {
        using At = Expression::At;
        if (e.at == At::Question) {
            if (at_end() || !s_.question(cur_))
                return std::nullopt;
            e.latest = cur_;
            e.at = At::Colon;
        } else if (e.at == At::Colon) {
            if (at_end() || !s_.ternary_colon(cur_))
                return std::nullopt;
            question_of_colon[cur_] = e.latest;
            colon_of_question[e.latest] = cur_;
            question_of_start[e.start] = e.latest;
            e.at = At::End;
        } else {
            add_fake_paren(e.start, kConditional);
            return std::nullopt;
        }
        advance();
        return kAssignment;
    }

    const SegmentTokens& s_;
    size_t cur_{0};
    size_t prev_{npos};
};

// ContinuationIndenter's ParenState, the fields SV's tokens reach: one per
// bracket opened in the segment and per fake parenthesis entered.
struct ParenState {
    int indent{0};
    size_t anchor{npos};       // the token whose column `indent` was measured from
    int last_space{0};         // LastSpace: where this level's last line, or its last operand on it, starts
    size_t last_space_anchor{npos}; // the token there
    int question_column{-1};   // QuestionColumn: where this level's `?` printed
    size_t question_token{npos};
    int precedence{-1};        // a fake parenthesis's level; -1 for the line or a bracket
    size_t close{npos};        // a bracket's closer (position); npos for any other
    bool bracket{false};
    bool contains_line_break{false};
    bool break_before_parameter{false};
    bool no_line_break{false};
    bool no_line_break_in_operand{false};
    bool chained_conditional{false};
    // A list's bracket (index into the search's lists), and whether this
    // layout breaks it one item per line.  A broken block list's items
    // stand at `indent`, its `)` at `close_column`.
    int list{-1};
    bool expanded{false};
    ListLayout layout{ListLayout::Whole};
    int close_column{-1};

    auto key() const {
        return std::make_tuple(indent, anchor, last_space, last_space_anchor, question_column,
                               question_token, precedence, close, bracket, contains_line_break,
                               break_before_parameter, no_line_break, no_line_break_in_operand,
                               chained_conditional, list, expanded, layout, close_column);
    }
};

inline size_t hash_mix(size_t seed, size_t value) {
    return seed ^ (0x9e3779b97f4a7c15ull + value + (seed << 6) + (seed >> 2));
}
template <class... T>
size_t hash_of(const std::tuple<T...>& values) {
    size_t seed = 0;
    std::apply([&](const auto&... v) { ((seed = hash_mix(seed, std::hash<std::decay_t<decltype(v)>>{}(v))), ...); },
               values);
    return seed;
}

// A level below the top of a state's stack, and the levels below it.  Never
// changed once made, and one object for all the states that have the same
// levels there (LevelPool), so a state is a few words however deep it is
// nested, and two states' stacks are equal when their tops are and they stand
// on one object.
struct StackLevel {
    ParenState state;
    StackLevel* below{nullptr};
    size_t next_break{0};        // next_break_of()
    StackLevel* broken{nullptr}; // LevelPool::broken(), once it was asked for
};

// Where a line in the level `state`, on the levels `below`, may break next: 0
// where it may in this level, else the closer after which it may (npos if
// after none).  An approximation: an operand's level (a fake parenthesis) has
// no closer, so npos also stands for "after this operand", and two states
// whose operands end at different tokens are not told apart.
inline size_t next_break_of(const ParenState& state, const StackLevel* below) {
    if (!state.no_line_break)
        return 0;
    if (!below)
        return npos;
    return below->next_break == 0 ? state.close : below->next_break;
}

class LevelPool {
public:
    StackLevel* level(const ParenState& state, StackLevel* below) {
        levels_.push_back({state, below, next_break_of(state, below)});
        const auto [found, added] = known_.insert(&levels_.back());
        if (!added)
            levels_.pop_back();
        return *found;
    }

    // The same levels with a break inside each (break_before_parameter).
    StackLevel* broken(StackLevel* top) {
        std::vector<StackLevel*> open;
        StackLevel* made = nullptr;
        for (StackLevel* l = top; l; l = l->below) {
            if (l->broken) {
                made = l->broken;
                break;
            }
            open.push_back(l);
        }
        for (auto l = open.rbegin(); l != open.rend(); ++l) {
            ParenState state = (*l)->state;
            state.break_before_parameter = true;
            made = level(state, made);
            (*l)->broken = made;
            made->broken = made;
        }
        return made;
    }

private:
    struct Hash {
        size_t operator()(const StackLevel* l) const {
            return hash_mix(hash_of(l->state.key()), std::hash<const StackLevel*>{}(l->below));
        }
    };
    struct Equal {
        bool operator()(const StackLevel* a, const StackLevel* b) const {
            return a->below == b->below && a->state.key() == b->state.key();
        }
    };
    std::deque<StackLevel> levels_; // stable addresses
    std::unordered_set<StackLevel*, Hash, Equal> known_;
};

// The levels a state is in: the top one its own, those below it shared.
struct LevelStack {
    ParenState top;
    StackLevel* below{nullptr};

    void push(LevelPool& pool, const ParenState& level) {
        below = pool.level(top, below);
        top = level;
    }
    void pop() {
        top = below->state;
        below = below->below;
    }
    // The innermost level `is` holds for, else null.
    template <class Is>
    const ParenState* find(Is is) const {
        if (is(top))
            return &top;
        for (const StackLevel* l = below; l; l = l->below)
            if (is(l->state))
                return &l->state;
        return nullptr;
    }
};

struct LineState {
    size_t next{0}; // position of the next token to place
    int column{0};
    int line_column{0}; // where the line the next token goes on started
    size_t line_first{0}; // the position that line starts with
    LevelStack stack;
};

// The states a search examined, each once: the first is the cheapest.  Past
// the search's cut-off, as in clang-format, two states are the same without
// having the same levels (LineState::IgnoreStackForComparison).  They must be
// at one token and column of one line, and what they may still do must be the
// same: the layout of the innermost list, which this search chooses at the
// opener, and where the line may break next.  Without the second a cheap state
// that can break nowhere would stand for a dearer one that can.
class ExaminedStates {
public:
    explicit ExaminedStates(size_t positions) : at_token_(positions, 0) {}

    // Whether `st` is new, and to be examined.
    bool add(const LineState& st) {
        if (!cut_off_)
            return whole_.insert(key(st)).second;
        int& count = at_token_[st.next];
        if (count == BreakCost::kMaxStatesAtToken || !places_.insert(place(st)).second)
            return false;
        ++count;
        return true;
    }
    void cut_off() {
        cut_off_ = true;
        for (const Key& k : whole_)
            places_.insert(std::get<0>(k));
        whole_.clear();
    }

private:
    using Place = std::tuple<size_t, int, int, size_t, ListLayout, size_t>;
    using Key = std::tuple<Place, ParenState, const StackLevel*>;
    static Place place(const LineState& st) {
        return {st.next, st.column, st.line_column, st.line_first, st.stack.top.layout,
                next_break_of(st.stack.top, st.stack.below)};
    }
    static Key key(const LineState& st) { return {place(st), st.stack.top, st.stack.below}; }
    struct Hash {
        size_t operator()(const Place& p) const { return hash_of(p); }
        size_t operator()(const Key& k) const {
            return hash_mix(hash_mix(hash_of(std::get<0>(k)), hash_of(std::get<1>(k).key())),
                            std::hash<const StackLevel*>{}(std::get<2>(k)));
        }
    };
    struct Equal {
        bool operator()(const Key& a, const Key& b) const {
            return std::get<0>(a) == std::get<0>(b) && std::get<2>(a) == std::get<2>(b) &&
                   std::get<1>(a).key() == std::get<1>(b).key();
        }
    };
    bool cut_off_{false};
    std::unordered_set<Key, Hash, Equal> whole_;
    std::unordered_set<Place, Hash> places_;
    std::vector<int> at_token_; // position of the next token: the states examined there past the cut-off
};

class SegmentSearch {
public:
    SegmentSearch(const TokenStream& t, const FormatOptions& opts, const LineMeasure& m, const Segment& seg,
                  const std::vector<ListCandidate>& lists)
        : t_(t), s_(t, m, seg), shape_(s_), seg_(seg), lists_(lists), limit_(opts.line_limit()),
          has_limit_(opts.has_line_limit()), indent_size_(opts.indent_size),
          starts_item_(starts_item_or_label(t, seg.first)) {
        read_lists();
        mark_candidates();
    }

    BreakPlan solve() {
        // A fixed break inside a bracket the search does not break in (a
        // gate's terminals, `@(` / `` `ifdef `` / ...): its line is not the
        // search's to place.
        for (size_t p = 0; p < s_.size(); ++p)
            if (s_.fixed_start(p) && !brackets_allow_break(p, structural_open(p)))
                return {};
        struct Node {
            LineState state;
            long long penalty;
            size_t parent;
            bool newline;
            int line_column;
            size_t line_anchor;
            int expanded_list; // the list this step laid out broken, else -1
            ListLayout expanded_layout;
        };
        std::deque<Node> nodes; // no copy of all of them when it grows
        using Item = std::tuple<long long, long long, size_t>; // penalty, count (clang's tie break), node
        std::priority_queue<Item, std::vector<Item>, std::greater<Item>> queue;
        long long count = 0;

        auto enqueue = [&](Node&& node) {
            ++count;
            queue.emplace(node.penalty, count, nodes.size());
            nodes.push_back(std::move(node));
        };
        // A list's opener: its first layout the fixed breaks allow (kept
        // whole if they do), and each other one, where the list may break.
        // On a tie the first stays (enqueued first).
        auto place = [&](Node&& node) {
            const size_t placed = node.state.next - 1;
            const int c = list_at_[placed];
            std::vector<Node> others;
            if (c >= 0 && node.state.stack.top.list == c) {
                const ListLayout first = node.state.stack.top.layout;
                if (first != ListLayout::Whole) {
                    node.expanded_list = c; // forced: a fixed break inside
                    node.expanded_layout = first;
                }
                if (forced_[static_cast<size_t>(c)] || may_expand(node.state))
                    for (const ListLayout layout : kListLayouts) {
                        if (layout == ListLayout::Whole || layout == first ||
                            !layout_allowed(static_cast<size_t>(c), layout))
                            continue;
                        Node other = node;
                        lay_out_list(other.state, placed, layout);
                        other.expanded_list = c;
                        other.expanded_layout = layout;
                        others.push_back(std::move(other));
                    }
            }
            enqueue(std::move(node));
            for (Node& other : others)
                enqueue(std::move(other));
        };

        LineState start;
        start.column = seg_.indent;
        start.line_column = seg_.indent;
        start.stack.top = ParenState{seg_.indent};
        start.stack.top.last_space = seg_.indent;
        const long long first = advance(start);
        place({start, first, npos, false, 0, npos, -1, ListLayout::Whole});

        auto push = [&](size_t from, bool newline) {
            Node child{nodes[from].state, nodes[from].penalty, from, newline, 0, npos, -1, ListLayout::Whole};
            if (newline) {
                const auto [column, anchor] = new_line_column(child.state);
                child.line_column = column;
                child.line_anchor = anchor;
                child.penalty += on_new_line(child.state, column);
            } else {
                on_current_line(child.state);
            }
            child.penalty += advance(child.state);
            place(std::move(child));
        };

        ExaminedStates examined(s_.size());
        size_t done = npos;
        int expanded = 0;
        while (!queue.empty()) {
            const size_t id = std::get<2>(queue.top());
            if (nodes[id].state.next >= s_.size()) {
                done = id;
                break;
            }
            queue.pop();
            if (!examined.add(nodes[id].state))
                continue; // examined already, at a lower penalty
            if (++expanded == BreakCost::kMaxStates)
                examined.cut_off();
            const bool must = must_break(nodes[id].state);
            const bool can = can_break(nodes[id].state);
            if (!must)
                push(id, false);
            if (can)
                push(id, true);
        }
        BreakPlan plan;
        if (done == npos)
            return plan; // no layout honours the rules: leave the line as it is
        plan.cost = nodes[done].penalty;
        plan.state_limit = expanded >= BreakCost::kMaxStates;
        std::vector<int> line_column(s_.size(), -1);
        for (size_t id = done; id != npos; id = nodes[id].parent) {
            {
                const size_t at = nodes[id].parent == npos ? 0 : nodes[nodes[id].parent].state.next;
                plan.placed.push_back({s_.index(at), nodes[id].state.column, nodes[id].newline || at == 0});
            }
            if (nodes[id].expanded_list >= 0) {
                plan.expanded_lists.push_back(lists_[static_cast<size_t>(nodes[id].expanded_list)].open);
                plan.expanded_layouts.push_back(nodes[id].expanded_layout);
            }
            if (nodes[id].parent == npos || !nodes[id].newline)
                continue;
            const size_t placed = nodes[nodes[id].parent].state.next;
            line_column[placed] = nodes[id].line_column;
            // A fixed start's break is there already, and a broken list's
            // own lines are WrapPass's to end (it lays the list out); a
            // chosen one ends the line at the token before (code, or a
            // block comment).
            if (!s_.fixed_start(placed) && structural_open(placed) == npos)
                plan.break_after.push_back(s_.index(placed - 1));
            plan.indents.emplace_back(s_.index(placed), nodes[id].line_column);
            if (nodes[id].line_anchor != npos)
                plan.anchors.emplace_back(s_.index(placed), nodes[id].line_anchor);
        }
        std::reverse(plan.break_after.begin(), plan.break_after.end());
        std::reverse(plan.expanded_lists.begin(), plan.expanded_lists.end());
        std::reverse(plan.expanded_layouts.begin(), plan.expanded_layouts.end());
        std::reverse(plan.indents.begin(), plan.indents.end());
        std::reverse(plan.anchors.begin(), plan.anchors.end());
        std::reverse(plan.placed.begin(), plan.placed.end());
        align_chained_conditionals(line_column, plan);
        return plan;
    }

private:
    // The lists wholly inside the segment, by their opener's position, and
    // the positions that start a line when one is broken (structural_).  A
    // list with a fixed break inside tries each of its layouts whatever its
    // parent allows (forced_).  A Free list one of whose lines could not
    // start there (kept_macro_arguments() around it) is no candidate.  Outer
    // lists first, so an inner one sees its parent.  The layouts each list
    // may take (layout_allowed()): kept whole only if no fixed break is at
    // one of its own lines nor before a later item, nor, with a limit,
    // anywhere inside (`f(g(a, // c` / `b), d)`, `f({a, // c` / `b})`: past
    // the limit, as a break the search chose there would be); broken after a
    // hanging list's opener only where its first item may start a line,
    // packed on that line only with no other fixed break inside; hanging
    // after the opener only if its first item does not start a line already.
    void read_lists() {
        const size_t n = s_.size();
        list_at_.assign(n, -1);
        structural_.assign(n, -1);
        closes_list_.assign(n, false);
        first_item_.assign(n, false);
        forced_.assign(lists_.size(), false);
        allowed_.assign(lists_.size(), 0);
        for (size_t c = 0; c < lists_.size(); ++c) {
            const ListCandidate& list = lists_[c];
            const size_t open = s_.position(list.open);
            const size_t close = s_.position(list.close);
            if (open == npos || close == npos || list.choice == ListChoice::MustNotBreak)
                continue;
            const bool must = list.choice == ListChoice::MustBreak;
            bool fixed_inside = false;
            for (size_t p = open + 1; p < close; ++p)
                fixed_inside = fixed_inside || s_.fixed_start(p);
            // A broken MustBreak list's lines are fixed starts already: only
            // those are its own (their columns); a Free one's lines are
            // where it starts them.
            std::vector<size_t> starts;
            bool placeable = true;
            size_t last_start = npos; // the last item's line, when broken
            for (const size_t k : list.line_starts) {
                const size_t p = s_.position(k);
                if (p != npos && p > open && p < close && (last_start == npos || p > last_start))
                    last_start = p;
                if (p == npos || p <= open || p > close || (must && !s_.fixed_start(p)))
                    continue;
                starts.push_back(p);
                placeable = placeable && brackets_allow_break(p, list.open);
            }
            if (!placeable && !must && !fixed_inside)
                continue;
            const size_t first = list.block || list.first_item == npos ? npos : s_.position(list.first_item);
            const bool open_break = first != npos && first > open && first < close &&
                                    brackets_allow_break(first, list.open);
            const bool fixed_first = first != npos && s_.fixed_start(first);
            // With a limit, a list with a fixed break inside is not kept
            // whole, as one with a break of the search inside is not: clang
            // counts a forced break as a line past the limit (TotalLength +=
            // ColumnLimit), so such a list never fits.  With no limit a
            // forced break adds nothing, and the list may be whole when the
            // break lies inside the last item, past where it starts.  Nor
            // does the `}` of a broken statement block in the last item: a
            // lambda's lines are no line of the list (clang keeps
            // `foo(a, b, r([&] {` / ... / `}));`).
            const size_t last_item = last_start == npos ? first : last_start;
            bool fixed_other = false;
            bool fixed_plain = false; // a fixed break inside but a broken block's `}` in the last item
            // An item before the last holds a broken body directly.  Such a
            // list does not hang from its `(`: its first item starts a line
            // too, so every item is indented alike and the body is not past
            // the opener (clang's DisallowLineBreaks, "A lambda followed by
            // another arg", also of a `(` only).
            bool body_before_last = false;
            bool whole = !must;
            for (size_t p = open + 1; p <= close; ++p) {
                body_before_last = body_before_last ||
                                   (s_.kind(open) == TK::OpenParenthesis && last_item != npos &&
                                    p < last_item && closes_broken_block(p) && encloses(open, p));
                fixed_other = fixed_other || (p != first && s_.fixed_start(p));
                const bool in_last = last_item != npos && p > last_item && p < close;
                whole = whole && (!s_.fixed_start(p) || in_last);
                fixed_plain = fixed_plain || (p < close && s_.fixed_start(p) && !(in_last && closes_broken_block(p)));
            }
            whole = whole && (!has_limit_ || !fixed_plain);
            unsigned allowed = 0;
            auto allow = [&](ListLayout layout) { allowed |= 1u << static_cast<unsigned>(layout); };
            if (whole)
                allow(ListLayout::Whole);
            if (list.block || (!fixed_first && !(body_before_last && open_break)))
                allow(ListLayout::Broken);
            if (open_break) {
                allow(ListLayout::OpenEach);
                if (!list.line_starts.empty() && !must && !fixed_other)
                    allow(ListLayout::OpenPacked);
            }
            if (allowed == 0)
                continue;
            list_at_[open] = static_cast<int>(c);
            forced_[c] = must || fixed_inside;
            allowed_[c] = allowed;
            for (const size_t p : starts) {
                structural_[p] = static_cast<int>(c);
                closes_list_[p] = list.block && p == close;
            }
            if (open_break) {
                structural_[first] = static_cast<int>(c);
                first_item_[first] = true;
            }
        }
    }

    bool layout_allowed(size_t c, ListLayout layout) const {
        return (allowed_[c] >> static_cast<unsigned>(layout)) & 1u;
    }

    // The first layout list `c` may take: whole if it may, else broken.
    ListLayout first_layout(size_t c) const {
        for (const ListLayout layout : kListLayouts)
            if (layout_allowed(c, layout))
                return layout;
        return ListLayout::Broken;
    }

    // Whether the line the list's layout may start at p starts there: each
    // item's (and a block list's `)`) when broken, not the first item of a
    // hanging list, which stays after the bracket; only that first item's
    // when broken after the opener and packed; each item's when broken
    // after the opener one per line.
    bool layout_breaks_at(const ParenState& list, size_t p) const {
        switch (list.layout) {
        case ListLayout::Whole: return false;
        case ListLayout::Broken: return !first_item_[p];
        case ListLayout::OpenPacked: return first_item_[p];
        case ListLayout::OpenEach: return true;
        }
        return false;
    }

    // The opener of the list whose broken layout starts a line at p, else npos.
    size_t structural_open(size_t p) const {
        return structural_[p] < 0 ? npos : lists_[static_cast<size_t>(structural_[p])].open;
    }

    // The list's bracket on the stack, innermost first.
    static const ParenState* list_state(const LineState& st, int c) {
        return st.stack.find([c](const ParenState& s) { return s.bracket && s.list == c; });
    }

    // The list just opened (the stack's top) may be broken: its parent
    // level may break.
    static bool may_expand(const LineState& st) {
        if (!st.stack.below)
            return false;
        const ParenState& parent = st.stack.below->state;
        return !parent.no_line_break && !parent.no_line_break_in_operand;
    }

    // Lays the list just opened (the stack's top; its opener at position
    // `open`) out as `layout` says: kept whole,
    // nothing inside it breaks; broken, each of its lines starts as its
    // kind says -- a hanging list's after the bracket (set when its first
    // item is placed), a block list's at its item column; broken after the
    // opener, its items at the ContinuationIndent from the level holding it
    // (clang's LastSpace: where that level's expression starts -- an
    // assignment's target, the enclosing bracket's first item -- or the
    // line's start if later), packed ones not breaking inside.
    void lay_out_list(LineState& st, size_t open, ListLayout layout) const {
        ParenState& list = st.stack.top;
        const ParenState& parent = st.stack.below->state;
        const ListCandidate& candidate = lists_[static_cast<size_t>(list.list)];
        const bool expand = layout != ListLayout::Whole;
        list.expanded = expand;
        list.layout = layout;
        list.no_line_break = parent.no_line_break || parent.no_line_break_in_operand || !expand ||
                             layout == ListLayout::OpenPacked;
        if (layout == ListLayout::OpenPacked || layout == ListLayout::OpenEach) {
            int base = st.line_column;
            size_t anchor = s_.index(st.line_first);
            if (parent.indent > base && parent.anchor != npos) {
                base = parent.indent;
                anchor = parent.anchor;
            }
            list.indent = base + BreakCost::kContinuationIndent;
            list.anchor = anchor;
            return;
        }
        if (!expand || !candidate.block)
            return;
        // list_indent_rule(): from the callee's column when it starts on
        // the opener's line (`).e(` hangs from its line), else from the
        // opener's line's indent.
        const size_t anchor = candidate.anchor == npos ? npos : s_.position(candidate.anchor);
        const bool on_line = anchor != npos && anchor >= st.line_first && anchor <= open;
        const int base = on_line ? s_.column_on_line(st.line_first, st.line_column, anchor) : st.line_column;
        list.indent = base + candidate.item_offset;
        list.close_column = base;
        list.anchor = on_line ? candidate.anchor : candidate.anchor != npos ? s_.index(st.line_first) : list.anchor;
    }

    // Each position's break: whether the search may take it, and its cost.
    // And the statement of a case item the segment starts with (case_stmt_):
    // the code after the item's labels (ends_case_labels()), unless it is a
    // block's `begin`, which stays after its labels.  clang-format (LLVM
    // with AllowShortCaseLabelsOnASingleLine: true) keeps `label: statement`
    // on one line only when the whole statement is one line that fits
    // (tryMergeShortCaseLabels decides it before the line breaker runs);
    // else the statement starts a line of its own.  So that break is no
    // choice of the search: every layout takes it when the item's first line
    // -- through the segment's first fixed break -- runs past the limit, or
    // a line of it ends earlier (a fixed break inside the labels or the
    // statement, which clang counts as past the limit, or a body the
    // statement owns: `if (c)` / `x = 1;`), and none does when it fits; it
    // costs nothing (a line boundary, like clang's 0 after a `;`).  With no
    // limit the line always fits.
    void mark_candidates() {
        const size_t n = s_.size();
        candidate_.assign(n, false);
        split_cost_.assign(n, 0);
        case_stmt_ = npos;
        mark_case_labels();
        bool first_line = true; // the item's line (its last label's), through its first fixed break
        LineExtent line{seg_.indent};
        for (size_t p = 0; p < n; ++p) {
            const bool label_line = label_start_[p] && labels_break_;
            if (label_line)
                line = {seg_.indent};
            first_line = label_line || (first_line && !s_.fixed_start(p));
            if (first_line)
                line.place(label_line ? 0 : s_.gap(p), s_.extent(p));
            candidate_[p] = can_break_before(p);
            const size_t prev = s_.code_before(p);
            if (candidate_[p] && ends_case_labels(prev, p)) {
                // No choice of the search: taken below or never.
                candidate_[p] = false;
                if (case_stmt_ == npos && in_segment_item(prev) && s_.kind(p) != TK::BeginKeyword)
                    case_stmt_ = p;
            }
            if (candidate_[p] || structural_[p] >= 0)
                split_cost_[p] = split_penalty(t_, s_.index(p)) + BreakCost::kPerBindingStrength * binding_strength(p);
        }
        case_overflow_ = case_stmt_ != npos &&
                         (line.furthest > limit_ || (has_limit_ && (!first_line || statement_owns_body())));
    }

    // A case item's labels are a list (label_start_: each label after the
    // first, the segment starting the item, or the rest of its labels
    // after a comment's line): kept on the item's line, or
    // one label per line at the item's column, the `:` after the last --
    // clang-format puts each `case X:` on a line of its own.  No choice of
    // the search, as the statement's line is not: they break when the labels'
    // line -- through the `:` and a `begin` that stays after it -- runs past
    // the limit, or a fixed break inside a label ends it earlier; ones a line break lies between already are broken before
    // the search (WrapPass::break_case_labels()).  A
    // label line costs nothing (a line boundary, as after clang's `case X:`).
    void mark_case_labels() {
        const size_t n = s_.size();
        label_start_.assign(n, false);
        labels_break_ = false;
        LineExtent line{seg_.indent};
        bool any = false;
        bool one_line = true;
        size_t last = npos; // the `:`, or the `begin` after it
        for (size_t p = 0; p < n && (last == npos || p <= last); ++p) {
            if (s_.fixed_start(p)) {
                if (last != npos)
                    break; // the `begin` is on a line of its own
                one_line = false;
            }
            line.place(s_.gap(p), s_.extent(p));
            const size_t prev = s_.code_before(p);
            if (p > 0 && !s_.comment(p) && prev != npos && separates_case_labels(t_, s_.index(prev)) &&
                in_segment_item(prev)) {
                label_start_[s_.position(list_line_start(t_, WrapListKind::None, s_.index(prev), s_.index(p)))] = true;
                any = true;
            }
            if (last == npos && s_.role(p) == TokenRole::CaseItemColon) {
                const size_t next = s_.code_after(p);
                last = next != npos && s_.kind(next) == TK::BeginKeyword ? next : p;
            }
        }
        labels_break_ = any && has_limit_ && (!one_line || line.furthest > limit_);
    }

    // The token at p is in the item the segment starts, or whose labels it
    // starts inside (`A, // c` / `B, C: x = 1;`: the line after a label's
    // comment is a segment of its own).
    bool in_segment_item(size_t p) const {
        const SyntaxFacts& first = t_[seg_.first].immutable.syntax;
        const size_t item = first.item_kind == ItemKind::CaseItem ? first.item_first : seg_.first;
        return s_.tok(p).immutable.syntax.item_first == item;
    }

    // The last token of a case item's labels, before its statement at p:
    // the CaseItemColon, or `default` with none (`default x = 0;`), whose
    // statement is the first token past the item's CaseItem part.
    bool ends_case_labels(size_t prev, size_t p) const {
        return s_.role(prev) == TokenRole::CaseItemColon ||
               (s_.tok(prev).immutable.syntax.item_kind == ItemKind::CaseItem &&
                s_.tok(p).immutable.syntax.item_kind != ItemKind::CaseItem);
    }

    // Whether the case item's statement owns a body -- a block or a
    // brace-less statement body (`if (c)`, a loop, `case (s)`) -- which
    // starts a line of its own: the statement is never one line.  Not an
    // assertion's action (ItemBody::Action): it stands at the assertion's
    // own level, `Q: assert (x) $info("p");` is one line that may fit, and
    // clang-format has no analog to follow.
    bool statement_owns_body() const { return owns_statement_body(s_.tok(case_stmt_)); }

    // CanBreakBefore, for the breaks this search decides: after a binary
    // operator (an assignment's included), before a ternary's `?` and `:`,
    // after a `for` header's `;` (clang: a break after `;` costs 0) and
    // after a control header's `(`.
    // Only at the segment's own level or inside brackets breaks_inside()
    // takes or a list's items (brackets_allow_break()); a list's own lines
    // are its layout's (structural_).  A macro ends an operand like any
    // other token.  Every position must_break() asks for should be one of
    // these: a break asked for and refused leaves its state without a next
    // step, and the statement without a layout when every state meets it.
    // One is not: before a chained conditional that a `/* k */` leads as a
    // list item (`foo(a, /* k */ c ? x : d ? y : z)`).
    // Not before a comment, unless it leads an operand (leads_operand()); nor
    // after a `//`, which ends its line already; after a block comment at
    // clang's cost for it (split_penalty(): 1000).
    bool can_break_before(size_t p) const {
        if (p == 0 || (s_.comment(p) && !leads_operand(s_.tok(p))) || s_.line_comment(p - 1))
            return false;
        // The line's end after the comments would leave them a line of their
        // own (can_break() has why none is made).
        if (s_.comment(p) && s_.ends_before_code(p))
            return false;
        const size_t prev = s_.code_before(p);
        if (prev == npos)
            return false; // only a comment before it: `/* c */ x`
        const Tok& r = s_.tok(p);
        const Tok& l = s_.tok(prev);
        // An attribute is kept whole (freeze_attribute_instances()), and on
        // the line of what it leads: no break inside it, between stacked
        // ones or after one.  Before it the line may break as before the
        // statement it leads (`L:` / `(* full_case *) case (s)`).
        if (l.lex.in_attribute_instance || r.lex.continues_vector_literal)
            return false;
        // An argument of a whitespace-sensitive macro is substituted as
        // written (MacroPass froze it): only its list's own lines break it.
        if (r.mutable_.macro.suppress_wrapping)
            return false;
        if (!brackets_allow_break(p))
            return false;
        // Never right after a stream operator's `<<`/`>>`: `{<<8{x}}`,
        // `{<<byte{x}}` keep the slice size on the operator's line.  Only
        // that break: inside a parenthesized slice size (`{<<(W+1){x}}`) the
        // search may still break at an operator, after the `+`.
        if (role_of(l) == TokenRole::StreamOperator)
            return false;
        // `` `X(a) `X(b) `` -- macro calls side by side in an expression
        // supply their own operators: the line may end between two
        // (ExpressionMacroEnd, the parser's), the next at the statement's
        // continuation (new_line_column()); read again that break is the
        // user's MacroLineBreak, which keeps the same column.
        if (role_of(l) == TokenRole::ExpressionMacroEnd && r.lex.kind == TK::MacroUsage)
            return true;
        // After a case item's labels, where its statement may start a line
        // (mark_candidates() decides whether it does).
        return s_.binary(prev) || s_.conditional(p) || for_clause_end(prev) || opens_control_header(prev) ||
               ends_case_labels(prev, p);
    }

    // A control header's `(`: clang may break after it (`while (` / the
    // condition at the header's indent + 4), at split_penalty()'s cost --
    // 1000 after `if (` / `for (`, 19 after any other.
    bool opens_control_header(size_t p) const {
        return s_.opens(p) && s_.tok(p).immutable.syntax.bracket == BracketKind::ControlHeader;
    }

    // A `;` ending a clause of a `for` header (`for (i = 0;` / `i < n;`).
    bool for_clause_end(size_t p) const {
        if (p == npos || s_.role(p) != TokenRole::ForHeaderSemicolon)
            return false;
        const size_t open = s_.tok(p).immutable.syntax.enclosing_open;
        return open != npos && role_of(t_[open]) == TokenRole::ForHeaderOpen;
    }

    // Brackets around p (but `own`, the list whose own line p would
    // start): one opened in the segment is one breaks_inside() takes or a
    // list the search lays out (ListCandidate: whether it breaks is the
    // layout's); one opened before it groups (Grouping) or is a broken list
    // whose item the segment is -- not a control header a line of its own
    // started in (after a broken list's `)`: that line's column is not the
    // search's), nor macro arguments that are no call's
    // (kept_macro_arguments(): ones holding statements, a
    // whitespace-sensitive macro's).  The search has a column only for a
    // line that starts where it may break.  With no column limit any
    // bracket but those macro arguments: nothing breaks for length
    // there, and a break the user wrote (keeps_input_break()) is kept inside
    // a call's argument (a macro's too) or a select as clang-format keeps
    // it, its line after the bracket.  Kept as a limit on purpose: a
    // segment starts inside a control header only when its statement is
    // not searched whole (searchable()), and then the line that refuses
    // the search (text the formatter does not lay out) refuses it inside a
    // grouping too.  In every probe of that (`if (a && // c` / `b && ... /* x`
    // / `y */ c)`, `if (f(a, // c` / `b) && ...)`) this limit was not what
    // refused a break; no build with the header allowed was compared, so the
    // rule stays the smaller one.
    bool brackets_allow_break(size_t p, size_t own = npos) const {
        for (size_t o = s_.tok(p).immutable.syntax.enclosing_open; o != npos; o = t_[o].immutable.syntax.enclosing_open) {
            if (o == own)
                continue;
            // The body of a broken statement block the segment is a line
            // of: its lines are laid out on their own, whatever holds the
            // block (clang formats a lambda's lines on their own).
            if (o < seg_.first && t_[o].mutable_.wrap.breaks_block)
                return true;
            if (kept_macro_arguments(t_, o, s_.index(p)))
                return false;
            if (!has_limit_)
                continue;
            // Before the segment: a broken list or a body (a struct's
            // members, a statement block's statements) the segment is a
            // line of, or a grouping.
            const size_t at = s_.position(o);
            const bool allowed = o >= seg_.first
                                     ? breaks_inside(t_[o]) || (at != npos && list_at_[at] >= 0) ||
                                           t_[o].mutable_.wrap.breaks_block
                                     : t_[o].immutable.syntax.bracket == BracketKind::Grouping ||
                                           t_[o].mutable_.wrap.list_kind != WrapListKind::None ||
                                           opens_brace_body(t_[o]);
            if (!allowed)
                return false;
        }
        return true;
    }

    // TokenAnnotator's BindingStrength of the token after a break.
    int binding_strength(size_t p) const {
        int strength = 1;
        for (size_t o = s_.tok(p).immutable.syntax.enclosing_open; o != npos; o = t_[o].immutable.syntax.enclosing_open)
            strength += t_[o].lex.kind == TK::OpenBracket ? BreakCost::kSubscriptBinding : 1;
        return strength;
    }

    // ContinuationIndenter::canBreak.
    // A broken list's own line starts where the list is broken, and only
    // there.
    bool can_break(const LineState& st) const {
        const size_t p = st.next;
        if (s_.fixed_start(p))
            return true;
        if (label_start_[p])
            return labels_break_;
        if (p == case_stmt_)
            return case_overflow_;
        if (structural_[p] >= 0)
            if (const ParenState* list = list_state(st, structural_[p]))
                return layout_breaks_at(*list, p);
        if (!candidate_[p])
            return false;
        // No line of comments only: read again, each is an own-line comment,
        // whose line the rules place, not the search.
        if (st.line_first > s_.code_before(p))
            return false;
        const ParenState& top = st.stack.top;
        if (!s_.binary(p) && !s_.comma(p) && top.no_line_break_in_operand)
            return false;
        return !top.no_line_break;
    }

    // ContinuationIndenter::mustBreak: once a conditional broke (or a level
    // inside it did), its `?`/`:` break; a chained conditional's `:` always.
    bool must_break(const LineState& st) const {
        const size_t p = st.next;
        if (s_.fixed_start(p))
            return true; // a fixed break: every layout takes it
        if (label_start_[p])
            return labels_break_; // a case item's labels, one per line (mark_case_labels())
        if (p == case_stmt_)
            return case_overflow_; // a case item's statement (mark_candidates())
        if (structural_[p] >= 0)
            if (const ParenState* list = list_state(st, structural_[p]))
                return layout_breaks_at(*list, p); // one item per line, never bin-packed
        if (!candidate_[p])
            return false;
        const ParenState& top = st.stack.top;
        if (s_.conditional(p) && !s_.question(s_.code_before(p)) && top.break_before_parameter)
            return true;
        // `Previous.is(tok::semi) && BreakBeforeParameter`: once a `for`
        // header broke, its later clauses each start a line (clang, one
        // item per line: AvoidBinPacking keeps BreakBeforeParameter).
        if (for_clause_end(s_.code_before(p)) && header_broke(st))
            return true;
        // A level that broke inside the left operand of a binary operator
        // breaks after the operator too, so the layout shows the precedence
        // (`if (a &&` / `(b ||` / `c) &&` / `d)`); a comparison only when
        // its left operand is a binary expression itself.
        const size_t prev = s_.code_before(p);
        if (s_.binary(prev) && s_.level(prev) != kAssignment && top.break_before_parameter) {
            const int level = s_.level(prev);
            const bool comparison = level == kRelational || level == kEquality || level == kSpaceship;
            const size_t lhs_end = s_.code_before(prev);
            if (!comparison || (lhs_end != npos && shape_.ends_binary[lhs_end]))
                return true;
        }
        return top.chained_conditional && s_.ternary_colon(p);
    }

    // The innermost bracket on the stack has a line break inside it.
    static bool header_broke(const LineState& st) {
        const ParenState* open = st.stack.find([](const ParenState& s) { return s.bracket; });
        return open && (open->break_before_parameter || open->contains_line_break);
    }

    // Where a level's next lines are indented from (clang: max(LastSpace,
    // Indent)), and the token that column is measured from.
    static std::pair<int, size_t> indent_base(const ParenState& s) {
        if (s.last_space > s.indent)
            return {s.last_space, s.last_space_anchor};
        return {s.indent, s.anchor};
    }

    // The position is in a case item's statement that starts a line of its
    // own (mark_candidates()): clang-format lays it out as a line apart from
    // its labels.
    bool in_broken_case_statement(size_t p) const { return case_overflow_ && p >= case_stmt_; }

    // Where the item the position is in starts its line (clang's
    // State.FirstIndent), and whether the segment holds that start.
    int item_column(size_t p) const {
        return in_broken_case_statement(p) ? seg_.indent + indent_size_ : seg_.indent;
    }
    bool starts_item(size_t p) const { return starts_item_ || in_broken_case_statement(p); }

    // ContinuationIndenter::getNewLineColumn: where the token after a break
    // starts, and the token that column is measured from.
    std::pair<int, size_t> new_line_column(const LineState& st) const {
        const ParenState& top = st.stack.top;
        const size_t p = st.next;
        const int step = BreakCost::kContinuationIndent;
        // A case item's statement: under its labels, one indent in; a
        // label at the first one's column.
        if (p == case_stmt_)
            return {item_column(p), s_.index(0)};
        if (label_start_[p])
            return {seg_.indent, s_.index(0)};
        // The `}` of a broken body (which is laid out on its
        // own): at the column of the line the block opens on.
        if (s_.closes(p) && top.bracket && top.close == p && top.close_column >= 0 && top.list < 0)
            return {top.close_column, top.anchor};
        // A broken list's own lines: its items at its item column (after
        // the bracket when hanging), a block list's `)` at its close column
        // (list_indent_rule()).
        if (structural_[p] >= 0)
            if (const ParenState* list = list_state(st, structural_[p]))
                return {closes_list_[p] ? list->close_column : list->indent, list->anchor};
        if (s_.ternary_colon(p) && top.question_column >= 0) {
            // `: cond_b ? ...` -- a chained conditional's `:` lines up with
            // the first condition; any other with its `?`.
            if (shape_.starts_conditional(s_.code_after(p)))
                return {top.indent - step, top.anchor};
            return {top.question_column, top.question_token};
        }
        // After an assignment: the target's column + 4 (`assign vv =` /
        // 13 spaces; ContinuationIndent, the target's level being the
        // assignment's).  So is a break whose level starts at the item's
        // first column, which would otherwise not stand out from it.  A
        // segment that starts inside an item (after a comment's or a
        // directive's line, an item of a broken list) has its own first
        // operand there: its lines line up with it.
        const size_t prev = s_.code_before(p);
        if (prev != npos && s_.level(prev) == kAssignment) {
            // Right after the `=` from the line it stands on, too; after a
            // comment's line the statement's again.
            const auto [base, anchor] = s_.comment(p - 1) ? std::pair(top.indent, top.anchor) : indent_base(top);
            return {base + step, anchor};
        }
        // An operand with no operator of its own (`` y = `X(a) `` /
        // `` `X(b) ``) has no level of its own: its line takes the
        // statement's continuation indent, as clang's does (it lines a
        // right-hand side up only for a binary expression) -- the target's
        // column + 4 inside an assignment, as after its `=`.
        if (top.precedence == kAssignment && !s_.binary(p))
            return {top.indent + step, top.anchor};
        // At the segment's own level a break with no operator at it (a
        // declaration's name after its type, `input logic `T` / `a,`) is
        // clang's ContinuationIndent from the item, a list item's too; one
        // at an operator lines up with the first operand, except where that
        // operand starts the item itself.
        const bool operand_break = s_.binary(p) || (prev != npos && s_.binary(prev)) || s_.conditional(p);
        if (top.indent == item_column(p) && (starts_item(p) || !operand_break))
            return {top.indent + step, top.anchor};
        return {top.indent, top.anchor};
    }

    // ContinuationIndenter::addTokenOnNewLine, the penalty and the state.
    long long on_new_line(LineState& st, int column) const {
        const size_t p = st.next;
        const size_t prev = s_.code_before(p);
        long long penalty = split_cost_[p];
        ParenState& top = st.stack.top;
        if (!top.contains_line_break)
            penalty += BreakCost::kFirstBreakOnLevel;
        top.contains_line_break = true;
        st.column = column;
        st.line_column = column;
        st.line_first = p;
        if (!trailing_comment(p))
            set_last_space(top, column, p);
        // The statement's own level starts at its line, not at its labels'.
        if (p == case_stmt_) {
            top.indent = column;
            top.anchor = s_.index(p);
        }
        if (s_.binary(prev))
            top.break_before_parameter = false;
        if (s_.question(p) || s_.question(prev))
            top.break_before_parameter = true;
        // A binary operator that starts the line (after a fixed break:
        // `) // c` / `| (1 << 2)`) starts its operand afresh.
        if (s_.binary(p))
            top.break_before_parameter = false;
        // Any break on this level means the parent levels have broken.
        st.stack.below = levels_.broken(st.stack.below);
        if (prev != npos && !s_.comma(prev) && s_.kind(prev) != TK::Colon && s_.kind(prev) != TK::Semicolon &&
            !s_.binary(prev) && !s_.binary(p) && !s_.opens(prev))
            top.break_before_parameter = true;
        return penalty;
    }

    // ContinuationIndenter::addTokenOnCurrentLine, the state.
    void on_current_line(LineState& st) const {
        const size_t p = st.next;
        const size_t prev = s_.code_before(p);
        ParenState& top = st.stack.top;
        const int spaces = s_.gap(p);
        // AlignAfterOpenBracket: a bracket's lines line up after it.
        if (top.bracket && p > 0 && s_.opens(p - 1) && !s_.comment(p)) {
            top.indent = st.column + spaces;
            top.anchor = s_.index(p);
        }
        // An operand after an operator the line did not break at may not
        // break inside (unless the operator has two operands).  One that
        // starts the line broke there: a ternary's `:`, any after a comment's
        // line (clang's BreakBeforeOperator).  So did the line that starts
        // between the two, with the operand's comment.
        if (!s_.comment(p) && (s_.binary(prev) || s_.comma(prev) || s_.ternary_colon(prev)) &&
            s_.level(prev) != kAssignment && s_.level(prev) != kRelational &&
            s_.level(prev) != kSpaceship && prev > st.line_first) {
            const bool two_operands = shape_.operator_index[prev] == 0 && !shape_.next_operator[prev] &&
                                      !s_.conditional(prev);
            if (!two_operands)
                top.no_line_break_in_operand = true;
        }
        st.column += spaces;
        // Lines after this one are indented from the last operand that
        // started on it -- from the comment before it, if one leads it.
        if (p == 0 || prev != p - 1)
            return;
        if (s_.conditional(prev) ||
            (s_.binary(prev) && (s_.level(prev) != kAssignment || !shape_.lparens[p].empty())) ||
            (!s_.comment(p) && (s_.comma(prev) || condition_opener(prev))))
            set_last_space(top, st.column, p);
    }

    void set_last_space(ParenState& level, int column, size_t p) const {
        level.last_space = column;
        level.last_space_anchor = s_.index(p);
    }

    // A comment with no code after it on its line.
    bool trailing_comment(size_t p) const {
        return s_.comment(p) && (s_.line_comment(p) || p + 1 == s_.size() || s_.fixed_start(p + 1));
    }

    // The `(` of an `if` or a `for`.
    bool condition_opener(size_t p) const {
        return p != npos && (s_.role(p) == TokenRole::IfHeaderOpen || s_.role(p) == TokenRole::ForHeaderOpen);
    }

    // ContinuationIndenter::moveStateToNextToken, and the excess the token
    // runs past the limit (handleEndOfLine), the `;` and trailing comment
    // counted like any token.
    long long advance(LineState& st) const {
        const size_t p = st.next;
        {
            ParenState& top = st.stack.top;
            if (s_.comma(p) || s_.binary(p))
                top.no_line_break_in_operand = false;
            if (s_.question(p)) {
                top.question_column = st.column;
                top.question_token = s_.index(p);
            }
        }
        past_fake_lparens(st);
        past_scope_closer(st);
        past_scope_opener(st);
        past_fake_rparens(st);
        // A comment costs by its first and last lines past the limit: only
        // what is on them can be broken elsewhere.
        const auto excess = [this](int column) {
            return column > limit_ ? BreakCost::kExcessChar * (column - limit_) : 0;
        };
        const TokenExtent& extent = s_.extent(p);
        const int first_line = st.column + extent.first;
        st.column = extent.move.from(st.column);
        st.next = p + 1;
        return excess(first_line) + (extent.spans_lines ? excess(st.column) : 0);
    }

    void past_fake_lparens(LineState& st) const {
        const size_t p = st.next;
        const std::vector<int>& levels = shape_.lparens[p];
        if (levels.empty())
            return;
        const size_t prev = s_.code_before(p);
        // No extra indent for the first expression after an assignment, an
        // opener, a `;`, `return` -- or at the segment's start.
        bool skip_first = prev == npos || s_.opens(prev) || s_.kind(prev) == TK::Semicolon ||
                          s_.kind(prev) == TK::ReturnKeyword || s_.level(prev) == kAssignment;
        bool outermost = true;
        for (auto level = levels.rbegin(); level != levels.rend(); ++level) {
            const ParenState parent = st.stack.top;
            ParenState next = parent;
            next.contains_line_break = false;
            next.chained_conditional = false;
            next.no_line_break = parent.no_line_break || parent.no_line_break_in_operand;
            next.precedence = *level;
            next.bracket = false;
            next.close = npos;
            std::tie(next.indent, next.anchor) = indent_base(parent);
            if (st.column >= next.indent) {
                next.indent = st.column;
                next.anchor = s_.index(p);
            }
            if (st.column >= next.last_space)
                set_last_space(next, st.column, p);
            if (*level == kConditional && s_.ternary_colon(prev) && outermost)
                next.chained_conditional = true; // `: cond_b ? ...` -- no indent of its own
            else if (*level == kConditional || (!skip_first && *level > kAssignment))
                next.indent += BreakCost::kContinuationIndent;
            if ((prev != npos && !s_.opens(prev)) || *level != kComma)
                next.break_before_parameter = false;
            st.stack.push(levels_, next);
            skip_first = false;
            outermost = false;
        }
    }

    void past_scope_closer(LineState& st) const {
        const size_t p = st.next;
        if (!s_.closes(p))
            return;
        const auto closed = [p](const ParenState& s) { return s.bracket && s.close == p; };
        if (!st.stack.find(closed))
            return; // opened before the segment
        while (!closed(st.stack.top))
            st.stack.pop();
        st.stack.pop();
    }

    void past_scope_opener(LineState& st) const {
        const size_t p = st.next;
        if (!s_.opens(p))
            return;
        const ParenState& parent = st.stack.top;
        ParenState next;
        next.last_space = parent.last_space;
        next.last_space_anchor = parent.last_space_anchor;
        next.indent = next.last_space + BreakCost::kContinuationIndent;
        next.anchor = next.last_space_anchor;
        next.bracket = true;
        next.close = s_.closer(p);
        next.list = list_at_[p];
        // Only the brackets breaks_inside() takes are broken inside here; a
        // list as its layout says (lay_out_list(): kept whole unless a fixed
        // break inside forces it broken, the other layout added in solve()).
        next.no_line_break = parent.no_line_break || parent.no_line_break_in_operand || !breaks_inside(s_.tok(p));
        // A broken body (WrapMetadata::breaks_block): its `}`
        // stands at the column of the line it opens on -- clang's
        // NestedBlockIndent, which inside an `if`'s or a `for`'s condition
        // is at least the column after its `(` (the condition is laid out
        // as a call's second argument).  A block of a broken block's body --
        // a control's or an `->`'s, no operand of an expression -- stands at
        // its statement's, as clang's child blocks do.
        const size_t around = s_.tok(p).immutable.syntax.enclosing_open;
        if (s_.tok(p).mutable_.wrap.breaks_block && around != npos && t_[around].mutable_.wrap.breaks_block) {
            // The `{`'s own scope, which is the statement's: the segment can
            // start on a later line (`foreach (a[i] // c` / `) {`).
            const Tok& brace = s_.tok(p);
            next.close_column = brace.mutable_.indent.base_indent + brace.mutable_.wrap.indent_shift;
            next.anchor = starts_item_ ? seg_.first : npos;
        } else if (s_.tok(p).mutable_.wrap.breaks_block) {
            next.close_column = st.line_column;
            next.anchor = s_.index(st.line_first);
            const ParenState* condition = st.stack.find( // the innermost
                [this](const ParenState& s) { return s.bracket && s.close != npos && condition_open(s.close); });
            if (condition && condition->indent > next.close_column) {
                next.close_column = condition->indent;
                next.anchor = condition->anchor;
            }
        }
        st.stack.push(levels_, next);
        if (next.list >= 0)
            lay_out_list(st, p, first_layout(static_cast<size_t>(next.list)));
    }

    // The bracket closed at p stands directly in the one opened at `open`.
    bool encloses(size_t open, size_t p) const {
        const size_t o = s_.tok(p).immutable.syntax.matching_token;
        return o != npos && t_[o].immutable.syntax.enclosing_open == s_.index(open);
    }

    // Position p is the `}` of a broken body (WrapMetadata::breaks_block).
    bool closes_broken_block(size_t p) const {
        const Tok& t = s_.tok(p);
        const size_t open = t.immutable.syntax.matching_token;
        return t.lex.kind == TK::CloseBrace && open != npos && t_[open].mutable_.wrap.breaks_block;
    }

    // The bracket closed at position `close` is an `if`'s or a `for`'s
    // header.
    bool condition_open(size_t close) const {
        const size_t open = s_.tok(close).immutable.syntax.matching_token;
        return open != npos && (role_of(t_[open]) == TokenRole::IfHeaderOpen ||
                                role_of(t_[open]) == TokenRole::ForHeaderOpen);
    }

    void past_fake_rparens(LineState& st) const {
        for (int k = shape_.rparens[st.next]; k > 0 && st.stack.below && !st.stack.top.bracket; --k)
            st.stack.pop();
    }

    // WhitespaceManager::alignChainedConditionals: in a chain of
    // conditionals (`a ? x` / `: b ? y` / `: z`), every `?` that is not at
    // its line's start and the last `:` line up, at the rightmost of them.
    void align_chained_conditionals(const std::vector<int>& line_column, BreakPlan& plan) const {
        const size_t n = s_.size();
        std::vector<int> column(n, 0);
        // Each position's line, and where each line ends.
        std::vector<size_t> line(n, 0);
        std::vector<int> line_end(1, 0);
        int col = seg_.indent;
        for (size_t p = 0; p < n; ++p) {
            if (line_column[p] >= 0) {
                col = line_column[p];
                line_end.push_back(0);
            } else if (p > 0) {
                col += s_.gap(p);
            }
            column[p] = col;
            line[p] = line_end.size() - 1;
            line_end.back() = std::max(line_end.back(), s_.extent(p).reach(col));
            col = s_.extent(p).move.from(col);
        }
        for (size_t start = 0; start < n; ++start) {
            const size_t q0 = shape_.question_of_start[start];
            // A chain's head: a conditional that is no `:`'s chained branch.
            if (q0 == npos || s_.ternary_colon(s_.code_before(start)))
                continue;
            // Follow the chain through each `:` whose branch is the next
            // conditional; each such `:` starts its line (mustBreak).  A
            // `?` that starts its line leaves that line with nothing to
            // align (AlignTokens ends a sequence at a line with no match):
            // the marks before it are a sequence of their own.
            std::vector<std::vector<size_t>> groups(1);
            size_t q = q0;
            size_t last_colon = npos;
            bool chained = false;
            bool whole = true;
            while (q != npos) {
                if (line_column[q] < 0)
                    groups.back().push_back(q);
                else
                    groups.emplace_back();
                const size_t colon = shape_.colon_of_question[q];
                const size_t after = colon == npos ? npos : s_.code_after(colon);
                if (colon == npos) {
                    whole = false;
                    q = npos;
                } else if (shape_.starts_conditional(after) && shape_.question_of_start[after] != npos) {
                    whole = whole && line_column[colon] >= 0;
                    chained = true;
                    q = shape_.question_of_start[after];
                } else {
                    last_colon = colon;
                    q = npos;
                }
            }
            if (!whole || !chained || last_colon == npos)
                continue;
            groups.back().push_back(last_colon);
            for (const std::vector<size_t>& marks : groups)
                align_marks(marks, column, line_column, line, line_end, plan);
        }
    }

    // Pads the marks of one sequence to the rightmost of them -- unless that
    // pushes a line past the limit: the alignment gives way there, as
    // AlignPass's does (the search measured the lines unpadded).
    void align_marks(const std::vector<size_t>& marks, const std::vector<int>& column,
                     const std::vector<int>& line_column, const std::vector<size_t>& line,
                     const std::vector<int>& line_end, BreakPlan& plan) const {
        int target = 0;
        for (const size_t m : marks)
            target = std::max(target, column[m]);
        if (has_limit_)
            for (const size_t m : marks)
                if (line_end[line[m]] + target - column[m] > limit_)
                    return;
        for (const size_t m : marks) {
            const int pad = target - column[m];
            if (pad <= 0)
                continue;
            if (line_column[m] >= 0) {
                for (auto& entry : plan.indents)
                    if (entry.first == s_.index(m))
                        entry.second += pad;
            } else {
                plan.pads.emplace_back(s_.index(m), pad);
            }
        }
    }

    const TokenStream& t_;
    SegmentTokens s_;
    ExpressionShape shape_;
    Segment seg_;
    const std::vector<ListCandidate>& lists_;
    int limit_;
    bool has_limit_;
    int indent_size_;
    bool starts_item_;
    size_t case_stmt_{npos};      // position of a case item's statement (mark_candidates())
    std::vector<bool> label_start_; // position: a case item's label after its first (mark_case_labels())
    bool labels_break_{false};      // ... which start a line each
    bool case_overflow_{false};   // ... which starts a line of its own
    std::vector<bool> candidate_;
    std::vector<long long> split_cost_;
    std::vector<int> list_at_;     // position of a list's opener -> its index in lists_, else -1
    std::vector<int> structural_;  // position a broken list starts a line at -> its index, else -1
    std::vector<bool> closes_list_; // ... the `)` of a block list
    std::vector<bool> forced_;     // by list: broken in every layout
    std::vector<bool> first_item_; // position: a hanging list's first item (its line after the opener)
    std::vector<unsigned> allowed_; // by list: the layouts it may take (bits by ListLayout)
    mutable LevelPool levels_;     // the levels the search's states share
};

} // namespace line_breaker_detail

// Whether a line break the input has between the code tokens `left` and
// `right` (only block comments between) may count at all with no column
// limit: not inside an attribute, a based literal or macro arguments that
// are no call's (kept_macro_arguments()).  Inside any other macro's arguments
// it counts as inside a call's, and after a macro as after any operand; one
// the formatter does not place itself is the parser's there (MacroLineBreak).
inline bool input_break_counts(const TokenStream& t, size_t left, size_t right) {
    using namespace line_breaker_detail;
    const Tok& l = t[left];
    const Tok& r = t[right];
    if (l.lex.in_attribute_instance || r.lex.in_attribute_instance || r.lex.continues_vector_literal)
        return false;
    return !in_kept_macro_arguments(t, right);
}

// With no column limit, whether the line break the input has between the
// code tokens `left` and `right` (only block comments between) is one
// clang-format keeps (ColumnLimit: 0 keeps an input break wherever it can
// break): after a binary operator, an assignment's `=`/`<=` included, and
// before a ternary's `?` or `:` (is_binary_level(): `|->` and the other
// operators forced to prec::Comma too), and between two case labels (a list
// the user broke: the search then puts each label on a line of its own,
// mark_case_labels()).  A break before a binary operator is not (clang
// breaks after one), nor one that does not count (input_break_counts()).
// WrapPass ends the line there and the search places the line after it.
inline bool keeps_input_break(const TokenStream& t, size_t left, size_t right) {
    using namespace line_breaker_detail;
    if (!input_break_counts(t, left, right))
        return false;
    return is_binary_level(t[left], operator_level_at(t, left)) || is_conditional(t[right]) ||
           separates_case_labels(t, left);
}

// The cheapest layout of `seg` (clang-format's analyzeSolutionSpace):
// where its lines break, each new line's column and the token it lines up
// with, the padding that lines nested ternaries' `?` up, and the Free lists
// it lays out broken (`expanded_lists`; WrapPass lays them out).  `lists`
// are the bracketed lists of the segment (classify_list()); one not wholly
// inside it is no candidate.  An empty plan when no layout honours the
// rules.
inline BreakPlan solve_segment(const TokenStream& tokens, const FormatOptions& opts, const LineMeasure& m,
                               const Segment& seg, const std::vector<ListCandidate>& lists) {
    if (seg.last < seg.first || seg.last >= tokens.size())
        return {};
    return line_breaker_detail::SegmentSearch(tokens, opts, m, seg, lists).solve();
}

} // namespace svfmt
