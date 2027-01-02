#pragma once

#include "../config.hpp"
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>
#include <slang/parsing/Token.h>
#include <slang/syntax/SyntaxKind.h>
#include <slang/text/SourceLocation.h>

namespace svfmt {

static constexpr size_t npos = static_cast<size_t>(-1);

inline std::string lower_ascii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text)
        out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

// The columns a character takes in a monospace editor: two for East Asian
// wide and fullwidth characters (Hangul, CJK, fullwidth forms, emoji), none
// for combining marks and zero-width characters, one for the rest.
inline int char_columns(char32_t c) {
    if ((c >= 0x0300 && c <= 0x036F) || (c >= 0x1AB0 && c <= 0x1AFF) || (c >= 0x1DC0 && c <= 0x1DFF) ||
        (c >= 0x200B && c <= 0x200F) || (c >= 0x20D0 && c <= 0x20FF) || (c >= 0xFE00 && c <= 0xFE0F) ||
        (c >= 0xFE20 && c <= 0xFE2F) || c == 0xFEFF)
        return 0;
    // East Asian Width W and F (Unicode 15), sorted.
    static constexpr char32_t wide[][2] = {
        {0x1100, 0x115F},   {0x231A, 0x231B},   {0x2329, 0x232A},   {0x23E9, 0x23EC},   {0x23F0, 0x23F0},
        {0x23F3, 0x23F3},   {0x25FD, 0x25FE},   {0x2614, 0x2615},   {0x2648, 0x2653},   {0x267F, 0x267F},
        {0x2693, 0x2693},   {0x26A1, 0x26A1},   {0x26AA, 0x26AB},   {0x26BD, 0x26BE},   {0x26C4, 0x26C5},
        {0x26CE, 0x26CE},   {0x26D4, 0x26D4},   {0x26EA, 0x26EA},   {0x26F2, 0x26F3},   {0x26F5, 0x26F5},
        {0x26FA, 0x26FA},   {0x26FD, 0x26FD},   {0x2705, 0x2705},   {0x270A, 0x270B},   {0x2728, 0x2728},
        {0x274C, 0x274C},   {0x274E, 0x274E},   {0x2753, 0x2755},   {0x2757, 0x2757},   {0x2795, 0x2797},
        {0x27B0, 0x27B0},   {0x27BF, 0x27BF},   {0x2B1B, 0x2B1C},   {0x2B50, 0x2B50},   {0x2B55, 0x2B55},
        {0x2E80, 0x303E},   {0x3041, 0x33FF},   {0x3400, 0x4DBF},   {0x4E00, 0x9FFF},   {0xA000, 0xA4CF},
        {0xA960, 0xA97F},   {0xAC00, 0xD7A3},   {0xF900, 0xFAFF},   {0xFE10, 0xFE19},   {0xFE30, 0xFE6F},
        {0xFF00, 0xFF60},   {0xFFE0, 0xFFE6},   {0x16FE0, 0x16FE4}, {0x17000, 0x18CD5}, {0x1B000, 0x1B2FB},
        {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A}, {0x1F200, 0x1F202},
        {0x1F210, 0x1F23B}, {0x1F240, 0x1F248}, {0x1F250, 0x1F251}, {0x1F260, 0x1F265}, {0x1F300, 0x1F64F},
        {0x1F680, 0x1F6FF}, {0x1F7E0, 0x1F7EB}, {0x1F7F0, 0x1F7F0}, {0x1F90C, 0x1F9FF}, {0x1FA70, 0x1FAFF},
        {0x20000, 0x2FFFD}, {0x30000, 0x3FFFD},
    };
    size_t lo = 0, hi = sizeof(wide) / sizeof(wide[0]);
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (c > wide[mid][1])
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < sizeof(wide) / sizeof(wide[0]) && c >= wide[lo][0])
        return 2;
    return 1;
}

// The columns of `text` from byte `i` on, past its ASCII prefix.
inline int text_columns_from(std::string_view text, size_t i, int cols) {
    while (i < text.size()) {
        const unsigned char b = static_cast<unsigned char>(text[i]);
        if (b < 0x80) {
            ++cols;
            ++i;
            continue;
        }
        const size_t len = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
        if (len == 1 || i + len > text.size()) {
            ++cols;
            ++i;
            continue;
        }
        char32_t c = b & (len == 2 ? 0x1F : len == 3 ? 0x0F : 0x07);
        bool ok = true;
        for (size_t k = 1; k < len && ok; ++k) {
            const unsigned char cb = static_cast<unsigned char>(text[i + k]);
            ok = (cb & 0xC0) == 0x80;
            c = (c << 6) | (cb & 0x3F);
        }
        if (!ok) {
            ++cols;
            ++i;
            continue;
        }
        cols += char_columns(c);
        i += len;
    }
    return cols;
}

// The columns `text` (one line) takes: column_limit and the aligned columns
// count these, not bytes, so a line of Hangul or of accented names measures
// what it shows.  A byte that is not valid UTF-8 takes one column.
inline int text_columns(std::string_view text) {
    // Most text is ASCII: a column a byte.
    for (size_t i = 0; i < text.size(); ++i)
        if (static_cast<unsigned char>(text[i]) >= 0x80)
            return text_columns_from(text, i, static_cast<int>(i));
    return static_cast<int>(text.size());
}

// The byte of `line` that column `col` starts at (its size past the end).
inline size_t byte_at_column(std::string_view line, int col) {
    size_t b = 0;
    for (int c = 0; b < line.size() && c < col;) {
        size_t n = b + 1;
        while (n < line.size() && (static_cast<unsigned char>(line[n]) & 0xC0) == 0x80)
            ++n;
        c += text_columns(line.substr(b, n - b));
        b = n;
    }
    return b;
}

// The columns of the last line of `text`, after its last line break.
inline int last_line_columns(std::string_view text) {
    const size_t nl = text.rfind('\n');
    return text_columns(nl == std::string_view::npos ? text : text.substr(nl + 1));
}

// Where a column ends up after what is printed from it: `by` columns further on,
// and never before column `least`.  Text of one line moves it by its width.  A
// comment of several lines ends at a column of its own (`least`), wherever it
// starts, or moves its last line along with its first, down to the margin.
struct ColumnMove {
    static constexpr int kFixed = -(1 << 28); // `by` of what ends at `least` from any column
    int by{0};
    int least{0};
    int from(int column) const { return std::max(least, column + by); }
    bool fixed() const { return by == kFixed; }
    // This move, and `next` after it.
    ColumnMove then(const ColumnMove& next) const {
        return {fixed() || next.fixed() ? kFixed : by + next.by, std::max(next.least, least + next.by)};
    }
};

// What a token takes on the lines it is on (token_extent()).
struct TokenExtent {
    int first; // the width of its first line
    bool spans_lines;
    ColumnMove move; // from where it starts to where its last line ends
    // The furthest column its first and last lines reach.
    int reach(int column) const { return std::max(column + first, move.from(column)); }
};

// A line as tokens go on it: the column it is at, and the furthest one it
// reached (TokenExtent::reach()).
struct LineExtent {
    int column;
    int furthest{0};
    void place(int gap, const TokenExtent& token) {
        column += gap;
        furthest = std::max(furthest, token.reach(column));
        column = token.move.from(column);
    }
};

// -----------------------------------------------------------------------------
// Immutable fact layers
// -----------------------------------------------------------------------------
// Rule: a field belongs here only if it is a fact, not a formatter decision.
// These facts are derived from lexing/parsing/source observation, do not depend
// on formatter options, and are stable across pass ordering.  Formatting passes
// may read them freely, but only the early collection/analysis stage populates
// them.

// 1. LexemeFacts: pure lexer output / lexical identity.  This replaces the old
// previous flat lexeme holder because these fields are immutable facts about
// the lexeme itself.
enum class CommentLexemeKind {
    None,
    Line,
    Block,
};

// The role `[format.macros]` gives a macro by name.  `None`: no list names
// it, and the formatter keeps it an expression-like leaf.
enum class MacroRole : uint8_t {
    None,
    ObjectLikeExpr,
    FunctionLikeExpr,
    StatementLike,
    DeclarationLike,
    ControlFlowLike,
    BlockBeginLike,
    BlockEndLike,
    StatementTerminatorLike,
};

// The `[format.macros]` lists, looked up by a macro's spelling.  The lexer
// asks for each macro's role (LexemeFacts::macro_role); MacroPass asks
// whether its arguments are whitespace sensitive.
struct MacroClassifier {
    std::unordered_set<std::string> object_like_expr;
    std::unordered_set<std::string> function_like_expr;
    std::unordered_set<std::string> statement_like;
    std::unordered_set<std::string> declaration_like;
    std::unordered_set<std::string> control_flow_like;
    std::unordered_set<std::string> statement_terminator_like;
    std::unordered_set<std::string> block_begin_like;
    std::unordered_set<std::string> block_end_like;
    std::unordered_set<std::string> whitespace_sensitive;

    explicit MacroClassifier(const MacroOptions& m) {
        auto add = [](std::unordered_set<std::string>& dst, const std::vector<std::string>& src) {
            for (const auto& n : src) {
                std::string s = n;
                if (!s.empty() && s[0] == '`') s = s.substr(1);
                dst.insert(s);
            }
        };
        add(object_like_expr,  m.object_like_expr);
        add(function_like_expr, m.function_like_expr);
        add(statement_like,    m.statement_like);
        add(declaration_like,  m.declaration_like);
        add(control_flow_like, m.control_flow_like);
        add(statement_terminator_like, m.statement_terminator_like);
        add(block_begin_like,  m.block_begin_like);
        add(block_end_like,    m.block_end_like);
        add(whitespace_sensitive, m.whitespace_sensitive);
    }

    static std::string extract_name(const std::string& raw_text) {
        std::string name = raw_text;
        if (!name.empty() && name[0] == '`') name = name.substr(1);
        size_t end = 0;
        while (end < name.size() && (std::isalnum((unsigned char)name[end]) || name[end] == '_' || name[end] == '$'))
            ++end;
        return name.substr(0, end);
    }

    // A name in more than one list takes the first role here.  A macro no
    // list names is MacroRole::None: unknown macros are safest as
    // expression-like leaves, which keeps the formatter from inventing
    // statement, declaration or block structure for an expansion the lexer
    // does not know.  Users opt into stronger roles with [format.macros].
    MacroRole role(const std::string& raw_text) const {
        std::string name = extract_name(raw_text);
        if (function_like_expr.count(name)) return MacroRole::FunctionLikeExpr;
        if (object_like_expr.count(name))   return MacroRole::ObjectLikeExpr;
        if (block_end_like.count(name))    return MacroRole::BlockEndLike;
        if (block_begin_like.count(name))  return MacroRole::BlockBeginLike;
        if (control_flow_like.count(name)) return MacroRole::ControlFlowLike;
        if (statement_terminator_like.count(name)) return MacroRole::StatementTerminatorLike;
        if (declaration_like.count(name))  return MacroRole::DeclarationLike;
        if (statement_like.count(name))    return MacroRole::StatementLike;
        return MacroRole::None;
    }

    bool is_whitespace_sensitive(const std::string& raw_text) const {
        return whitespace_sensitive.count(extract_name(raw_text)) > 0;
    }
};

struct LexemeFacts {
    slang::parsing::TokenKind kind{slang::parsing::TokenKind::Unknown};

    std::string text;
    // The columns `text` takes (text_columns()), kept by token_width() the
    // first time it is asked: widths are measured over and over.
    mutable int columns{-1};
    slang::syntax::SyntaxKind directive_kind{slang::syntax::SyntaxKind::Unknown};

    slang::SourceRange range;

    bool is_directive{false};
    // A conditional directive in one branch run's copy of the stream
    // (formatter_branches.hpp): the run holds one branch of its chain, so
    // there is no branch state to save or restore at it.
    bool branch_resolved{false};
    bool is_whitespace_sensitive{false};

    // An escaped identifier (`\\data[0] `), a macro's name included, is terminated by whitespace, not by
    // the end of its own spelling, so the separator that follows it belongs to
    // the name.  Spacing rules that would otherwise close the gap must leave at
    // least one separator here, or re-lexing glues the next token onto the
    // identifier and the safety net aborts the whole file.
    bool is_escaped_identifier{false};

    // Part of an attribute instance `(* ... *)`, delimiters included.  slang's
    // lexer has no `(*` token -- the parser reconstructs attributes from an
    // OpenParenthesis immediately followed by a Star -- so the adjacency is
    // recorded here, where byte positions are known, rather than re-derived by
    // a pass from input trivia.
    bool in_attribute_instance{false};

    // A piece of a based literal's value after its base marker.  slang lexes
    // `4'b1??0` as `4`, `'b`, `1`, `?`, `?`, `0` and its parser joins the
    // pieces back only while no trivia separates them -- a spaced `?` is the
    // conditional operator.  Membership is therefore decided by byte
    // adjacency, recorded here where byte positions are known; the formatter
    // keeps these pieces closed up, so the fact survives re-lexing.
    bool continues_vector_literal{false};

    // No code follows the token on its source line, only comments at most.
    // Read for two things: an unknown macro that ends its line where an item
    // can start is an item of its own (StructureParser::decide(),
    // formatter_items.hpp), as a comment is own-line or trailing by where it
    // was written; and with no column limit, a line break the user wrote
    // where clang-format keeps one stays (WrapPass::read_input_breaks()).
    bool ends_source_line{false};

    // The role `[format.macros]` gives a macro invocation (a code
    // MacroUsage; None on every other token).  Set by the lexer, so it is
    // there before SyntaxPass and the same on every copy of the stream.
    MacroRole macro_role{MacroRole::None};

    // The symbols of a UDP `table` row on one source line, up to its `;` or a
    // comment, kept as one token with their source
    // spelling.  A row written over several lines, or around a comment, has
    // one for each part and keeps its line breaks.  Rows are grids people
    // align by hand (`0  (01) : ? : 0`), and splitting them into symbols let
    // spacing close `(1?)` up to `(1 ?)` and flatten every column.  The row's
    // text is carried through like the inside of a block comment; only its
    // indentation is formatted.
    bool is_table_row{false};

    // Comment spelling is a lexical fact.  Formatting passes should not peek at
    // token text to distinguish `//` from `/* ... */`; doing so couples policy
    // to source spelling and has caused non-idempotent comment handling bugs.
    CommentLexemeKind comment_kind{CommentLexemeKind::None};

    // Format on/off markers are also lexical facts collected at the same place
    // that recognizes the configured marker comments.  Downstream layers should
    // not re-run regex/string matching over immutable token text.
    bool is_format_off_marker{false};

    // Raw body between a format-off marker and the matching format-on marker.
    // This is stronger than ordinary whitespace-sensitive macro text: the
    // formatter must not interpret comments, directives, macro calls, or blank
    // lines inside this region at all.  The renderer emits this token verbatim.
    bool is_disabled_region_body{false};

    // The conditional directives a format-off region hides, in source order:
    // those of a chain that opens or closes outside it (an `elsif/`else/`endif
    // it did not open; for a chain it leaves open, its `ifdef/`ifndef and own
    // `elsif/`else).  branch_runs() acts on them where the region stands.
    std::vector<slang::syntax::SyntaxKind> hidden_directives;
};

// What a bracket opens, decided once by SyntaxPass and set on the opener and
// its matching_token alike.  Each bracket has exactly one kind.
enum class BracketKind : uint8_t {
    None,
    ArgList,            // `f(a, b)`, `new(a)`, `sub u (...)`: a call-shaped list
    PortList,           // `module m (input a);`
    ParamList,          // any `#(` of no kind below: a specialization, a type's parameters
    SubroutineFormals,  // `function void f(int a);`, and the formals of a declared
                        // `sequence s(a)`, `property p(a)`, `let f(a)`, `covergroup g(int a)`,
                        // `checker c(logic a)`
    Concat,             // `{a, b}`, and any `{` of no other kind
    Replication,        // the inner `{` of `{4{a}}`
    Pattern,            // `'{a: 1}`
    Dimension,          // `[7:0]`, and any `[` of no other kind (selects too)
    Repetition,         // an SVA repetition `[*3]`, `[->2]`, `[=1]`, `[+]`
    BraceBlock,         // a statement block: `with { x < 4; }`, a constraint's `if (c) {`
    StructBody,         // `struct packed { logic a; }`
    Grouping,           // `(a + b)`, and any `(` of no other kind
    EventList,          // the `(` after `@`: `@(posedge clk)`, `covergroup g @(e)`
    ControlHeader,      // `if (c)`, `for (...)`, `case (s)`, `wait (e)` -- not an
                        // intra-assignment `repeat (n)`, which times its assignment
    Strength,           // a drive or charge strength, `(strong0, weak1)`
    Stream,             // the `{` of a stream concatenation, `{<<8{x}}`
    EnumBody,           // `enum {A, B}` -- not a member value's `{2'b0, 2'b1}`
    ModportPorts,       // a modport item's own `(`: `modport a (input x), b (...)`
    ConstraintBrace,    // `constraint c {`, a `dist {...}` list, a coverpoint's bins body
                        // `coverpoint x {`; the first and last are statement blocks
                        // (ScopeOpen), a `dist` list is not
    ParameterPorts,     // a declaration's own: `module m #(int W = 8)`, `class c #(type T = int)`
                        // -- not `extends p #(T)` or a port's `t #(1) x`, each a ParamList
    InstancePorts,      // an instance's connections: `sub u (.a(a))`, `sub u2 (a), u3 (b)`,
                        // `u_arr[3:0] (...)`, a `bind`'s instance
    GateTerminals,      // a named gate primitive's terminals: `and g1 (y, a, b)`
    InstanceParams,     // an instance's parameter overrides: `sub #(.W(8)) u (...)`
};

// A `#(`: any ParamList, a declaration's own parameter ports, an instance's
// overrides.
constexpr bool is_parameter_list(BracketKind k) {
    return k == BracketKind::ParamList || k == BracketKind::ParameterPorts || k == BracketKind::InstanceParams;
}

// A `(` that opens a list -- a call's arguments, a port list, a `#(...)`, a
// subroutine's formals, a modport item's ports, an instance's connections, a
// gate's terminals -- rather than a grouping, an event list, a control header
// or a strength.
constexpr bool is_paren_list(BracketKind k) {
    return k == BracketKind::ArgList || k == BracketKind::PortList || is_parameter_list(k) ||
           k == BracketKind::InstancePorts || k == BracketKind::GateTerminals ||
           k == BracketKind::SubroutineFormals || k == BracketKind::ModportPorts;
}

// What a token does where it stands, decided once by SyntaxPass.  Most tokens
// have no role; each has at most one.
//
// A role and a BracketKind can describe the same `(`: MacroArguments,
// ArrayNewInit, LoopHeaderOpen, ForHeaderOpen, IfHeaderOpen and
// CaseHeaderOpen are roles on a `(` that also has a bracket kind.  Both stay.  The role says what the token does in its
// item (what it follows, so how it spaces and aligns); the kind says what the
// list is (what its contents are).  A consumer reads the one it asks about.
enum class TokenRole : uint8_t {
    None,
    CaseItemColon,       // the `:` ending a case item's labels, `` `OP, 4'hc: ``, `default:`
    BlockNameColon,      // `begin : b`, `end : b`, `fork : f`, `endmodule : m` -- never after `}`
    LabelColon,          // after a statement or item label: `a_x: assert ...`, `cp: coverpoint x;`
    PatternKeyColon,     // after a pattern's key: `'{default: 0}`, `matches '{a: .x}`
    UseClauseColon,      // a config `use` clause's `lib.cell:cfg`
    MinTypMaxColon,      // `#(1:2:3)`, a specify path delay `= (1:2:3)`, a timing check limit
    TernaryQuestion,     // a conditional's `?` -- not a digit of `4'b1?0`
    TernaryColon,        // the `:` answering a `?`, inside `[...]` too (`a[c ? 1 : 0]`)
    RangeColon,          // any other `:` inside `[...]`: `[7:0]`
    DelayHash,           // a delay's `#`: `#5`, `#d`, `` #`DLY ``, and before `(` in a
                         // statement (`#(d) x = 1;`, `x = #(d) y;`, `assign #(1) a = b;`),
                         // whose `(` is then a Grouping
    ParameterHash,       // any other `#` before `(`: `sub #(8) u`, `cls#(8)::f()`, `wire #(1) w`
    EventControl,        // any `@` but a sampling event's
    SamplingEvent,       // `covergroup g @(e);`, `clocking cb @(e);`
    NamedItemDot,        // a named item's `.` after `(`, `,`, a port direction, a pattern
                         // key's `:` or `tagged Name`: `(.a(x)`, `input .a(addr)`, `tagged V .n`
    StreamOperator,      // the `<<`/`>>` right after a stream concatenation's `{`
    StreamOperand,       // the `{` of a stream's operand, after the operator and any slice
                         // size: the inner `{` of `{<<8{x}}`, `{<<(W + 1){x}}`
    BlockItemSemicolon,  // a `;` at a statement-block brace's own depth: `with { a; b; }`
    ForHeaderSemicolon,  // any other `;` inside parentheses: a `for` header's clauses
                         // (and a macro argument's or a property's `;`)
    ForkBlock,           // a `fork` that opens a block -- not `wait fork`, `disable fork`
    Process,             // `initial`/`always*`/`final` opening a procedural block -- not a
                         // deferred assertion's `final`, not `always` in a property
    PropertyOperator,    // `if`/`else` in a property, its `case`/`endcase` inside
                         // parentheses; `if`/`else`/`repeat` in a randsequence production
    Prototype,           // a `function`/`task` with no body (`extern`, `pure virtual`, DPI
                         // `import`/`export`, a modport's `import`), `typedef class`
    DesignUnitOpen,      // a `module`/`interface`/`package`/`program`/`class`/`checker`/
                         // `config`/`primitive` starting a unit -- not `interface class`,
                         // `virtual interface`, `extern module`, an interface port's type
    DoWhileWhile,        // the `while` closing a `do`: `do x++; while (c);`
    IntraAssignRepeat,   // the `repeat` timing an assignment: `q <= repeat (2) @(e) d;`
    ScopeOpen,           // any other token that indents what follows until its closer:
                         // `begin`, `case`, a non-prototype `function`, a declaring
                         // `clocking`, a statement-block `{` (a BraceBlock, a constraint
                         // or coverpoint body, or a struct body).  A ForkBlock
                         // opens one too.
    ScopeClose,          // a closer of the block keywords (ClosesBlock): `end`,
                         // `endcase`, `endfunction`, ...; `join`/`join_any`/`join_none`,
                         // which close a ForkBlock; `endclass`, `endchecker`,
                         // `endconfig`, `endprimitive`; a ScopeOpen `{`'s `}`.  Not
                         // `endmodule`/`endinterface`/`endpackage`/`endprogram`
                         // (OuterClose), nor a PropertyOperator `endcase`.
    MacroArguments,      // the `(` right after a macro, opening its arguments: `` `M(a) ``
    ArrayNewInit,        // the `(` right after `new[n]`: an array's initializer, `new[10](a)`
    LoopHeaderOpen,      // the `(` right after `foreach`/`while`/`repeat` (LoopWithHeader)
    ForHeaderOpen,       // the `(` right after `for`: a loop header too,
                         // the one whose clauses clang-format's line breaker treats apart
    IfHeaderOpen,        // the `(` right after `if`, a property's and a constraint's too
    CaseHeaderOpen,      // the `(` right after `case`/`casex`/`casez`/`randsequence`
                         // (CaseHeaderBreak), whose header the items follow -- not a
                         // PropertyOperator `case`, nor one inside parentheses
    RandJoin,            // a production's `join` (lexed as a word): the word after `rand`
                         // before `(`, `rand join (0.5) a b`
    TaggedMember,        // the member name after `tagged`: `tagged Valid .n`, `tagged P '{a}`
    NonblockingAssign,   // a `<=` that is its item's assignment: `q <= d;` -- not one inside
                         // a delimiter or after another assignment operator, nor one with
                         // no left operand (a PrefixOperator)
    RelationalLessEqual, // any other `<=`: `if (a <= b)`, `x = a <= b;`
    PrefixOperator,      // an operator with no left operand -- after nothing that can end
                         // an operand: a unary `-a`, `a - -b`, `~^x`, `++i`; a binary-only
                         // kind there too (`%` after `;`, the `*` of `@*`); and a `<=` that
                         // would be a NonblockingAssign (`q = 1;` then `<= d;`), which still
                         // assigns.  Read with the token's kind: only a unary-capable kind
                         // binds to its operand.
    StatementAssign,     // any other assignment operator of an item that declares nothing, the first
                         // one outside its brackets: `y = a;`, `x += 1;`, `assign y = a;`,
                         // `parameter W = 8;`, `bins b = {1};` -- an item's `<=` is a
                         // NonblockingAssign; read through assigns()
    TrailingDimensionOpen,  // the `[` of a declarator's unpacked dimension: `logic m [4];`
    MacroItemEnd,        // the last token of a macro invocation (the macro, or its arguments'
                         // `)`) that ends its item with no `;` of its own: `` `uvm_info(...) ``,
                         // `` `NOP `` -- and, in a list, the element it is (`.a(a),` / `` `PORTS `` /
                         // `.c(c)`).  What follows starts a new item (or element).
    MacroBlockBegin,     // the last token of a block-begin macro's invocation: what follows is the
                         // block's first item, on a line of its own
    MacroLineBreak,      // the last token of an unconfigured macro the user ended a line after,
                         // before a line that continues its item (`` assign y = `A `` / `+ b;`):
                         // the break stands
    ExpressionMacroEnd,  // the last token of a macro invocation inside an expression that another
                         // invocation follows directly (`` x = `X(a) `X(b) ``): the calls supply
                         // their own operators, so the line may end between them (one the user
                         // ended a line after is a MacroLineBreak: the break stands)
    ItemComma,           // a `,` at the depth its item or brace-body member starts at: between
                         // declarators, instances, modport items, case labels (`logic a, b;`,
                         // `sub u1 (...), u2 (...);`)
    ListComma,           // any other `,`: between the elements of the bracket it is in (`f(a, b)`)
    EventSeparator,      // the `or` or `,` between two events: `@(a or b)`, `@((a, b) or c)`
    DeclarationStart,    // the first token (past attributes) of an item or brace-body member that
                         // declares variables var_declaration lines up: `logic [7:0] a;`,
                         // `my_t b = 1;`, `const int c = 2;` (not `memory u();`, `a[i] <= d;`)
    DeclarationEnd,      // the `;` that ends what a DeclarationStart starts, or a port declared in
                         // a body: `logic a;`, `input logic b;`
    PortDirection,       // the direction a port starts with, past attributes, in a header or in a
                         // body: `input logic a`, `output .b(x)` -- not a clocking signal's or a
                         // subroutine formal's
    PortTypeName,        // what a header's port with no direction starts with when its type is a
                         // name: `bus_if.master m`, `interface.slave s`, `my_t x`
    HeaderImport,        // the `import` of a module header's own import, `module m import p::*; (...)`
                         // -- not a module item's, a package's or a DPI one
    PackedDimensionOpen, // the `[` such a declaration's packed dimension starts at, after its type,
                         // and that of a port declared in a body, `input logic [7:0] a;`
    EnumValueAssign,     // the `=` before an enum member's value: `enum {A = 1, B}` -- not one in a
                         // macro's arguments, `` `MEMBER(n = 1) ``
    ModportDirection,    // what a modport's list element starts with, past attributes: `input a`,
                         // `import f`, `clocking cb` -- not the `.b(x)` or `c` that goes on with
                         // the direction before it
    DeclaratorName,      // the name of each of its declarators, and of a port in a header: the `a` and
                         // `b` of `logic a, b [2];` (the macro, when one spells the name:
                         // `` logic `CAT(a, _q); ``; not the one in `` logic a `KEEP; ``)
    InitializerAssign,   // the `=` before a declarator's initializer: `int c = 2;`
    ConnectionOpen,      // the `(` of a named connection or parameter override: `.a(x)`, `#(.W(8))`
                         // -- not one of `.a` or `.*`
};

// A token that indents what follows until its ScopeClose: a ScopeOpen, or a
// ForkBlock, which keeps its own role.  Read through opens_scope(const Tok&).
constexpr bool opens_scope(TokenRole r) { return r == TokenRole::ScopeOpen || r == TokenRole::ForkBlock; }


// What parts the elements of an item or a list: a `,`, or an event list's `or`.
constexpr bool separates(TokenRole r) {
    return r == TokenRole::ItemComma || r == TokenRole::ListComma || r == TokenRole::EventSeparator;
}

// clang's TT_ConditionalExpr: a conditional's `?` (not a digit of `4'b1?0`)
// and the `:` answering it, inside `[...]` too.
constexpr bool is_conditional(TokenRole r) {
    return r == TokenRole::TernaryQuestion || r == TokenRole::TernaryColon;
}

// What an item is, or the part of one a token is in (StructureParser,
// formatter_items.hpp).  `l1: x = 1;` is one item: `l1` and its `:` are its
// Label part, the rest its Statement part.  None only on a token no item owns.
enum class ItemKind : uint8_t {
    None,
    Statement,      // `x = 1;`, `assign a = b;`, a process keyword with a brace-less body
    Declaration,    // `wire a;`, `logic [7:0] q;`, `T x;`, a prototype
    Instance,       // `sub u (...);`, `and g (...);`
    CaseItem,       // a case item's labels through its colon: `A, B:`, `default:`
    Label,          // a statement label and its colon, before the item it names
    Attribute,      // `(* keep *)` before an item
    MacroItem,      // a macro invocation that is a whole item: `` `uvm_info(...) ``
    BlockHeader,    // what opens a block or owns a body: `module m (...);`, `if (c)`,
                    // `always_ff @(posedge clk) begin`, `else`, `do`, `case (s)`
    BlockFooter,    // what closes a block: `end : b`, `endcase`, `endmodule`, `}`
    DirectiveLine,  // a directive between items
    CommentLine,    // an own-line comment between items
    Unknown,        // what the parser does not recognise, up to a `;`, a block
                    // keyword or a closer
};

// What a header item owns (StructureParser), on the header's first token.
// The parser decides it where it opens the header's frame; consumers read it.
enum class ItemBody : uint8_t {
    None,       // nothing: the item is no header
    Block,      // a block, its items up to the footer that closes it: `if (c) begin`,
                // `case (s)`, `module m;`, `constraint c {`, a block macro
    BraceLess,  // a brace-less body: the next item, one level deeper -- `if (c) x = 1;`,
                // `always_comb x = 1;`, `A: x = 1;`, `else`, `do`, `forever`
    Action,     // an assertion's action: the next item, at the assertion's own level
};

// 2. SyntaxFacts: parser-ish truth.  These are not formatting policy; matching
// delimiters, items, and syntactic containment are true independent of
// where the formatter later chooses to put spaces or newlines.
struct SyntaxFacts {
    size_t matching_token{npos};
    // The innermost bracket (`(`, `[`, `{`, `'{`) open before this token and
    // not closed before it, or npos -- also npos past a close with no match.
    size_t enclosing_open{npos};
    // What this bracket opens (BracketKind); None on any other token.
    BracketKind bracket{BracketKind::None};
    // What this token does where it stands (TokenRole).
    TokenRole role{TokenRole::None};
    // On a macro's arguments' `(` (MacroArguments): a `;` in them, at their
    // own depth or in braces there, ends a statement or a body's item,
    // `` `M(a = 1; b = 0;) ``, `` `M(cp : coverpoint x { bins b = {0}; }) ``
    // -- the arguments hold statements, which the item walk does not split
    // into items, rather than a call's argument expressions.
    bool holds_statements{false};

    int paren_depth{0};
    int bracket_depth{0};
    int brace_depth{0};
    // Inside a bracket of an expression: a `(`, a `[`, or a `{` that opens no
    // body (a concatenation, a pattern, a set), at any distance --
    // `f(r.randomize() with { a; })`, `'{r.randomize() with { a; }, b}`.  A
    // statement block there is an operand of the expression, laid out on its
    // line or by WrapPass's search (WrapMetadata::breaks_block), not as a
    // block between statements.  The opener itself is outside, its closer
    // inside; an enum body's members are inside too (no block stands there).
    bool in_expression_bracket{false};

    bool in_covergroup{false};
    bool in_modport{false};
    // Between a clocking declaration's header and its `endclocking`.  Its
    // `input v;` / `output a, b;` items are clocking signals, not ports.
    bool in_clocking_block{false};
    // Inside a property or sequence expression: the parentheses of
    // `assert property (...)` / `cover sequence (...)` / `expect (...)`, or a
    // `property`/`sequence` declaration through its end keyword.  `if`/`else`
    // and `case` there are property operators, not statements.
    bool in_property_expr{false};
    // In a randsequence production, outside its `{ ... }` code blocks:
    // `first: if (a) x else y;`.  `if`, `else` and `repeat` there choose
    // between productions; they control no statement.
    bool in_production{false};

    // Items, written by StructureParser (SyntaxPass's second step) on every
    // token: code, comments, directives and verbatim text alike.
    // item_first: the first token of the item this token is in, its prefixes
    // (label, attributes) included -- the item's identity.  item_parent: the
    // first token of the header item that owns the item (a block's or a
    // body's header), npos at the top.  starts_item: true exactly on an
    // item_first token.  item_kind: the kind of the token's own part.
    // item_level: nesting -- design unit 0, each block, brace-less body and
    // case item body one deeper; a footer stands at its header's level.
    size_t item_first{npos};
    size_t item_parent{npos};
    ItemKind item_kind{ItemKind::None};
    bool starts_item{false};
    uint16_t item_level{0};
    // On an item's first token: what the item owns as a header (ItemBody).
    ItemBody item_body{ItemBody::None};
    // On a control directly in a statement block inside an expression's bracket
    // (`with { if (a) x < 1; else y < 2; }`), which the item walk crosses
    // whole, so no item there owns a body: the first code token of the
    // brace-less body it owns -- after an `if`'s, a `for`'s or a loop's
    // header, after an `else` (not an `else if`'s `if` with no
    // comment between, nor a block's `{`);
    // npos on every other token.
    size_t nested_body{npos};
    // A brace body the item walk crosses whole -- a struct or union body, a
    // statement block inside an expression's bracket (`if (x.randomize() with {...})`)
    // -- holds members that are no items.  On a member's first token: its
    // kind, as an item starting there would have; None on every other token.
    // A nested_body is a member too, as a brace-less body outside is an item.
    ItemKind member_kind{ItemKind::None};
    // Block nesting of the token itself, for its line's indent: item_level,
    // one more for each block opened before it in its own item and still open
    // there (a struct body, `with {` in parentheses, a `begin` in a macro
    // argument, the block its own header opens: `begin` / `: name`), and
    // one more for each nested_body it is in.  A block's opener and its
    // closer stand at the level around it; a module header's own `#` and port
    // list `(` at its keyword's, and its `import` one deeper.
    uint16_t block_level{0};
    // In the body of an outermost design unit, past its opening keyword: the
    // level default_indent_level_inside_outmost_block = 0 takes away.
    bool in_outer_unit{false};
};

// Does this token assign for its item?  Each item has one such operator at
// most.  A `<=` in a case item's label (`a <= b: y = 1;`) compares.
constexpr bool assigns(const SyntaxFacts& s) {
    return s.item_kind != ItemKind::CaseItem &&
           (s.role == TokenRole::StatementAssign || s.role == TokenRole::NonblockingAssign);
}

// 3. TopologyFacts: stable graph-ish structural labels that make later passes
// simpler.  Example: an opening parenthesis can be known to start an argument
// list without deciding whether that list is rendered on one line or many lines.
struct TopologyFacts {
    // Set on every `(`, each by one forward walk in SyntaxPass, so a long
    // statement does not cost a backward scan per `(` (O(n^2) in its calls).
    // header_keyword: the `module`/`interface`/`program` keyword whose header
    // holds this `(` (find_header_keyword_before), or npos.  Also on every
    // `import` and `#`: the keyword whose header holds the `import` (`module
    // m import p::*; (...)`) or whose parameter ports the `#(` opens.
    // after_subroutine_keyword: a `function`/`task` keyword comes after the
    // last `;` before this `(`.
    size_t header_keyword{npos};
    bool after_subroutine_keyword{false};
    // On the `(` of a named item, `.clk(` or `.x(`: the `(` of the list the
    // item is in -- an instance's ports, a `#(...)`, or a call's arguments.
    size_t named_item_list{npos};
};

// 4. InputTriviaFacts: observation of original whitespace.  These are facts
// about the input, useful as heuristics.  Correctness should not depend on them
// as rendered columns or indentation policy.
struct InputTriviaFacts {
    int original_newlines_before{0};
    bool starts_original_line{false};
    int original_column{0};
};


// 5. CommentFacts: frozen comment classification.  Comments are classified once
// before formatting decisions.  That prevents comment layout from oscillating
// when a later pass moves surrounding code.
enum class CommentRole {
    None,
    Trailing,
    OwnLine,
};

// The code a trailing block comment belongs to, when that is the code after it.
enum class CommentLead {
    None,    // the code before it, or its own line's
    Item,    // it began its source line after a comma, with code after it on that
             // line: `a,` / `/* x */ b`
    Operand, // it is between a binary operator and its operand: `a + /* x */ b`
};

struct CommentFacts {
    CommentRole role{CommentRole::None};
    // It trails a `,` and nothing followed it on its source line: `a, /* x */` at the
    // end of a line describes `a`, while `a, /* x */ b` leads `b`.  So the line ends
    // after it in the output too.  With `role` and `lead` this is the whole of what
    // comment placement may know about the original layout.
    bool ends_item{false};
    CommentLead lead{CommentLead::None};
    // Where an own-line block comment spanning lines began on its source line, in
    // characters.  Its later lines are laid out relative to that column, so
    // when the first line is re-indented they have to move by the same
    // amount; -1 for every other comment.
    int source_column{-1};
};

// -----------------------------------------------------------------------------
// Mutable formatting data
// -----------------------------------------------------------------------------
// Every family below has exactly one writer pass.  These fields are formatter
// intent; only the renderer turns them into whitespace.
enum class WrapListKind {
    None,
    FunctionBlock,
    FunctionHanging,
    ModuleParametersBlock,
    ModuleParametersHanging,
    InstanceParametersBlock,
    InstanceParametersHanging,
    ModulePorts,
    InstancePorts,
    FunctionDeclBlock,
    FunctionDeclHanging,
    EnumBody,
    BraceBlock,
    ModportBody,
    // A concatenation `{` or pattern `'{` broken one element per line,
    // each lined up after the brace (clang-format AlignAfterOpenBracket).
    ConcatenationHanging,
};

struct WrapMetadata {
    bool must_break_before{false};
    bool must_break_after{false};
    bool continuation{false};

    // Written only by WrapPass; read by Indent/Align/Spacing to assign the
    // concrete layout for already-classified multiline delimiter groups.
    WrapListKind list_kind{WrapListKind::None};
    size_t list_open{npos};
    // On a line of a broken list (an item, its own-line comment, the `)`):
    // the line's indent and the token it was measured from, which
    // IndentPass takes as the line's.  -1: the line follows its scope.
    int line_indent{-1};
    size_t indent_anchor{npos};
    // Extra spaces before the token on its line, which SpacingPass adds to
    // its gap: the cost search's padding that lines a chain of nested
    // ternaries' `?` up (`cond_a   ?` / `: cond_b ?`).
    int pad_before{0};
    // In a broken body inside an expression's bracket (breaks_block): the
    // columns its lines stand right of where IndentPass put them, so the
    // body is one indent in from the block's `}`, at the column of the line
    // the block opens on (clang's NestedBlockIndent).  IndentPass adds it.
    int indent_shift{0};
    // On the `{` of a body inside an expression's bracket (`assert (r.randomize() with
    // { a; b; })`, `#(type T = struct { ... })`): it is laid out one
    // statement or member per line, as one outside parentheses is, not kept
    // on its line.  The search of the statement around it steps over it.
    bool breaks_block{false};
    // On a statement block's `{` in a macro argument kept as text (one
    // holding statements, kept_macro_arguments()), not the argument itself:
    // the block is text of the argument and stays on its line with it.
    bool block_as_text{false};
};
// anchor_token: the token whose rendered column this indent was measured from
// (npos: the indent follows the nesting level alone).
struct IndentMetadata { int base_indent{0}; int continuation_indent{0}; size_t anchor_token{npos}; };
// indent_shift: columns AlignPass adds to a line-start token's indent.  An
// indent measured from a column (a hanging list's `(`, a block call's name)
// was measured before alignment padded the line that column is on; the shift
// moves it by the padding that lands before its IndentMetadata::anchor_token.
struct AlignMetadata { bool enabled{false}; int target_column{-1}; int indent_shift{0}; };
struct SpaceMetadata { int spaces_before{1}; };
struct BlankLineMetadata { int before{0}; };
// Where a macro ends its item is a role (TokenRole::MacroItemEnd, the item
// parser's), and a macro's configured role a lexeme fact
// (LexemeFacts::macro_role); neither is here.
struct MacroMetadata { bool suppress_wrapping{false}; };

struct MutableData {
    WrapMetadata wrap;
    IndentMetadata indent;
    AlignMetadata align;
    SpaceMetadata space;
    BlankLineMetadata blank;
    MacroMetadata macro;
};

// One immutable aggregate keeps the formatter's fact model explicit: these
// fields describe what the input is, not what the formatter decided to do.
// A block that one token opens or closes.  `keyword` is MacroUsage for a
// [format.macros] block macro, which may stand for any.
struct BlockEdge {
    slang::parsing::TokenKind keyword;
    bool closes;
};

struct ImmutableData {
    SyntaxFacts syntax;
    TopologyFacts topology;
    InputTriviaFacts input_trivia;
    CommentFacts comment;
    // What the body of a format-off region closes and leaves open for the code
    // around it, in order, as the item parser pairs it: the `end` of a `begin`
    // before the region, then a `begin` whose `end` is after it.  The body is
    // one verbatim token, so without this the block depth after it was the
    // depth before it.  Written by read_regions().
    std::vector<BlockEdge> region_edges;
};

struct Tok {
    // Lexeme facts have exactly one owner: the token itself.  They used to live
    // behind a shared_ptr, which made every collected token pay for a heap
    // allocation, a control block, and atomic refcount operations.  The facts
    // are immutable by convention after collection, but they are not shared
    // across tokens or snapshots, so embedding them keeps ownership explicit and
    // removes the allocator hot spot from large repeated formatting runs.
    LexemeFacts lex;

    ImmutableData immutable;
    MutableData mutable_;
};

inline bool opens_scope(const Tok& t) { return opens_scope(t.immutable.syntax.role); }

// Two questions about a `{`, kept apart.  opens_statement_block(): does it
// open a block of statements other than a struct body -- a BraceBlock, or a
// ConstraintBrace that is a scope (a constraint's or a coverpoint's body, not
// a `dist` list)?  opens_brace_body(): does its body hold statements or
// items -- a statement block, or a struct body?  Both read the final kinds,
// after SyntaxPass; mid-pass a BraceBlock still covers the braces
// mark_list_bodies() later makes ConstraintBrace.
inline bool opens_statement_block(const Tok& t) {
    const BracketKind k = t.immutable.syntax.bracket;
    return k == BracketKind::BraceBlock ||
           (k == BracketKind::ConstraintBrace && t.immutable.syntax.role == TokenRole::ScopeOpen);
}

inline bool opens_brace_body(const Tok& t) {
    return opens_statement_block(t) || t.immutable.syntax.bracket == BracketKind::StructBody;
}

inline bool closes_bracket(slang::parsing::TokenKind k) {
    using TK = slang::parsing::TokenKind;
    return k == TK::CloseParenthesis || k == TK::CloseBracket || k == TK::CloseBrace;
}

using TokenStream = std::vector<Tok>;

// Token k sits directly inside the list `open` opens: at its depth.
inline bool at_list_depth(const TokenStream& tokens, size_t open, size_t k) {
    const SyntaxFacts& o = tokens[open].immutable.syntax;
    const SyntaxFacts& s = tokens[k].immutable.syntax;
    const bool paren = tokens[open].lex.kind == slang::parsing::TokenKind::OpenParenthesis;
    return s.paren_depth == o.paren_depth + (paren ? 1 : 0) && s.bracket_depth == o.bracket_depth &&
           s.brace_depth == o.brace_depth + (paren ? 0 : 1);
}

// Text the formatter emits as written.
inline bool is_passthrough(const Tok& t) { return t.lex.is_whitespace_sensitive; }
// Not a comment, a directive or text emitted as written.
inline bool is_code_token(const Tok& t) {
    return t.lex.comment_kind == CommentLexemeKind::None && !t.lex.is_directive && !is_passthrough(t);
}

using TK = slang::parsing::TokenKind;

// One bit per keyword set the formatter passes used to spell out for
// themselves.  Written here once; SyntaxPass hands the table out.
enum class KeywordTrait : uint64_t {
    ControlWithHeader = uint64_t{1} << 0,
    SingleStatementControl = uint64_t{1} << 1,
    OpensBlock = uint64_t{1} << 2,
    ClosesBlock = uint64_t{1} << 3,
    OuterOpen = uint64_t{1} << 4,
    OuterClose = uint64_t{1} << 5,
    BlockDesignUnitOpen = uint64_t{1} << 6,
    ClosesDesignUnit = uint64_t{1} << 7,
    UnitLevelSync = uint64_t{1} << 8,
    ProceduralBlock = uint64_t{1} << 9,
    TypeKeyword = uint64_t{1} << 10,
    NetType = uint64_t{1} << 11,
    DeclarationLeading = uint64_t{1} << 12,
    DeclarationScope = uint64_t{1} << 13,
    StatementHeaderOwner = uint64_t{1} << 14,
    ClosesHeaderOwner = uint64_t{1} << 15,
    LoopWithHeader = uint64_t{1} << 17,
    CaseHeaderBreak = uint64_t{1} << 19,
    ConstraintControl = uint64_t{1} << 21,
    Assertion = uint64_t{1} << 22,
    FinalHostAssertion = uint64_t{1} << 23,
    OpensUnconditionally = uint64_t{1} << 24,
    StatementSync = uint64_t{1} << 25,
    ModuleLikeHeader = uint64_t{1} << 26,
    GenericCloser = uint64_t{1} << 28,
    PropertyArguments = uint64_t{1} << 29,
    TimingControl = uint64_t{1} << 30, // `@`, `#`, `##`: a control over the statement after it
};

constexpr KeywordTrait operator|(KeywordTrait a, KeywordTrait b) {
    return static_cast<KeywordTrait>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
}
// The trait names unqualified, as the passes spell them.
using enum KeywordTrait;

constexpr KeywordTrait keyword_traits(TK k) {
    switch (k) {
    case TK::IfKeyword: return ControlWithHeader | SingleStatementControl | StatementHeaderOwner | ClosesHeaderOwner | ConstraintControl;
    case TK::ForKeyword: return ControlWithHeader | SingleStatementControl | StatementHeaderOwner | ClosesHeaderOwner | LoopWithHeader;
    case TK::ForeachKeyword: return ControlWithHeader | SingleStatementControl | StatementHeaderOwner | ClosesHeaderOwner | LoopWithHeader | ConstraintControl;
    case TK::WhileKeyword: return ControlWithHeader | SingleStatementControl | StatementHeaderOwner | ClosesHeaderOwner | LoopWithHeader;
    case TK::CaseKeyword: return ControlWithHeader | OpensBlock | ClosesHeaderOwner | CaseHeaderBreak | OpensUnconditionally;
    case TK::CaseXKeyword: return ControlWithHeader | OpensBlock | ClosesHeaderOwner | CaseHeaderBreak | OpensUnconditionally;
    case TK::CaseZKeyword: return ControlWithHeader | OpensBlock | ClosesHeaderOwner | CaseHeaderBreak | OpensUnconditionally;
    case TK::RepeatKeyword: return ControlWithHeader | SingleStatementControl | StatementHeaderOwner | ClosesHeaderOwner | LoopWithHeader;
    case TK::ForeverKeyword: return SingleStatementControl | ClosesHeaderOwner;
    case TK::BeginKeyword: return OpensBlock | OpensUnconditionally | StatementSync;
    case TK::ClassKeyword: return OpensBlock | BlockDesignUnitOpen | DeclarationScope;
    case TK::FunctionKeyword: return OpensBlock | DeclarationScope;
    case TK::TaskKeyword: return OpensBlock | DeclarationScope;
    case TK::OpenBrace: return OpensBlock;
    case TK::GenerateKeyword: return OpensBlock | DeclarationScope | OpensUnconditionally | StatementSync;
    case TK::CoverGroupKeyword: return OpensBlock | DeclarationScope | OpensUnconditionally;
    case TK::PropertyKeyword: return OpensBlock | DeclarationScope | PropertyArguments;
    case TK::SequenceKeyword: return OpensBlock | DeclarationScope | PropertyArguments;
    case TK::CheckerKeyword: return OpensBlock | BlockDesignUnitOpen | OpensUnconditionally;
    case TK::ClockingKeyword: return OpensBlock | DeclarationScope;
    case TK::ConfigKeyword: return OpensBlock | BlockDesignUnitOpen | OpensUnconditionally;
    case TK::PrimitiveKeyword: return OpensBlock | BlockDesignUnitOpen | OpensUnconditionally;
    case TK::SpecifyKeyword: return OpensBlock | DeclarationScope | OpensUnconditionally;
    case TK::TableKeyword: return OpensBlock | DeclarationScope | OpensUnconditionally;
    case TK::ForkKeyword: return OpensBlock;
    case TK::RandCaseKeyword: return OpensBlock | OpensUnconditionally;
    case TK::RandSequenceKeyword: return OpensBlock | StatementHeaderOwner | CaseHeaderBreak | OpensUnconditionally;
    case TK::EndKeyword: return ClosesBlock | StatementSync | GenericCloser;
    case TK::EndClassKeyword: return ClosesBlock | ClosesDesignUnit | UnitLevelSync;
    case TK::EndFunctionKeyword: return ClosesBlock | UnitLevelSync;
    case TK::EndTaskKeyword: return ClosesBlock | UnitLevelSync;
    case TK::EndCaseKeyword: return ClosesBlock | GenericCloser;
    case TK::CloseBrace: return ClosesBlock | GenericCloser;
    case TK::EndGenerateKeyword: return ClosesBlock | StatementSync;
    case TK::EndGroupKeyword: return ClosesBlock;
    case TK::EndPropertyKeyword: return ClosesBlock;
    case TK::EndSequenceKeyword: return ClosesBlock;
    case TK::EndCheckerKeyword: return ClosesBlock | ClosesDesignUnit | UnitLevelSync;
    case TK::EndClockingKeyword: return ClosesBlock;
    case TK::EndConfigKeyword: return ClosesBlock | ClosesDesignUnit | UnitLevelSync;
    case TK::EndPrimitiveKeyword: return ClosesBlock | ClosesDesignUnit | UnitLevelSync;
    case TK::EndSpecifyKeyword: return ClosesBlock;
    case TK::EndTableKeyword: return ClosesBlock;
    case TK::JoinKeyword: return ClosesBlock | GenericCloser;
    case TK::JoinAnyKeyword: return ClosesBlock | GenericCloser;
    case TK::JoinNoneKeyword: return ClosesBlock | GenericCloser;
    case TK::ModuleKeyword: return OuterOpen | UnitLevelSync | ModuleLikeHeader;
    case TK::InterfaceKeyword: return OuterOpen | ModuleLikeHeader;
    case TK::PackageKeyword: return OuterOpen | UnitLevelSync | OpensUnconditionally;
    case TK::MacromoduleKeyword: return OuterOpen | UnitLevelSync | ModuleLikeHeader;
    case TK::ProgramKeyword: return OuterOpen | UnitLevelSync | OpensUnconditionally | ModuleLikeHeader;
    case TK::EndModuleKeyword: return OuterClose | ClosesDesignUnit | UnitLevelSync;
    case TK::EndInterfaceKeyword: return OuterClose | ClosesDesignUnit | UnitLevelSync;
    case TK::EndPackageKeyword: return OuterClose | ClosesDesignUnit | UnitLevelSync;
    case TK::EndProgramKeyword: return OuterClose | ClosesDesignUnit | UnitLevelSync;
    case TK::AlwaysKeyword: return UnitLevelSync | ProceduralBlock;
    case TK::AlwaysCombKeyword: return UnitLevelSync | ProceduralBlock;
    case TK::AlwaysFFKeyword: return UnitLevelSync | ProceduralBlock;
    case TK::AlwaysLatchKeyword: return UnitLevelSync | ProceduralBlock;
    case TK::InitialKeyword: return UnitLevelSync | ProceduralBlock;
    case TK::FinalKeyword: return UnitLevelSync | ProceduralBlock;
    case TK::LogicKeyword: return TypeKeyword | DeclarationLeading;
    case TK::WireKeyword: return TypeKeyword | DeclarationLeading;
    case TK::RegKeyword: return TypeKeyword | DeclarationLeading;
    case TK::BitKeyword: return TypeKeyword | DeclarationLeading;
    case TK::ByteKeyword: return TypeKeyword | DeclarationLeading;
    case TK::ShortIntKeyword: return TypeKeyword | DeclarationLeading;
    case TK::IntKeyword: return TypeKeyword | DeclarationLeading;
    case TK::LongIntKeyword: return TypeKeyword | DeclarationLeading;
    case TK::IntegerKeyword: return TypeKeyword | DeclarationLeading;
    case TK::RealKeyword: return TypeKeyword | DeclarationLeading;
    case TK::RealTimeKeyword: return TypeKeyword | DeclarationLeading;
    case TK::ShortRealKeyword: return TypeKeyword | DeclarationLeading;
    case TK::TimeKeyword: return TypeKeyword | DeclarationLeading;
    case TK::StringKeyword: return TypeKeyword | DeclarationLeading;
    case TK::CHandleKeyword: return TypeKeyword | DeclarationLeading;
    case TK::EventKeyword: return TypeKeyword | DeclarationLeading;
    case TK::VoidKeyword: return TypeKeyword | DeclarationLeading;
    case TK::SignedKeyword: return TypeKeyword | DeclarationLeading;
    case TK::UnsignedKeyword: return TypeKeyword | DeclarationLeading;
    case TK::PackedKeyword: return TypeKeyword | DeclarationLeading;
    case TK::TriKeyword: return NetType;
    case TK::Tri0Keyword: return NetType;
    case TK::Tri1Keyword: return NetType;
    case TK::TriAndKeyword: return NetType;
    case TK::TriOrKeyword: return NetType;
    case TK::TriRegKeyword: return NetType;
    case TK::WAndKeyword: return NetType;
    case TK::WOrKeyword: return NetType;
    case TK::UWireKeyword: return NetType;
    case TK::InterconnectKeyword: return NetType;
    case TK::Supply0Keyword: return NetType;
    case TK::Supply1Keyword: return NetType;
    case TK::AutomaticKeyword: return DeclarationLeading;
    case TK::StaticKeyword: return DeclarationLeading;
    case TK::ConstKeyword: return DeclarationLeading;
    case TK::RandKeyword: return DeclarationLeading;
    case TK::RandCKeyword: return DeclarationLeading;
    case TK::WaitKeyword: return StatementHeaderOwner | ClosesHeaderOwner;
    case TK::WaitOrderKeyword: return ClosesHeaderOwner;
    case TK::At:
        return TimingControl | ClosesHeaderOwner;
    case TK::Hash:
        return TimingControl | ClosesHeaderOwner;
    case TK::DoubleHash:
        return TimingControl;
    case TK::AssertKeyword: return Assertion | FinalHostAssertion;
    case TK::AssumeKeyword: return Assertion | FinalHostAssertion;
    case TK::CoverKeyword: return Assertion | FinalHostAssertion;
    case TK::RestrictKeyword: return Assertion;
    case TK::ExpectKeyword: return Assertion | PropertyArguments;
    case TK::AssignKeyword: return StatementSync;
    default: return static_cast<KeywordTrait>(0);
    }
}
constexpr bool has_trait(TK k, KeywordTrait t) {
    return (static_cast<uint64_t>(keyword_traits(k)) & static_cast<uint64_t>(t)) != 0;
}

// Token-kind predicates the passes and the item parser share.
inline bool is_assignment_op(TK k) {
    return k == TK::Equals || k == TK::LessThanEquals ||
           k == TK::PlusEqual || k == TK::MinusEqual ||
           k == TK::StarEqual || k == TK::SlashEqual || k == TK::PercentEqual ||
           k == TK::AndEqual || k == TK::OrEqual || k == TK::XorEqual ||
           k == TK::LeftShiftEqual || k == TK::RightShiftEqual ||
           k == TK::TripleLeftShiftEqual || k == TK::TripleRightShiftEqual;
}
inline bool is_binary_op(TK k) {
    return k == TK::Plus || k == TK::Minus || k == TK::Star || k == TK::Slash || k == TK::Percent ||
           k == TK::DoubleEquals || k == TK::ExclamationEquals || k == TK::LessThan || k == TK::GreaterThan ||
           k == TK::TripleEquals || k == TK::ExclamationDoubleEquals ||
           k == TK::DoubleEqualsQuestion || k == TK::ExclamationEqualsQuestion ||
           k == TK::DoubleStar || k == TK::LessThanMinusArrow ||
           k == TK::LessThanEquals || k == TK::GreaterThanEquals || k == TK::DoubleAnd || k == TK::DoubleOr ||
           k == TK::And || k == TK::Or || k == TK::Xor || k == TK::LeftShift || k == TK::RightShift ||
           k == TK::TripleLeftShift || k == TK::TripleRightShift ||
           k == TK::TildeAnd || k == TK::TildeOr || k == TK::TildeXor || k == TK::XorTilde ||
           k == TK::InsideKeyword;
}
inline bool is_unary_op(TK k) {
    return k == TK::Tilde || k == TK::Exclamation ||
           k == TK::TildeAnd || k == TK::TildeOr || k == TK::TildeXor || k == TK::XorTilde ||
           k == TK::DoublePlus || k == TK::DoubleMinus;
}
inline bool is_port_direction(TK k) {
    return k == TK::InputKeyword || k == TK::OutputKeyword ||
           k == TK::InOutKeyword || k == TK::RefKeyword;
}
inline bool is_identifier_like(const Tok& t) {
    return t.lex.kind == TK::Identifier || t.lex.kind == TK::SystemIdentifier ||
           t.lex.kind == TK::MacroUsage;
}
// Operators whose spelling is also a unary operator.
inline bool is_sign_or_reduction_op(TK k) {
    return k == TK::Plus || k == TK::Minus || k == TK::And || k == TK::Or || k == TK::Xor ||
           k == TK::TildeAnd || k == TK::TildeOr || k == TK::TildeXor || k == TK::XorTilde;
}
// An operator that joins or negates operands.  A declaration's prefix holds
// only keywords, names, `::`, `#(...)` and dimensions, so one of these at the
// statement's own depth makes it an expression: `a |-> b[0];`,
// `!gnt ##1 d[0];`, `data[0] < data[1];`.
inline bool is_expression_operator(TK k) {
    return is_binary_op(k) || k == TK::OrMinusArrow || k == TK::OrEqualsArrow ||
           k == TK::DoubleHash || k == TK::MinusArrow || k == TK::Question ||
           k == TK::Exclamation || k == TK::Tilde;
}
inline bool is_gate_keyword(TK k) {
    switch (k) {
    case TK::AndKeyword: case TK::NandKeyword: case TK::OrKeyword: case TK::NorKeyword:
    case TK::XorKeyword: case TK::XnorKeyword: case TK::BufKeyword: case TK::NotKeyword:
    case TK::BufIf0Keyword: case TK::BufIf1Keyword: case TK::NotIf0Keyword: case TK::NotIf1Keyword:
    case TK::NmosKeyword: case TK::PmosKeyword: case TK::RnmosKeyword: case TK::RpmosKeyword:
    case TK::CmosKeyword: case TK::RcmosKeyword: case TK::TranKeyword: case TK::RtranKeyword:
    case TK::TranIf0Keyword: case TK::TranIf1Keyword: case TK::RtranIf0Keyword: case TK::RtranIf1Keyword:
    case TK::PullUpKeyword: case TK::PullDownKeyword:
        return true;
    default:
        return false;
    }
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

// Does the `{` at `brace` open a randomize's inline constraints, `with {` or
// `with (a, b) {`?  Any other `with` takes a `(` or a `[` alone.
inline bool opens_with_block(const TokenStream& tokens, size_t brace) {
    size_t p = prev_code(tokens, brace);
    if (p != npos && tokens[p].lex.kind == TK::CloseParenthesis) {
        const size_t open = tokens[p].immutable.syntax.matching_token;
        p = open == npos ? npos : prev_code(tokens, open);
    }
    return p != npos && tokens[p].lex.kind == TK::WithKeyword;
}

} // namespace svfmt
