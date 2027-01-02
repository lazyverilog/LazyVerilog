#pragma once

// The item parser: SyntaxPass's second step (spec section "Items" of part 3,
// docs/superpowers/specs/2026-12-22-formatter-structure-design.md).
//
// One forward, keyword-driven pass over the stream that splits it into items
// -- a statement, a declaration, an instance, a case item's labels, a block's
// header or footer, a directive or comment line -- as clang-format's
// UnwrappedLineParser splits C++ into lines.  It reads the facts SyntaxPass
// wrote before it (matching_token, role, bracket, keyword traits,
// macro_role) and, splitting, never scans backward: a decision is made at
// the first token of an item, looking ahead only.  It writes the item fields
// of SyntaxFacts, and the roles that need to know where an item starts: a
// case item's CaseItemColon, a statement label's LabelColon, a do-while's
// DoWhileWhile, and where a macro invocation with no `;` ends its item
// (MacroItemEnd, MacroBlockBegin, MacroLineBreak; see "macro item ends" below -- the one
// place that is decided).  Once the items are known, a second walk
// (item_roles()) writes the roles and bracket kinds that read them: a `<=`'s,
// an operator's position, a declarator's unpacked dimension, an instance's
// and a gate's brackets, a delay's `#(`, a `,`'s ItemComma or ListComma, what
// parts two events (EventSeparator), a macro row's ExpressionMacroEnd, and the
// members of a brace body it crosses whole (member_kind).  That walk is forward
// too, but one step of it looks back: a `[`'s declarator test (element_start(),
// declares()) walks back to where its list element starts, never past the first
// token of its item.
//
// The nesting is an explicit stack, not recursion, so a deep nest costs no
// call stack.  The split is one linear pass, with one exception to "every
// token a bounded number of times": the declarator test looks back, so a
// declaration of many declarators, `int a0[2], ..., aN[2];`, is quadratic in
// N, as it was before items.  A closer finds its opener by kind
// (OpenBlocks), however much is left open.  The one recursion is a macro's
// decision (decide()), bounded at about two levels.
//
// It never fails.  What it does not recognise is an Unknown item that runs to
// the next `;`, to a block keyword or to a closer, whichever comes first; a
// closer with nothing open to close is a footer of its own; a file that ends
// inside a block leaves it open.

#include "formatter_breaks.hpp"
#include "formatter_token.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace svfmt {

// ---- macro invocations, shared with the passes ------------------------------

namespace item_detail {
inline bool code(const Tok& t) {
    return is_code_token(t);
}
} // namespace item_detail

// The invocation's last token: the `)` closing its arguments, or the macro.
// The `(` of an attribute after a bare macro opens no arguments.
inline size_t macro_invocation_end(const TokenStream& tokens, size_t macro) {
    size_t open = macro + 1;
    while (open < tokens.size() && !item_detail::code(tokens[open]))
        ++open;
    if (open < tokens.size() && tokens[open].lex.kind == TK::OpenParenthesis &&
        tokens[open].lex.in_attribute_instance == tokens[macro].lex.in_attribute_instance &&
        tokens[open].immutable.syntax.matching_token != npos)
        return tokens[open].immutable.syntax.matching_token;
    return macro;
}

// The first token of the macro invocation that ends at `end` (the bare
// macro, or the `)` closing its arguments), or npos.
inline size_t macro_invocation_start(const TokenStream& tokens, size_t end) {
    if (tokens[end].lex.kind == TK::MacroUsage)
        return end;
    if (tokens[end].lex.kind != TK::CloseParenthesis)
        return npos;
    const size_t open = tokens[end].immutable.syntax.matching_token;
    return open != npos && open > 0 && tokens[open - 1].lex.kind == TK::MacroUsage ? open - 1 : npos;
}

// The blocks open now, by opener kind: which one a closer answers is a look
// at each kind that is open -- a few dozen at most -- not a walk down the
// stack.  Positions are the caller's stack's, and rise.
class OpenBlocks {
public:
    void push(TK opener, size_t position) {
        for (Kind& k : kinds_)
            if (k.opener == opener) {
                k.at.push_back(position);
                return;
            }
        kinds_.push_back({opener, {position}});
    }
    // The stack was cut to `size`.
    void cut(size_t size) {
        for (Kind& k : kinds_)
            while (!k.at.empty() && k.at.back() >= size)
                k.at.pop_back();
    }
    // The innermost open block whose opener `is` accepts, or npos.
    template <class Is>
    size_t innermost(Is is) const {
        size_t best = npos;
        for (const Kind& k : kinds_)
            if (!k.at.empty() && (best == npos || k.at.back() > best) && is(k.opener))
                best = k.at.back();
        return best;
    }

private:
    struct Kind {
        TK opener;
        std::vector<size_t> at;
    };
    std::vector<Kind> kinds_;
};

class StructureParser {
public:
    explicit StructureParser(TokenStream& tokens) : t_(tokens) {}

    void run() {
        frames_.assign(1, Frame{Scope::Top, Follow::None, TK::Unknown, npos, npos, 0, 0, false,
                                npos, false, false, true, 0});
        open_frames_ = {};
        unanswered_.clear();
        blocks_opened_ = 0;
        pending_ = Follow::None;
        last_noncomment_ = npos;
        no_label_ = npos;
        argument_read_ = 0;
        row_ = {};
        assigned_ = {};
        entered_.assign(t_.size(), 0);
        size_t i = 0;
        delay_.assign(t_.size(), 0);
        macro_end_.assign(t_.size(), MacroEnd::Undecided);
        shape_end_.assign(t_.size(), 0);
        timing_controls();
        while (i < t_.size())
            i = step(i);
        loose_cases();
        macro_ends();
        item_roles();
    }

    // After run(): the blocks that close or open outside the stream, in order.
    std::vector<BlockEdge> open_edges() const {
        std::vector<BlockEdge> edges;
        auto closer = unanswered_.begin();
        for (const Frame& f : frames_) {
            if (f.scope != Scope::Block && f.scope != Scope::Case)
                continue;
            for (; closer != unanswered_.end() && closer->opened < f.opened; ++closer)
                edges.push_back({closer->closer, true});
            edges.push_back({f.opener, false});
        }
        for (; closer != unanswered_.end(); ++closer)
            edges.push_back({closer->closer, true});
        return edges;
    }

private:
    using TK = slang::parsing::TokenKind;

    // What a frame of the stack holds: the file (Top), a block a closer ends
    // (Block), a case body whose children are case items (Case), or the one
    // item a control header, a process or a case item's labels own (Body).
    enum class Scope : uint8_t { Top, Block, Case, Body };
    // What may continue a construct once its body is done: the `else` of an
    // `if` (or of an assertion), the `while` of a `do`.
    enum class Follow : uint8_t { None, Else, While };
    struct Frame {
        Scope scope;
        Follow follow;
        // Block and Case: the keyword its closer answers (MacroUsage: a
        // [format.macros] block macro).
        TK opener;
        // The header item that owns the frame: its first token, its parent,
        // its level.  The frame's own items are one level deeper
        // (items_level), but for an assertion's action (see assertion()).
        size_t header;
        size_t parent;
        uint16_t level;
        uint16_t items_level;
        // Case: a case item's colon was passed and nothing has ended its
        // statement since -- the macro walk's "in a case item".
        bool fresh;
        // The index of the Case frame case_frame() answers while this frame
        // is the top, or npos.  Set once at push(): frames leave only from
        // the top, so the frames below never change under it.
        size_t case_at;
        // The frame's items are case items: a Case, or a block macro's block
        // around case items.
        bool case_items;
        // The frame is a design unit or stands in one.
        bool in_unit;
        // A statement can follow a statement of the frame.
        bool statements;
        // The blocks opened up to it, it included.
        size_t opened;
    };
    struct Place {
        uint16_t level;
        size_t parent;
    };

    TokenStream& t_;
    std::vector<Frame> frames_;
    OpenBlocks open_frames_;  // the Block and Case frames
    // The closers that no open block answered, each with the blocks opened before it.
    struct Unanswered {
        TK closer;
        size_t opened;
    };
    std::vector<Unanswered> unanswered_;
    size_t blocks_opened_ = 0;
    // The item being written: its first token, parent and level, and the
    // first of its tokens not written yet.
    size_t first_ = npos;
    size_t parent_ = npos;
    uint16_t level_ = 0;
    size_t marked_to_ = 0;
    // Where its next token stands (block_level): the item's place, then that
    // of the last block it opened or closed.
    Place at_{0, npos};
    // The frames above are the blocks the item opened so far.
    size_t base_ = 1;
    // The outermost of them that ends with the item (ends_with_item()).
    size_t ends_with_item_ = npos;
    // Did the item close a block around it last, what may follow that one, and
    // the token after its closer (npos: verbatim text holds it).
    bool closed_ = false;
    Follow closed_follow_ = Follow::None;
    size_t after_closed_ = npos;
    // The block openers in a macro's arguments that nothing there closes, read
    // up to `argument_read_`, the arguments' `)`.
    std::vector<size_t> left_open_;
    size_t argument_read_ = 0;
    // The last answers of first_of_row() and assignment_before(): the next
    // walk back stops there.
    struct Row {
        size_t of = npos;
        size_t first = npos;
    };
    struct Assigned {
        size_t of = npos;
        size_t op = npos;
        int questions = 0; // `?` open between `op` and `of`
    };
    mutable Row row_;
    mutable Assigned assigned_;
    // The last token written that is not a comment: a trailing comment
    // belongs to its item.
    size_t last_noncomment_ = npos;
    // An `else` or a do-while's `while` seen ahead, which the next item is,
    // and where it stands: at the level and parent of the construct it
    // continues.
    Follow pending_ = Follow::None;
    Place pending_place_{0, npos};
    // The case keywords whose items are known: the walk entered them as a
    // Case frame, or loose_cases() did.
    std::vector<char> entered_;
    // The first token of a body that takes no label, as before items
    // decided labels: after an assertion (`assert (c) l: x = 1;`) and inside
    // a statement block's `{`.
    size_t no_label_ = npos;
    // The `#`s the walk crossed as an item's timing control: `#(d) x = 1;`,
    // `always #(5) begin`.
    std::vector<char> delay_;
    // On a macro invocation's last token: whether it ends its item (see
    // "macro item ends"), and whether its shape alone would.
    enum class MacroEnd : uint8_t { Undecided, None, Ends, BlockBegin, LineBreak };
    std::vector<MacroEnd> macro_end_;
    std::vector<char> shape_end_;
    // By a timing control's last token: its `@`, `#` or `##`.
    std::vector<size_t> control_start_;

    // ---- token facts -------------------------------------------------------

    size_t size() const { return t_.size(); }
    TK kind(size_t i) const { return t_[i].lex.kind; }
    TokenRole role(size_t i) const { return t_[i].immutable.syntax.role; }
    size_t match(size_t i) const { return t_[i].immutable.syntax.matching_token; }
    // A code token: not a comment, a directive, or verbatim text (a
    // format-off region, a whitespace-sensitive macro's frozen arguments).
    static bool code(const Tok& t) {
        return !is_comment(t) && !t.lex.is_directive && !t.lex.is_whitespace_sensitive;
    }
    bool code_at(size_t i) const { return i < size() && code(t_[i]); }
    // The first code token at or after `i`, npos at the end.
    size_t next_code(size_t i) const {
        for (; i < size(); ++i)
            if (code(t_[i]))
                return i;
        return npos;
    }
    // The first token at or after `i` that is code or verbatim text: what a
    // look ahead for an `else`, a `while` or a block opener sees.  Verbatim
    // text is none of them.
    size_t peek(size_t i) const {
        for (; i < size(); ++i)
            if (!is_comment(t_[i]) && !t_[i].lex.is_directive)
                return i;
        return npos;
    }
    // The bracket `i` opens, crossed whole: its partner, or `i` itself when
    // it is no opener or has none.
    size_t past_group(size_t i) const {
        const TK k = kind(i);
        if (k != TK::OpenParenthesis && k != TK::OpenBracket && k != TK::OpenBrace && k != TK::ApostropheOpenBrace)
            return i;
        const size_t m = match(i);
        return m != npos && m > i ? m : i;
    }
    // The last token of the macro invocation at `i`: its arguments' `)`, or
    // itself.
    size_t invocation_end(size_t i) const { return macro_invocation_end(t_, i); }
    bool is_else(size_t i) const { return kind(i) == TK::ElseKeyword && role(i) != TokenRole::PropertyOperator; }
    void set_role(size_t i, TokenRole r) { t_[i].immutable.syntax.role = r; }
    // A `?` of a conditional, which owns the next `:` (`4'b1???` holds
    // digits).
    bool is_question(size_t i) const { return kind(i) == TK::Question && !t_[i].lex.continues_vector_literal; }
    static bool is_case_keyword(TK k) {
        return k == TK::CaseKeyword || k == TK::CaseXKeyword || k == TK::CaseZKeyword || k == TK::RandCaseKeyword;
    }

    // A token that closes a block: a ScopeClose (`end`, `join*`, `endcase`,
    // a statement block's `}`, `endfunction`, ...), a design unit's end
    // keyword, or a [format.macros] block-end macro.
    bool closer(size_t i) const {
        const TK k = kind(i);
        if (k == TK::MacroUsage)
            return t_[i].lex.macro_role == MacroRole::BlockEndLike;
        return has_trait(k, OuterClose) || (has_trait(k, ClosesBlock) && role(i) == TokenRole::ScopeClose);
    }
    // A token that opens a block where it stands after a header: `begin`, a
    // ForkBlock `fork`, a statement block's `{`, a block macro.
    bool block_opener(size_t i) const {
        const TK k = kind(i);
        if (k == TK::BeginKeyword || role(i) == TokenRole::ForkBlock)
            return true;
        if (k == TK::OpenBrace)
            return role(i) == TokenRole::ScopeOpen && t_[i].immutable.syntax.bracket != BracketKind::StructBody;
        return k == TK::MacroUsage && t_[i].lex.macro_role == MacroRole::BlockBeginLike;
    }
    // A token that opens a block, wherever it stands.  An `extern module`'s
    // header has no body, but its lines stand as a module's do.
    bool opens_block(size_t i) const {
        return opens_scope(role(i)) || role(i) == TokenRole::DesignUnitOpen || block_opener(i) || extern_header(i);
    }
    // Does the block that `i` opens in the item being written end with the
    // item, whatever is written?  An `extern module` has no body.  A struct
    // body, and a block inside the item's own brackets, end in it: one left
    // open there is a typo, but for a macro's argument (`` `W(begin) ``),
    // which may hold any part of a block.
    bool ends_with_item(size_t i) const {
        const size_t open = t_[i].immutable.syntax.enclosing_open;
        if (open != npos && open >= first_) {
            const size_t before = prev_code(open);
            return before == npos || kind(before) != TK::MacroUsage;
        }
        return extern_header(i) || bracket(i) == BracketKind::StructBody;
    }
    TK opener_kind(size_t i) const {
        const TK k = kind(i);
        return role(i) == TokenRole::ForkBlock ? TK::ForkKeyword : k;
    }
    // The last token of a block opener: `begin : name` through the name, a
    // block macro through its arguments.
    size_t block_opener_end(size_t i) const {
        if (kind(i) == TK::MacroUsage)
            return invocation_end(i);
        if (kind(i) == TK::OpenBrace)
            return i;
        return past_block_name(i);
    }
    // `begin : b`, `end : b`, `endmodule : m`: through the name.
    size_t past_block_name(size_t i) const {
        const size_t colon = next_code(i + 1);
        if (colon == npos || role(colon) != TokenRole::BlockNameColon)
            return i;
        const size_t name = next_code(colon + 1);
        // `endclass :` / `module m;`, a name not written yet: the next token
        // starts or closes a block of its own.
        return name == npos || stops_item(name) ? colon : name;
    }
    // A token no item runs past: a closer, or a keyword that starts an item
    // of its own (a block, a process, a design unit, an `else`).  A
    // statement block's `{` is not here: it makes its item a header.
    bool stops_item(size_t i) const {
        if (closer(i) || is_else(i))
            return true;
        const TK k = kind(i);
        const TokenRole r = role(i);
        if (k == TK::MacroUsage)
            return t_[i].lex.macro_role == MacroRole::BlockBeginLike;
        return k == TK::BeginKeyword || r == TokenRole::ForkBlock || r == TokenRole::DesignUnitOpen ||
               r == TokenRole::Process || (r == TokenRole::ScopeOpen && k != TK::OpenBrace);
    }
    // Does a closer keyword `c` answer the opener keyword `o`?
    static bool closes(TK c, TK o) {
        switch (c) {
        case TK::EndKeyword: return o == TK::BeginKeyword;
        case TK::JoinKeyword:
        case TK::JoinAnyKeyword:
        case TK::JoinNoneKeyword: return o == TK::ForkKeyword;
        case TK::EndCaseKeyword: return is_case_keyword(o);
        case TK::CloseBrace: return o == TK::OpenBrace;
        case TK::EndModuleKeyword: return o == TK::ModuleKeyword || o == TK::MacromoduleKeyword;
        case TK::EndInterfaceKeyword: return o == TK::InterfaceKeyword;
        case TK::EndProgramKeyword: return o == TK::ProgramKeyword;
        case TK::EndPackageKeyword: return o == TK::PackageKeyword;
        case TK::EndClassKeyword: return o == TK::ClassKeyword;
        case TK::EndFunctionKeyword: return o == TK::FunctionKeyword;
        case TK::EndTaskKeyword: return o == TK::TaskKeyword;
        case TK::EndGenerateKeyword: return o == TK::GenerateKeyword;
        case TK::EndGroupKeyword: return o == TK::CoverGroupKeyword;
        case TK::EndPropertyKeyword: return o == TK::PropertyKeyword;
        case TK::EndSequenceKeyword: return o == TK::SequenceKeyword || o == TK::RandSequenceKeyword;
        case TK::EndCheckerKeyword: return o == TK::CheckerKeyword;
        case TK::EndClockingKeyword: return o == TK::ClockingKeyword;
        case TK::EndConfigKeyword: return o == TK::ConfigKeyword;
        case TK::EndPrimitiveKeyword: return o == TK::PrimitiveKeyword;
        case TK::EndSpecifyKeyword: return o == TK::SpecifyKeyword;
        case TK::EndTableKeyword: return o == TK::TableKeyword;
        default: return false;
        }
    }
    // A design unit's opener: a module, an interface, a program, a package,
    // a class, a checker, a config, a primitive.
    static bool opens_unit(TK k) { return has_trait(k, OuterOpen) || has_trait(k, BlockDesignUnitOpen); }
    static bool closes_unit(TK k) { return has_trait(k, OuterClose) || has_trait(k, ClosesDesignUnit); }
    // Can no block that a closer of kind `c` ends contain one `opener` opens?
    // A design unit stands in units only, a subroutine in no statement block.
    static bool bounded_by(TK c, TK opener) {
        if (closes_unit(c))
            return false;
        return opens_unit(opener) ||
               (has_trait(c, GenericCloser) && (opener == TK::FunctionKeyword || opener == TK::TaskKeyword));
    }
    // The block of `open` that a closer of kind `c` closes, with every one
    // left open inside it.  npos: none.  What a [format.macros] block macro
    // opens or closes is not written, so it may be any block but a design
    // unit.  The first that is there:
    //
    //   a block macro's end     the innermost block, unless it is a unit
    //   `end`, `endtask`, ...   the innermost block, if a macro opened it;
    //                           its own opener's, as far as a block that
    //                           cannot stand in one of its kind
    //   a unit's end            its own opener's; the innermost block, if a
    //                           macro opened it; the innermost unit
    //
    // A unit's end differs because its opener is nearly always written and
    // units rarely nest: a macro's block whose end was not recognised must not
    // take the unit's end and shift the rest of the file.
    static size_t closed_block(const OpenBlocks& open, TK c) {
        const size_t inner = open.innermost([](TK) { return true; });
        if (inner == npos)
            return npos;
        if (c == TK::MacroUsage)
            return open.innermost(opens_unit) == inner ? npos : inner;
        const bool macros = open.innermost([](TK o) { return o == TK::MacroUsage; }) == inner;
        if (macros && !closes_unit(c))
            return inner;
        const size_t own = open.innermost([&](TK o) { return closes(c, o); });
        const size_t bound = open.innermost([&](TK o) { return bounded_by(c, o); });
        if (own != npos && (bound == npos || own >= bound))
            return own;
        if (!closes_unit(c))
            return npos;
        return macros ? inner : open.innermost(opens_unit);
    }
    // Keywords that only qualify the item after them: `virtual function`,
    // `local int x;`, `unique case`, `default clocking`, `interface class`.
    bool qualifier(size_t i) const {
        switch (kind(i)) {
        case TK::VirtualKeyword:
        case TK::StaticKeyword:
        case TK::ProtectedKeyword:
        case TK::LocalKeyword:
        case TK::PureKeyword:
        case TK::ExternKeyword:
        case TK::AutomaticKeyword:
        case TK::RandKeyword:
        case TK::RandCKeyword:
        case TK::ConstKeyword:
        case TK::DefaultKeyword:
        case TK::GlobalKeyword:
        case TK::UniqueKeyword:
        case TK::Unique0Keyword:
        case TK::PriorityKeyword: return true;
        case TK::InterfaceKeyword: {
            const size_t next = next_code(i + 1);
            return next != npos && kind(next) == TK::ClassKeyword;
        }
        default: return false;
        }
    }
    // A timing control that leads a statement: `@(e)`, `@e`, `@*`, `#5`,
    // `#(d)`, `##1`, `wait (c)`.
    bool timing_control(size_t i) const {
        const TK k = kind(i);
        if (has_trait(k, TimingControl))
            return true;
        if (k != TK::WaitKeyword)
            return false;
        const size_t open = next_code(i + 1);
        return open != npos && kind(open) == TK::OpenParenthesis;
    }
    // `A::B`, `A #(3)::B` -- the part of a scoped name after its part at `last`,
    // before `end`, or npos when the name ends there.
    size_t next_scoped_part(size_t last, size_t end) const {
        size_t sep = next_code_before(last + 1, end);
        if (sep != npos && kind(sep) == TK::Hash) {
            const size_t open = next_code_before(sep + 1, end);
            if (open == npos || kind(open) != TK::OpenParenthesis || past_group(open) == open)
                return npos;
            sep = next_code_before(past_group(open) + 1, end);
        }
        const size_t part = sep != npos && kind(sep) == TK::DoubleColon ? next_code_before(sep + 1, end) : npos;
        return part != npos && is_identifier_like(t_[part]) ? part : npos;
    }
    // The last token of the name of an object that starts at `first`: `ev`,
    // `bus[3].ack`, `C #(3)::ev`, `this.q[0].ev`, `$unit::ev`, `` `TB.ev ``.
    // npos where no name starts.
    size_t object_name_end(size_t first) const {
        const TK k = kind(first);
        // These name nothing by themselves.
        const bool prefix = k == TK::ThisKeyword || k == TK::SuperKeyword || k == TK::LocalKeyword ||
                            k == TK::UnitSystemName || k == TK::RootSystemName;
        if (!prefix && k != TK::Identifier && k != TK::MacroUsage)
            return npos;
        size_t e = invocation_end(first);
        for (;;) {
            const size_t next = next_code(e + 1);
            if (next != npos && kind(next) == TK::OpenBracket) {
                e = past_group(next);
                if (e == next)
                    break; // never closed
                continue;
            }
            size_t part = next_scoped_part(e, size());
            if (part == npos && next != npos && kind(next) == TK::Dot)
                part = next_code(next + 1);
            if (part == npos || (kind(part) != TK::Identifier && kind(part) != TK::MacroUsage))
                break;
            e = invocation_end(part);
        }
        return prefix && e == first ? npos : e;
    }
    // The last token of the timing control at `i`; `i` itself when nothing
    // after it is one's.
    size_t control_end(size_t i) const {
        const size_t x = next_code(i + 1);
        if (x == npos)
            return i;
        const TK k = kind(x);
        if (k == TK::OpenParenthesis || k == TK::OpenBracket)
            return past_group(x);
        if (kind(i) == TK::WaitKeyword)
            return i;
        if ((k == TK::Star && kind(i) == TK::At) || k == TK::SystemIdentifier || k == TK::IntegerLiteral ||
            k == TK::RealLiteral || k == TK::TimeLiteral)
            return x;
        const size_t name = object_name_end(x);
        return name == npos ? i : name;
    }
    // Where every `@`, `#` and `##` ends (control_before()).
    void timing_controls() {
        control_start_.assign(size(), npos);
        for (size_t i = 0; i < size(); ++i)
            if (code(t_[i]) && has_trait(kind(i), TimingControl))
                if (const size_t e = control_end(i); e != i)
                    control_start_[e] = i;
    }
    // The `@`, `#` or `##` of the timing control whose last token is `p`, or
    // npos.
    size_t control_before(size_t p) const { return control_start_[p]; }

    // ---- macro item ends -----------------------------------------------------
    //
    // UVM and OpenTitan invoke statement and item macros with no `;`:
    //
    //   `uvm_info(`gfn, "msg", UVM_LOW)
    //   `ASSERT(CntNoOverflow_A, cnt_q != '1)
    //   always_comb ...
    //
    // Nothing in the tokens says such a macro ends its item, so it is decided
    // here, once per invocation, in this order:
    //
    // 1. before a separator, a closer (`,` `;` `)` `]` `}`) or a ternary's
    //    `?` or `:` (formatter_places()) no macro ends anything, whatever its
    //    role: it is an argument, an element or an operand there
    //    (`` foo(`uvm_error(a, b), c) ``) or its own `;` follows;
    // 2. the macro's [format.macros] role: a terminator (`` `define SEMI ; ``)
    //    ends the item it closes, a statement, item or block-end macro its
    //    item; a block-begin macro opens a block, whose first item starts the
    //    next line (MacroBlockBegin); an expression or control-flow macro does
    //    not end its item;
    // 3. else, where the user ended the macro's source line
    //    (LexemeFacts::ends_source_line): a macro that starts an item ends it
    //    unless the next line carries the item on (an operator first,
    //    continues_after_line()); one that does not start an item keeps the
    //    break before the line that continues it (MacroLineBreak).  Before
    //    a token that can only start an item (starts_next_item()) any such
    //    macro ends its item: what it stands for holds the `;`.  The
    //    statement after a timing control's macro is the formatter's to place
    //    (owns_line_break());
    // 4. else, on the macro's own line, the shape of what follows
    //    (same_line_end()): it must begin a new item.
    //
    // A macro starts an item where one can begin (item_can_start()) -- after
    // a `;`, a block keyword, a control header, a case item's colon, a macro
    // that ends its item -- past a statement label or attributes, after a
    // body's `{`, after a list's `,` or the opener of one of elements
    // (opens_elements()), or after a timing control.
    // The result is the role of the invocation's last token, MacroItemEnd,
    // MacroBlockBegin or MacroLineBreak.  Where the walk has items (statement level, a case
    // body), MacroItemEnd ends the item there: the next token starts one.  In
    // a list, a struct body or an expression it ends the element it is.
    //
    // A macro whose role decides still has a shape, and the macro after it
    // reads both to know whether an item can start there: after
    // `` `uvm_object_utils_begin(c) `` (a block-begin macro, which ends no
    // item) the next macro starts one, as its shape says; after `` x = 1
    // `MY_STMT(a) `` (a statement macro that ends its item where its shape
    // would not) so does the next.
    //
    // The walk decides each macro it meets at its items' level, knowing
    // whether it stands in a case item (decide_here()); loose_cases() decides
    // the ones in the case bodies it walks; macro_ends() the rest, in order.
    // A decision reads the decisions before it, and a predecessor the walk
    // crossed undecided (a block macro, a timing control's) is decided first:
    // decide() -> item_can_start() -> decide() recurses.  The walk and
    // macro_ends() decide in token order, so a predecessor is undecided only
    // when the walk crossed it, and the recursion is bounded at about two
    // levels.

    // Decide the macro at `m`, directly in a case body (`in_case_body`), and
    // there in a case item's statement (`in_case_item`), whose labels may
    // follow it.
    MacroEnd decide(size_t m, bool in_case_body = false, bool in_case_item = false) {
        const size_t e = invocation_end(m);
        if (macro_end_[e] != MacroEnd::Undecided)
            return macro_end_[e];
        const size_t next = next_code(e + 1);
        const size_t start = prefixed_item_start(m);
        const bool statement_start = item_can_start(start);
        const size_t before = prev_code(start);
        const bool item_start =
            statement_start ||
            (before != npos && (kind(before) == TK::Comma || opens_elements(before)));
        bool shape = false;
        bool line = false;
        if (t_[e].lex.ends_source_line && next != npos) {
            if (owns_line_break(m, next)) {
            } else if (starts_next_item(m, next, in_case_body)) {
                // `` st = en `SEMI `` / `if (!rst_n)`, `` x = `FOO `` / `end`,
                // `` typedef logic `T `` / `wire w;`: nothing carries the item
                // on, so the line break ends it there.
                shape = true;
            } else if (!item_start || continues_after_line(m, next)) {
                line = true;
            } else {
                shape = true;
            }
        } else if (statement_start && !t_[m].immutable.syntax.in_property_expr) {
            // (A property is one expression.)
            shape = same_line_end(m, in_case_item, in_case_body);
        }
        const MacroRole r = t_[m].lex.macro_role;
        shape_end_[e] = shape;
        if (next != npos && formatter_places(next))
            macro_end_[e] = MacroEnd::None;
        else if (r == MacroRole::BlockBeginLike)
            macro_end_[e] = MacroEnd::BlockBegin;
        else if (r == MacroRole::ObjectLikeExpr || r == MacroRole::FunctionLikeExpr ||
                 r == MacroRole::ControlFlowLike)
            macro_end_[e] = MacroEnd::None;
        else if (r != MacroRole::None || shape)
            macro_end_[e] = MacroEnd::Ends;
        else
            macro_end_[e] = line ? MacroEnd::LineBreak : MacroEnd::None;
        return macro_end_[e];
    }
    // Does `i` open a body, or a list of ports, formals, members or
    // connections, whose first element starts right after it as the next does
    // after a `,`?  Not a call's arguments, a gate's terminals or a
    // concatenation: a macro there is an operand.  An instance's lists are only call-shaped until its roles
    // are written (module_instance()).
    bool opens_elements(size_t i) const {
        if (kind(i) == TK::OpenBrace)
            return opens_brace_body(t_[i]) || bracket(i) == BracketKind::EnumBody;
        if (kind(i) != TK::OpenParenthesis || !is_paren_list(bracket(i)) || bracket(i) == BracketKind::GateTerminals)
            return false;
        const size_t item = t_[i].immutable.syntax.item_first;
        size_t head = item; // past `(* ... *)`
        while (head != npos && t_[head].lex.in_attribute_instance)
            head = next_code(head + 1);
        return (bracket(i) != BracketKind::ArgList && bracket(i) != BracketKind::ParamList) ||
               (head != npos && item_kind(item) == ItemKind::Instance && !is_gate_keyword(kind(head)) &&
                t_[i].immutable.syntax.enclosing_open == t_[item].immutable.syntax.enclosing_open);
    }
    // Does the macro invocation ending at `p` end its item?
    bool ends_item(size_t p) const { return macro_end_[p] == MacroEnd::Ends; }
    // Does a macro whose invocation ends at `p` end an element of the list
    // `open` opens?
    bool ends_element(size_t p, size_t open) const {
        const size_t m = ends_item(p) ? invocation_of(p) : npos;
        return m != npos && t_[m].immutable.syntax.enclosing_open == open;
    }
    // The macro whose invocation ends at `p`, or npos.
    size_t invocation_of(size_t p) const {
        if (kind(p) == TK::MacroUsage)
            return p;
        if (kind(p) != TK::CloseParenthesis || match(p) == npos || match(p) >= p)
            return npos;
        const size_t m = prev_code(match(p));
        return m != npos && kind(m) == TK::MacroUsage && invocation_end(m) == p ? m : npos;
    }
    // The macros no walk decided: inside brackets, struct bodies and the
    // blocks of loose case items; then each decision becomes its role.
    void macro_ends() {
        for (size_t i = 0; i < size(); ++i)
            if (code(t_[i]) && kind(i) == TK::MacroUsage)
                decide(i);
        for (size_t i = 0; i < size(); ++i) {
            // An invocation's last token carries no other role.
            if (macro_end_[i] == MacroEnd::Ends)
                set_role(i, TokenRole::MacroItemEnd);
            else if (macro_end_[i] == MacroEnd::BlockBegin)
                set_role(i, TokenRole::MacroBlockBegin);
            else if (macro_end_[i] == MacroEnd::LineBreak)
                set_role(i, TokenRole::MacroLineBreak);
        }
    }

    // Where the case the walk is in stands for a macro it meets: the Case
    // frame whose body the walk is directly in, or null.  A brace-less body
    // and a block macro's block are transparent; any other block is not, as
    // the macro walk before items counted only `begin`/`fork` blocks.
    Frame* case_frame() {
        const size_t c = frames_.back().case_at;
        return c == npos ? nullptr : &frames_[c];
    }
    // Decide the macro at `m` the walk meets at its items' level.
    MacroEnd decide_here(size_t m) {
        const Frame* c = case_frame();
        return decide(m, c != nullptr, c != nullptr && c->fresh);
    }
    // An item ended: a case item's statement, if the walk is in one, is over
    // and the case's labels can follow.
    void item_ended() {
        if (Frame* c = case_frame())
            c->fresh = false;
    }

    // Is `i` directly in a `for` header?  No item ends there: a `;` parts the
    // header's clauses, and a macro stands in one.  Every other `;`, in a
    // macro's arguments and in every `{` that holds one (a constraint, a
    // production, a struct), ends an item.
    bool in_for_header(size_t i) const {
        const size_t open = t_[i].immutable.syntax.enclosing_open;
        return open != npos && role(open) == TokenRole::ForHeaderOpen;
    }

    // Can an item begin at `idx`?  Read from the facts already decided for
    // the tokens before it, so a macro that ends its item makes the next
    // macro's position a start too (`` `uvm_info(..) `CHECK(..) ``).
    bool item_can_start(size_t idx) {
        size_t p = prev_code(idx);
        // `#10 stmt`, `@(e) stmt`, `##1 stmt`: a timing control that starts an
        // item prefixes a statement.
        for (size_t c; p != npos && (c = control_before(p)) != npos;)
            p = prev_code(prefixed_item_start(c));
        if (p == npos)
            return true;
        const TK k = kind(p);
        const TokenRole r = role(p);
        if (k == TK::Semicolon)
            return !in_for_header(p);
        if (k == TK::BeginKeyword || k == TK::ElseKeyword || k == TK::DoKeyword ||
            k == TK::ForeverKeyword || k == TK::GenerateKeyword || has_trait(k, OuterClose) ||
            r == TokenRole::Process)
            return true;
        if (k == TK::ForkKeyword)
            return r == TokenRole::ForkBlock;
        if (has_trait(k, ClosesBlock))
            return k != TK::CloseBrace ||
                   (r == TokenRole::ScopeClose && bracket(p) != BracketKind::StructBody);
        if (r == TokenRole::CaseItemColon)
            return true;
        if (const size_t m = invocation_of(p); m != npos) {
            decide(m);
            if (ends_item(p) || shape_end_[p])
                return true;
        }
        // `begin : name`, `end : name` -- the label is part of its keyword,
        // whatever the name lexes as.
        if (const size_t colon = prev_code(p); colon != npos && role(colon) == TokenRole::BlockNameColon)
            return true;
        // The `)` closing a control header.
        if (k == TK::CloseParenthesis && match(p) != npos) {
            const size_t owner = prev_code(match(p));
            if (owner == npos || role(owner) == TokenRole::IntraAssignRepeat)
                return false;
            // A randsequence header is followed by its first production.
            return has_trait(kind(owner), StatementHeaderOwner);
        }
        return false;
    }
    // Where the item holding `idx` starts when only a statement label or
    // attributes stand before it: `lbl: `M` and `(* keep *) `M` start at
    // `lbl` and `(*`.  A case item's colon is not a label: the item's
    // statement starts after it, as item_can_start() already says.
    size_t prefixed_item_start(size_t idx) {
        size_t start = idx;
        for (;;) {
            const size_t p = prev_code(start);
            if (p == npos)
                return start;
            if (t_[p].lex.in_attribute_instance && !t_[start].lex.in_attribute_instance) {
                size_t a = p; // back to the first token of this attribute run
                for (size_t q = prev_code(a); q != npos && t_[q].lex.in_attribute_instance; q = prev_code(a))
                    a = q;
                start = a;
                continue;
            }
            const SyntaxFacts& s = t_[p].immutable.syntax;
            if (kind(p) == TK::Colon && s.role != TokenRole::CaseItemColon && s.role != TokenRole::BlockNameColon &&
                s.paren_depth == 0 && s.bracket_depth == 0) {
                const size_t name = prev_code(p);
                if (name != npos && kind(name) == TK::Identifier && item_can_start(name))
                    return name;
            }
            return start;
        }
    }
    // `,` `;` `)` `]` `}` and a ternary's `?` and `:`: a token whose place the
    // formatter decides everywhere.
    bool formatter_places(size_t i) const {
        const TK k = kind(i);
        return k == TK::Comma || k == TK::Semicolon || k == TK::CloseParenthesis ||
               k == TK::CloseBracket || k == TK::CloseBrace || is_conditional(role(i));
    }
    // Whatever the macro at `macro` expands to, the line break after it is
    // the formatter's to place, not the user's to keep: the next token is one
    // whose place it decides everywhere (formatter_places()), or the macro is
    // a timing control's operand (`@`EV`, `#`D`), so what follows is the
    // statement it controls.
    bool owns_line_break(size_t macro, size_t next) const {
        if (formatter_places(next))
            return true;
        const size_t before = prev_code(macro);
        return before != npos && has_trait(kind(before), TimingControl);
    }

    // A token that can only carry on the operand in front of it.  A macro
    // followed by one of these is part of an expression -- a case label
    // (`` `OP: ``), an assignment target (`` `REG = 1; ``), a member select
    // (`` `FIELD(1).f ``).
    static bool continues_operand(TK k) {
        return k == TK::Semicolon || k == TK::Colon || k == TK::Comma || k == TK::Question || is_binary_op(k) ||
               is_assignment_op(k) || k == TK::TripleEquals || k == TK::ExclamationDoubleEquals ||
               k == TK::DoubleEqualsQuestion || k == TK::ExclamationEqualsQuestion || k == TK::Dot ||
               k == TK::OpenBracket || k == TK::DoubleColon || k == TK::Apostrophe || k == TK::PlusColon ||
               k == TK::MinusColon || k == TK::DoublePlus || k == TK::DoubleMinus || k == TK::CloseParenthesis ||
               k == TK::CloseBracket || k == TK::CloseBrace || k == TK::Hash || k == TK::At ||
               k == TK::OpenParenthesis;
    }
    // A token that carries on an item although continues_operand() does not
    // list it: `x dist {...}`, `obj.randomize() with {...}`, `` `T '{...} ``,
    // and a constraint's implication (elsewhere `->` triggers an event).
    static bool carries_on_item(const Tok& t) {
        const TK k = t.lex.kind;
        return k == TK::DistKeyword || k == TK::WithKeyword || k == TK::MatchesKeyword || k == TK::IffKeyword ||
               k == TK::ApostropheOpenBrace || (k == TK::MinusArrow && t.immutable.syntax.brace_depth > 0);
    }
    // The user ended the line of the macro starting at `macro` before `next`:
    // does the line `next` starts continue the expression?  Inside an
    // expression it does; where the macro starts an item, it does when the
    // line starts with an operator (`+ b`, `= 2`, `|-> b`, `-> y` in a
    // constraint, `#(` of a parameter list, a closing bracket); any other
    // token starts a new item (`.b(b)`, `foreach`, `#10 a = 1;`).  A property
    // or sequence is one expression, so in one every line continues it.
    bool continues_after_line(size_t macro, size_t next) const {
        const Tok& n = t_[next];
        const TK k = n.lex.kind;
        // `` x = `X(a) `` / `` `X(b) `` / `1;` -- a macro inside an expression
        // that has not ended: whatever comes next continues it.
        if (n.immutable.syntax.in_property_expr || carries_on_item(n) || macro_in_expression(macro))
            return true;
        // A block's `}` ends the item, as `end` does.
        if (n.immutable.syntax.role == TokenRole::ScopeClose && k == TK::CloseBrace)
            return false;
        if (k == TK::Hash) {
            const size_t after = next_code(next + 1);
            return after != npos && kind(after) == TK::OpenParenthesis;
        }
        switch (k) {
        case TK::Dot:
        case TK::OpenBracket:
        case TK::DoubleColon:
        case TK::Apostrophe:
        case TK::At:
        case TK::OpenParenthesis:
        case TK::DoublePlus:
        case TK::DoubleMinus: return false;
        default: return continues_operand(k);
        }
    }
    // Keywords that begin a statement, a module item or a class item and can
    // never continue an expression.
    static bool starts_new_statement_keyword(TK k) {
        if (has_trait(k, ClosesBlock) && k != TK::CloseBrace)
            return true;
        if (has_trait(k, OuterClose) || has_trait(k, OuterOpen) || has_trait(k, ProceduralBlock) ||
            has_trait(k, Assertion))
            return true;
        switch (k) {
        case TK::AssignKeyword: case TK::DeassignKeyword: case TK::ForceKeyword:
        case TK::ReleaseKeyword: case TK::IfKeyword: case TK::ElseKeyword:
        case TK::CaseKeyword: case TK::CaseXKeyword: case TK::CaseZKeyword:
        case TK::RandCaseKeyword: case TK::RandSequenceKeyword: case TK::ForKeyword:
        case TK::ForeachKeyword: case TK::WhileKeyword: case TK::DoKeyword:
        case TK::RepeatKeyword: case TK::ForeverKeyword: case TK::ForkKeyword:
        case TK::BeginKeyword: case TK::ReturnKeyword: case TK::BreakKeyword:
        case TK::ContinueKeyword: case TK::WaitKeyword: case TK::DisableKeyword:
        case TK::UniqueKeyword: case TK::Unique0Keyword: case TK::PriorityKeyword:
        case TK::GenerateKeyword:
        case TK::GenVarKeyword: case TK::FunctionKeyword: case TK::TaskKeyword:
        case TK::TypedefKeyword: case TK::ImportKeyword: case TK::ExportKeyword:
        case TK::ParameterKeyword: case TK::LocalParamKeyword: case TK::DefParamKeyword:
        case TK::PropertyKeyword: case TK::SequenceKeyword: case TK::ClassKeyword:
        case TK::VirtualKeyword: case TK::ModPortKeyword: case TK::ClockingKeyword:
        case TK::DefaultKeyword: case TK::CoverGroupKeyword: case TK::ConstraintKeyword:
        case TK::BindKeyword: case TK::LetKeyword: case TK::GlobalKeyword:
            return true;
        default:
            return false;
        }
    }
    // Keywords that begin a data or net declaration.  Unlike the list above
    // these also follow a prefix macro (`` `MY_ATTR logic a; ``), so they end
    // a macro's item only after an invocation with arguments.
    static bool starts_declaration_keyword(TK k) {
        return has_trait(k, DeclarationLeading) || is_port_direction(k) || k == TK::VarKeyword ||
               k == TK::StructKeyword || k == TK::EnumKeyword || k == TK::UnionKeyword || has_trait(k, NetType) ||
               k == TK::NetTypeKeyword;
    }
    // The macro at `macro` stands inside an item and ends its line: does the
    // token `next` on the line after it start an item of its own?  Two
    // answers, one for each side of the break:
    //  - what stands before the macro must not take `next` (takes_next()):
    //    `` static `M `` / `int x;`, `` typedef `ATTR `` / `enum {...} e;`;
    //  - `next` must only start an item, whatever the item so far.  A closer,
    //    a keyword that begins a statement or an item, and a label, an
    //    assignment or a timing control the item has no place for do so
    //    anywhere.  What
    //    classify() knows as a declaration or an instance, and a line that
    //    ends with a macro and is one item with it (`` `CHECK(a) ``,
    //    `` sub #(3) `I(b) ``) do so outside an expression: `` x = `FOO `` /
    //    `logic y;` stays one item (the owner's decision, 2026-12-23).
    // Any other token goes on with the item: an operator, a cast (`int'(b)`),
    // `signed`, a lone name (`` sub `PARAMS `` / `u (...);`, `` wire `T `` /
    // `w1, w2;`).
    bool starts_next_item(size_t macro, size_t next, bool in_case_body) {
        if (stops_item(next))
            return true;
        if (in_for_header(next))
            return false;
        const TokenRole r = role(next);
        if (t_[next].immutable.syntax.in_property_expr || r == TokenRole::PropertyOperator ||
            r == TokenRole::IntraAssignRepeat)
            return false;
        const TK k = kind(next);
        if (is_binary_op(k) || is_question(next) || k == TK::Dot)
            return false;
        const size_t before = prev_code(first_of_row(macro));
        if (before != npos && takes_next(before, next))
            return false;
        if (starts_controlled_statement(next) || starts_new_statement_keyword(k) ||
            k == TK::MinusDoubleArrow || assigns_again(macro, next, in_case_body) ||
            controls_statement(macro, next, in_case_body) || labels_statement(macro, next))
            return true;
        if (macro_in_expression(macro))
            return false;
        if (macro_ends_line(next)) {
            const size_t after = next_code(invocation_end(next) + 1);
            return after == npos || !carries_on_macro(next, after);
        }
        // Attributes belong to the item after them.
        while (next != npos && t_[next].lex.in_attribute_instance)
            next = next_code(next + 1);
        return next != npos &&
               (declares(next) || (kind(next) == TK::Identifier &&
                                   macro_ends_line(next_code(type_name_end(next, size()) + 1))));
    }
    // Does the line that starts with `after` carry on the macro at `macro`,
    // the line before it?  No item starts with a `(` but an attribute's.
    bool carries_on_macro(size_t macro, size_t after) const {
        return continues_after_line(macro, after) ||
               (kind(after) == TK::OpenParenthesis && !t_[after].lex.in_attribute_instance);
    }
    // `int'(x)`, `const'(x)`.
    bool is_cast(size_t i) const {
        const size_t after = next_code(i + 1);
        return after != npos && kind(after) == TK::Apostrophe;
    }
    // Is an item that starts at `i` a declaration, an instance or a
    // `void'(f());`?
    bool declares(size_t i) const {
        const ItemKind item = classify(i, size() - 1);
        return item == ItemKind::Declaration || item == ItemKind::Instance ||
               kind(i) == TK::VoidKeyword || (qualifier(i) && !is_cast(i));
    }
    // Is the line that starts at `next` an assignment, after a macro in an
    // item that has had its own?  One statement assigns once.  A `<=` before
    // a delay, an event or a `repeat` assigns; any other may compare too, and
    // no token tells which.  It is read as the assignment where one follows
    // one: `` q <= a & `MASK `` / `r <= d;`.  So a comparison broken right
    // there (`` q <= a `AND `` / `b <= c;`) splits.
    bool assigns_again(size_t macro, size_t next, bool in_case_body) {
        const TK k = kind(next);
        size_t x = npos;
        if (k == TK::OpenBrace)
            x = next_code(past_group(next) + 1);
        else if (k == TK::Identifier || k == TK::ThisKeyword || k == TK::SuperKeyword)
            x = next_code(next + 1);
        while (x != npos &&
               (kind(x) == TK::Dot || kind(x) == TK::DoubleColon || kind(x) == TK::OpenBracket)) {
            const size_t name = kind(x) == TK::OpenBracket ? past_group(x) : next_code(x + 1);
            x = name == npos ? npos : next_code(name + 1);
        }
        if (x == npos || !is_assignment_op(kind(x)))
            return false;
        const Assigned before = assignment_before(macro);
        if (before.op == npos)
            return false;
        if (kind(x) != TK::LessThanEquals)
            return true;
        const size_t value = next_code(x + 1);
        return value != npos && (has_trait(kind(value), TimingControl) ||
                                 role(value) == TokenRole::IntraAssignRepeat ||
                                 (statement_can_follow(in_case_body) && whole_assignment(before)));
    }
    // Can a statement start on the line after the item being read?  Only where
    // the item stands among statements.  Directly in a case body the next
    // item starts with a label.
    bool statement_can_follow(bool in_case_body) const {
        return !in_case_body && frames_.back().statements;
    }
    // Is the item that `before` assigns in an assignment that may be over?  It
    // starts with its target, so is no declaration, `assign` or
    // `return a <= b`, and no `?` waits for its `:`.  Only after one is a line
    // that could go on with the item read as a statement.
    bool whole_assignment(const Assigned& before) {
        return before.questions <= 0 &&
               item_can_start(prefixed_item_start(target_start(before.op)));
    }
    // The first token of what the assignment operator at `op` assigns to:
    // `{a, b}`, `s.x[1]`, `` `REG(q) ``.
    size_t target_start(size_t op) const {
        size_t start = op;
        for (size_t p = prev_code(op); p != npos;) {
            if (kind(p) == TK::CloseBracket && match(p) != npos && match(p) < p) {
                p = prev_code(match(p));
                continue;
            }
            const size_t macro = invocation_of(p);
            start = macro != npos                                   ? macro
                    : kind(p) == TK::CloseBrace && match(p) != npos ? match(p)
                                                                    : p;
            const size_t dot = prev_code(start);
            if (dot == npos || (kind(dot) != TK::Dot && kind(dot) != TK::DoubleColon))
                break;
            p = prev_code(dot);
        }
        return start;
    }
    // Is the timing control at `next` a statement's, after a macro in an
    // item?  An assignment takes one right after its operator only.  A
    // `#(...)` may also be the parameters of the type the macro ends
    // (`` type T = c `M `` / `#(3)`), and is where a `::` follows it.
    bool controls_statement(size_t macro, size_t next, bool in_case_body) {
        if (!has_trait(kind(next), TimingControl))
            return false;
        const size_t operand = prev_code(first_of_row(macro));
        const Assigned before = assignment_before(macro);
        if (operand == npos || is_assignment_op(kind(operand)) || before.op == npos ||
            !statement_can_follow(in_case_body))
            return false;
        const size_t open = next_code(next + 1);
        if (kind(next) != TK::Hash || open == npos || kind(open) != TK::OpenParenthesis)
            return true;
        const size_t after = next_code(past_group(open) + 1);
        return whole_assignment(before) && (after == npos || kind(after) != TK::DoubleColon);
    }
    // Does the line that starts at `next` begin with a label or a case item's
    // labels, after a macro in an item that has assigned?  Its `:` belongs to
    // no `?` before the macro.
    bool labels_statement(size_t macro, size_t next) const {
        const Assigned& before = assignment_before(macro);
        if (before.op == npos || before.questions > 0)
            return false;
        for (size_t x = next; x != npos; x = next_code(past_group(x) + 1)) {
            if (kind(x) == TK::Colon)
                return x != next;
            if (is_question(x) || is_assignment_op(kind(x)) || kind(x) == TK::Semicolon ||
                stops_item(x) || macro_ends_line(x))
                return false;
        }
        return false;
    }
    // The assignment before `i` in its item, outside the brackets `i` is not
    // in: the item's first assignment operator (a `<=` after it compares), or
    // npos.
    const Assigned& assignment_before(size_t i) const {
        if (i == assigned_.of)
            return assigned_;
        Assigned found{i, npos, 0};
        int questions = 0;
        for (size_t p = prev_code(i); p != npos; p = prev_code(p)) {
            if (kind(p) == TK::Semicolon || stops_item(p) || ends_item(p) ||
                (match(p) != npos && match(p) > p))
                break;
            if (is_assignment_op(kind(p)))
                found = {i, p, questions};
            if (p == assigned_.of) {
                if (assigned_.op != npos)
                    found = {i, assigned_.op, questions + assigned_.questions};
                break;
            }
            questions += is_question(p) ? 1 : kind(p) == TK::Colon ? -1 : 0;
            if (match(p) != npos)
                p = match(p);
        }
        return assigned_ = found;
    }
    // Is there a macro at `i` whose invocation ends its source line?
    bool macro_ends_line(size_t i) const {
        return i != npos && kind(i) == TK::MacroUsage && t_[invocation_end(i)].lex.ends_source_line;
    }
    // The last token of the type name that starts at `first`, read up to
    // `end`: `T`, `pkg::cfg_t`, `mailbox #(item_c)`, `base_c
    // #(int)::this_t`, and `my_if.mp` with a declarator right after it.  The
    // one place that says how far a type name reaches: what an item is
    // (classify_named()) and where its declarator can stand
    // (declares_variable()) both follow from it.
    size_t type_name_end(size_t first, size_t end) const {
        size_t last = first;
        for (size_t part; (part = next_scoped_part(last, end)) != npos;)
            last = part;
        const size_t next = next_code_before(last + 1, end);
        if (next != npos && kind(next) == TK::Hash) {
            const size_t open = next_code_before(next + 1, end);
            const size_t close = open != npos && kind(open) == TK::OpenParenthesis ? match(open) : npos;
            return close == npos || close >= end ? last : close;
        }
        if (next != npos && last == first && kind(next) == TK::Dot) {
            const size_t modport = next_code_before(next + 1, end);
            const size_t declarator = modport == npos ? npos : next_code_before(modport + 1, end);
            if (declarator != npos && kind(modport) == TK::Identifier && kind(declarator) == TK::Identifier)
                return modport;
        }
        return last;
    }
    // The last token of the net delay at `hash`: `#5`, `#(1, 2)`, `#pkg::D`.
    size_t delay_end(size_t hash, size_t end) const {
        const size_t value = next_code_before(hash + 1, end);
        if (value == npos)
            return hash;
        if (kind(value) == TK::OpenParenthesis)
            return match(value) < end ? match(value) : hash;
        return is_identifier_like(t_[value]) ? type_name_end(value, end) : value;
    }
    // The last token before the declarators of the declaration or port at
    // `first`, read up to `end`: the qualifiers, the direction and the net
    // type with its strength (`rand`, `input wire`, `tri (strong0, weak1)
    // vectored`), the type name (`pkg::t`, `my_if #(8).mp`) or a type keyword.
    // One word alone after the first of those is the name
    // (`input a`, `wire w`), and a word a macro follows is the type.
    size_t declared_type_end(size_t first, size_t end) const {
        const auto introduces_type = [&](size_t k) {
            const TK w = kind(k);
            return is_port_direction(w) || qualifier(k) || w == TK::VarKeyword || w == TK::InterfaceKeyword ||
                   w == TK::WireKeyword || has_trait(w, NetType) || w == TK::VectoredKeyword ||
                   w == TK::ScalaredKeyword;
        };
        size_t last = first;
        size_t k = first;
        for (; k != npos; k = next_code_before(last + 1, end)) {
            if (introduces_type(k))
                last = k;
            else if (k != first && kind(k) == TK::OpenParenthesis && match(k) < end)
                last = match(k); // a net's strength
            else
                break;
        }
        if (k == npos || kind(k) == TK::OpenBracket || kind(k) == TK::Hash)
            return last;
        size_t type = is_identifier_like(t_[k]) ? type_name_end(k, end) : k;
        // `my_if.mp`, `interface.mp`: nothing else here has a `.`.
        const size_t dot = kind(k) == TK::Dot ? k : next_code_before(type + 1, end);
        if (dot != npos && kind(dot) == TK::Dot) {
            const size_t modport = next_code_before(dot + 1, end);
            if (modport != npos && kind(modport) == TK::Identifier)
                type = modport;
        }
        return k != first && is_identifier_like(t_[k]) && declared_name(type + 1, end) == npos ? last : type;
    }
    // Does the word at `word` take `next` as what it introduces, a macro of
    // attributes or the like between them?  A qualifier takes the item after
    // it, `bind` an instance after its target; a word that introduces a type
    // or a typed name takes a type.
    bool takes_next(size_t word, size_t next) const {
        const TK w = kind(word);
        const TK k = kind(next);
        const bool names =
            w == TK::TypedefKeyword || w == TK::ParameterKeyword || w == TK::LocalParamKeyword;
        const bool net = has_trait(w, NetType) || w == TK::WireKeyword;
        if (qualifier(word) || w == TK::BindKeyword)
            return true;
        if (!names && !net && w != TK::FunctionKeyword && w != TK::VarKeyword &&
            !is_port_direction(w))
            return false;
        if (k == TK::VirtualKeyword || k == TK::ClassKeyword || k == TK::InterfaceKeyword ||
            k == TK::MacroUsage)
            return true;
        if (has_trait(k, NetType) || k == TK::WireKeyword)
            return is_port_direction(w);
        if (qualifier(next))
            return w == TK::FunctionKeyword;
        const ItemKind item = classify(next, size() - 1);
        return item == ItemKind::Instance
                   ? w == TK::FunctionKeyword
                   : item == ItemKind::Declaration && !is_port_direction(k) &&
                         !starts_new_statement_keyword(k);
    }
    // The first code token after `idx` and after any `[...]` dimensions
    // that follow.
    size_t next_past_dimensions(size_t idx) const {
        size_t n = next_code(idx + 1);
        while (n != npos && kind(n) == TK::OpenBracket && match(n) != npos)
            n = next_code(match(n) + 1);
        return n;
    }
    // The macro at `macro` sits where an item can start and shares its line
    // with what follows: is its invocation the whole item?  The token after
    // it must begin a new one.
    //
    // `in_case_item`: the macro is the statement of a case item.  Its
    // successor there can be the next item's label -- any expression -- so
    // only a token that continues the operand keeps them together.
    // `in_case_body`: the macro is directly in a case body, also where the
    // next item could start (after an `else`).
    bool same_line_end(size_t macro, bool in_case_item, bool in_case_body) const {
        const size_t end = invocation_end(macro);
        const bool has_args = end != macro;
        // `` `M(x) (* keep *) logic k; `` -- an attribute belongs to the item
        // after it, so that item decides; its `(` does not carry on the
        // operand.  Not for a macro inside an attribute.  Nor in a case body:
        // a label takes no attribute, so the item's statement goes on.
        size_t next = next_code(end + 1);
        if (!in_case_body && !t_[end].lex.in_attribute_instance)
            while (next != npos && t_[next].lex.in_attribute_instance)
                next = next_code(next + 1);
        if (next == npos)
            return true;
        const TK k = kind(next);
        if (continues_operand(k))
            return false;
        if (in_case_item)
            return true;
        if (k == TK::MacroUsage) {
            // `` `T_DATA `CAT(d, 2); `` declares a name spelled by a macro; the
            // first macro is its type.  `` `CHECK_A `CHECK_B(x) `` are two
            // items.
            if (!has_args) {
                const size_t after = next_past_dimensions(invocation_end(next));
                if (after != npos &&
                    (kind(after) == TK::Semicolon || kind(after) == TK::Comma || kind(after) == TK::Equals))
                    return false;
            }
            return true;
        }
        if (starts_new_statement_keyword(k) || k == TK::SystemIdentifier)
            return true;
        if (starts_declaration_keyword(k))
            return has_args;
        if (k == TK::Identifier) {
            const size_t after = next_past_dimensions(next);
            const TK a = after == npos ? TK::Unknown : kind(after);
            // `` `MY_T(8) sig; `` declares `sig`; `` `uvm_info(...) foo = 1; ``
            // and `` `ASSERT(...) prim_x u_x (...); `` are new items.
            if (has_args)
                return !(a == TK::Semicolon || a == TK::Comma);
            // A bare macro before a name is a type or prefix (`` `T_DATA d0;
            // ``, `` `MOD u (...) ``) unless that name is plainly assigned or
            // stepped.
            return is_assignment_op(a) || a == TK::DoublePlus || a == TK::DoubleMinus;
        }
        return false;
    }

    // ---- roles that read items ------------------------------------------------

    void item_roles() {
        delays();
        operators();
        for (size_t i = 0; i < size(); ++i)
            if (t_[i].immutable.syntax.starts_item && code(t_[i]))
                instance(i);
        for (size_t i = 0; i < size(); ++i)
            if (kind(i) == TK::OpenBracket && code(t_[i]) && trailing_dimension(i))
                set_role(i, TokenRole::TrailingDimensionOpen);
        members();
        nested_body_levels();
        separators();
        enum_values();
        modport_directions();
        connections();
        macro_rows();
        declarations();
        header_ports();
    }

    // ---- brace-body members --------------------------------------------------

    // A brace body the walk crosses whole -- a struct or union body (a
    // StructBody), a statement block inside brackets (`if (x.randomize()
    // with { a < b; })`) -- holds members, which are no items.  A member
    // starts at the body's first code token, after a control's header or
    // `else` in it when brace-less (nested_body), after a member's `;`
    // (BlockItemSemicolon), after a macro that ends one (MacroItemEnd), and
    // after a nested statement block's `}` (`if (c) { x; }` / `y;`) -- not a
    // nested struct body's, whose declarator follows it (`union packed {
    // ... } u;`), nor a `with { ... }`'s, an operand; the body's own `}` starts none.  Its kind is what an item
    // starting there would be (classify()), read up to the next member's
    // start or the body's `}`.  (One forward walk for the starts; each
    // member's read crosses its own tokens once.)
    bool member_start(size_t x) const {
        if (!code(t_[x]) || t_[x].immutable.syntax.starts_item)
            return false;
        const size_t b = t_[x].immutable.syntax.enclosing_open;
        if (b == npos || kind(b) != TK::OpenBrace || !opens_brace_body(t_[b]) || match(x) == b)
            return false;
        const size_t p = prev_code(x);
        if (p == npos)
            return false;
        const TokenRole pr = role(p);
        const size_t nested = pr == TokenRole::ScopeClose ? match(p) : npos;
        return p == b || pr == TokenRole::BlockItemSemicolon || pr == TokenRole::MacroItemEnd ||
               (nested != npos && opens_statement_block(t_[nested]) && !opens_with_block(t_, nested) &&
                t_[nested].immutable.syntax.enclosing_open == b);
    }
    void members() {
        std::vector<size_t> starts;
        std::vector<bool> body(size(), false); // starts a nested_body
        for (size_t x = 0; x < size(); ++x) {
            if (const size_t b = t_[x].immutable.syntax.nested_body; b != npos)
                body[b] = true;
            if (body[x] || member_start(x)) {
                starts.push_back(x);
                t_[x].immutable.syntax.member_kind = ItemKind::Unknown;
            }
        }
        for (const size_t x : starts) {
            const size_t b = t_[x].immutable.syntax.enclosing_open;
            const size_t close = match(b);
            size_t last = x;
            for (size_t y = past_group(x); y != npos;) {
                last = y;
                y = next_code(y + 1);
                if (y == npos || y == close || t_[y].immutable.syntax.member_kind != ItemKind::None ||
                    t_[y].immutable.syntax.enclosing_open != b)
                    break;
                y = past_group(y);
            }
            size_t k = past_attributes(x);
            while (k != npos && k < last && qualifier(k))
                k = next_code(k + 1);
            t_[x].immutable.syntax.member_kind = k == npos || k > last ? ItemKind::Unknown : classify(k, last);
        }
    }

    // block_level: one more in each brace-less body in a statement block
    // inside parentheses (nested_body), from the own-line comments above it
    // to the end of its statement -- its `;` or macro, its block's `}`, or,
    // a control's, the end of the last body it owns.
    void nested_body_levels() {
        // Innermost first (a body comes after its header), so the bodies a
        // body owns have their ends.
        std::vector<size_t> end(size(), npos);
        std::vector<int> step(size() + 1, 0);
        for (size_t h = size(); h-- > 0;) {
            const size_t body = t_[h].immutable.syntax.nested_body;
            if (body == npos || end[body] != npos)
                continue;
            size_t last = npos;
            for (size_t s = body;;) {
                const size_t inner = t_[s].immutable.syntax.nested_body;
                last = inner != npos ? end[inner] : nested_statement_end(s);
                const size_t clause = kind(s) == TK::IfKeyword ? next_code(last + 1) : npos;
                if (clause == npos || kind(clause) != TK::ElseKeyword)
                    break;
                // `else if (...)`: the statement goes on with that `if`.
                const size_t after = next_code(clause + 1);
                s = t_[clause].immutable.syntax.nested_body == npos && after != npos && kind(after) == TK::IfKeyword
                        ? after
                        : clause;
            }
            end[body] = last;
            size_t start = body;
            while (start > h + 1 && is_own_line_comment(t_[start - 1]))
                --start;
            ++step[start];
            --step[last + 1];
        }
        int level = 0;
        for (size_t x = 0; x < size(); ++x) {
            level += step[x];
            SyntaxFacts& s = t_[x].immutable.syntax;
            s.block_level = static_cast<uint16_t>(s.block_level + level);
        }
    }
    // The end of the statement that starts at `s` in a statement block,
    // up to its first block's `}`; no `else` read.
    size_t nested_statement_end(size_t s) const {
        const size_t block = t_[s].immutable.syntax.enclosing_open;
        const size_t close = match(block);
        size_t last = s;
        for (size_t x = s; x != npos && x < close; x = next_code(last + 1)) {
            last = past_group(x);
            if (last != x && opens_statement_block(t_[x]))
                break;
            if (role(last) == TokenRole::BlockItemSemicolon || role(last) == TokenRole::MacroItemEnd)
                break;
        }
        return last;
    }

    // ---- separators --------------------------------------------------------------

    // A `,` at the depth its item starts at (or directly in a brace body,
    // where its member starts) is an ItemComma, between the item's
    // declarators, instances, modport items or case labels; any other one a
    // ListComma, between the elements of its bracket.  Between two events of an
    // `@( )`, in parentheses of their own too, it is an EventSeparator, as the
    // `or` there is.
    void separators() {
        std::vector<bool> holds_events(size(), false); // by opener
        for (size_t x = 0; x < size(); ++x) {
            const SyntaxFacts& s = t_[x].immutable.syntax;
            const size_t e = s.enclosing_open;
            const bool among_events = e != npos && holds_events[e];
            holds_events[x] = s.bracket == BracketKind::EventList ||
                              (s.bracket == BracketKind::Grouping && among_events);
            if (!code(t_[x]) || (kind(x) != TK::Comma && !(kind(x) == TK::OrKeyword && among_events)))
                continue;
            if (among_events) {
                set_role(x, TokenRole::EventSeparator);
                continue;
            }
            const size_t own = s.item_first == npos ? npos : t_[s.item_first].immutable.syntax.enclosing_open;
            const bool body = e != npos && kind(e) == TK::OpenBrace && opens_brace_body(t_[e]);
            set_role(x, e == own || body ? TokenRole::ItemComma : TokenRole::ListComma);
        }
    }

    // ---- enum values ---------------------------------------------------------

    // The `=` directly in an enum's body: EnumValueAssign.
    void enum_values() {
        for (size_t x = 0; x < size(); ++x) {
            if (!code(t_[x]) || kind(x) != TK::Equals)
                continue;
            const size_t open = t_[x].immutable.syntax.enclosing_open;
            if (open != npos && t_[open].immutable.syntax.bracket == BracketKind::EnumBody)
                set_role(x, TokenRole::EnumValueAssign);
        }
    }

    // ---- modport directions --------------------------------------------------

    // The first token of each element of `modport m (input a, b, import f);`
    // that is a direction or stands for one: ModportDirection.
    void modport_directions() {
        for (size_t x = 0; x < size(); ++x) {
            if (!code(t_[x]))
                continue;
            const SyntaxFacts& s = t_[x].immutable.syntax;
            // After a `,` or a macro that is an element of its own.
            const size_t open = s.role == TokenRole::ListComma ? s.enclosing_open
                                : ends_item(x) ? t_[invocation_of(x)].immutable.syntax.enclosing_open : npos;
            const bool after_element = open != npos && bracket(open) == BracketKind::ModportPorts;
            if (!after_element && (s.bracket != BracketKind::ModportPorts || match(x) == npos || match(x) < x))
                continue;
            size_t first = next_code(x + 1);
            while (first != npos && t_[first].lex.in_attribute_instance)
                first = next_code(first + 1);
            if (first != npos && (is_port_direction(kind(first)) || kind(first) == TK::ImportKeyword ||
                                  kind(first) == TK::ExportKeyword || kind(first) == TK::ClockingKeyword))
                set_role(first, TokenRole::ModportDirection);
        }
    }

    // ---- connections ---------------------------------------------------------

    // The `(` of `.name(...)` in an instance's connections or parameter
    // overrides: ConnectionOpen.  A list is named or positional, never both,
    // so one element that starts with a `.` makes every `.name(` directly in
    // the list a connection, whatever stands before it: a directive can hide
    // its comma, and a macro bring it (`` `PORTS .a(x) ``).  `x.f(y)` is one
    // element of a positional list, or stands inside a connection's own `(`.
    void connections() {
        std::vector<bool> named(size(), false);
        size_t before = npos;
        for (size_t x = 0; x < size(); ++x) {
            if (!code(t_[x]))
                continue;
            const size_t open = before == npos                           ? npos
                                : role(before) == TokenRole::ListComma ? t_[before].immutable.syntax.enclosing_open
                                                                       : before;
            before = x;
            if (!holds_connections(open))
                continue;
            size_t first = x;
            while (first != npos && t_[first].lex.in_attribute_instance)
                first = next_code(first + 1);
            while (first != npos && kind(first) == TK::MacroUsage)
                first = next_code(invocation_end(first) + 1);
            if (first != npos && kind(first) == TK::Dot)
                named[open] = true;
        }
        for (size_t x = 0; x < size(); ++x) {
            const size_t open = t_[x].immutable.syntax.enclosing_open;
            if (!code(t_[x]) || kind(x) != TK::OpenParenthesis || open == npos || !named[open])
                continue;
            const size_t name = prev_code(x);
            const size_t dot = name == npos ? npos : prev_code(name);
            if (dot != npos && kind(dot) == TK::Dot)
                set_role(x, TokenRole::ConnectionOpen);
        }
    }
    bool holds_connections(size_t open) const {
        return open != npos && match(open) != npos && match(open) > open &&
               (bracket(open) == BracketKind::InstancePorts || bracket(open) == BracketKind::InstanceParams);
    }

    // ---- macro rows ----------------------------------------------------------

    // `` x = `X(a) `X(b) `` -- an invocation right after another one is the
    // next of a row of them; when the row sits inside an expression (see
    // macro_in_expression()), the calls supply their own operators, and the
    // invocation before each next one ends with an ExpressionMacroEnd -- but
    // for one whose last token has a role already: a MacroItemEnd ends the
    // item there, and at a MacroLineBreak the user's break stands.  One
    // forward walk: each invocation knows its row's first.
    void macro_rows() {
        std::vector<size_t> head(size(), npos);
        for (size_t x = 0; x < size(); ++x) {
            if (!code(t_[x]) || kind(x) != TK::MacroUsage)
                continue;
            const size_t before = prev_code(x);
            const size_t prior = before == npos ? npos : macro_invocation_start(t_, before);
            head[x] = prior != npos && head[prior] != npos ? head[prior] : x;
            if (prior == npos || role(before) != TokenRole::None)
                continue;
            if (row_in_expression(head[x]))
                set_role(before, TokenRole::ExpressionMacroEnd);
        }
    }
    // `` x = `A `` -- does the macro invocation starting at `macro`, with the
    // row of invocations side by side before it, sit inside an expression?
    bool macro_in_expression(size_t macro) const { return row_in_expression(first_of_row(macro)); }
    // The first macro of the row of invocations side by side that ends with
    // the one at `macro`.
    size_t first_of_row(size_t macro) const {
        size_t first = macro;
        for (size_t before; first != row_.of && (before = prev_code(first)) != npos;) {
            const size_t start = macro_invocation_start(t_, before);
            if (start == npos)
                break;
            first = start;
        }
        if (first == row_.of)
            first = row_.first;
        row_ = {macro, first};
        return first;
    }
    // Does the row of invocations starting at `first` sit inside an
    // expression: after an operator, an assignment's `=`, a `?` or the opener
    // of an expression's group or list?  Where one of elements opens it is
    // the first of them (opens_elements()).
    bool row_in_expression(size_t first) const {
        const size_t before = prev_code(first);
        if (before == npos || control_before(before) != npos)
            return false;
        const TK k = kind(before);
        return is_binary_op(k) || is_assignment_op(k) || k == TK::Question || k == TK::OpenBracket ||
               k == TK::ApostropheOpenBrace ||
               ((k == TK::OpenParenthesis || k == TK::OpenBrace) && !opens_elements(before));
    }

    // ---- declarations and assignments ------------------------------------------

    // At the first token of every item and brace-body member, past its
    // attributes: does a declaration var_declaration lines up start there?
    // Read up to the next item's or member's start.  Its first token takes
    // DeclarationStart, its packed dimension's `[` PackedDimensionOpen, its
    // `;` DeclarationEnd, and its declarators their own roles (declarators()).
    // A port declared in a body (`output reg q = 1;`) takes them, too, but
    // starts with a PortDirection.  An item that is neither can assign
    // (statement_assignment()).
    void declarations() {
        std::vector<size_t> units;
        for (size_t x = 0; x < size(); ++x)
            if (code(t_[x]) && (t_[x].immutable.syntax.starts_item ||
                                t_[x].immutable.syntax.member_kind != ItemKind::None))
                units.push_back(x);
        for (size_t u = 0; u < units.size(); ++u) {
            const size_t end = u + 1 < units.size() ? units[u + 1] : size();
            size_t first = units[u];
            while (t_[first].lex.in_attribute_instance) {
                const size_t n = next_code_before(first + 1, end);
                if (n == npos)
                    break;
                first = n;
            }
            VariableDeclaration d;
            const bool plain = role(first) == TokenRole::None;
            if (plain && declares_variable(first, end, d)) {
                set_role(first, TokenRole::DeclarationStart);
            } else if (plain && declares_port(first, end, d)) {
                set_role(first, TokenRole::PortDirection);
            } else {
                statement_assignment(first, end);
                continue;
            }
            if (d.end < size() && kind(d.end) == TK::Semicolon)
                set_role(d.end, TokenRole::DeclarationEnd);
            if (d.packed != npos && role(d.packed) == TokenRole::None)
                set_role(d.packed, TokenRole::PackedDimensionOpen);
            declarators(d.name, d.end);
        }
    }
    // The assignment operator of the item from `first` to `end`, which
    // declares no variable and no port: StatementAssign, but for a `<=`
    // (operators()).  Nothing is assigned by a clocking signal (`input a =
    // top.b;`) or where an `=` names the C linkage (`import "DPI-C" c_f =
    // function void f();`), nor in a macro's arguments.
    void statement_assignment(size_t first, size_t end) {
        const SyntaxFacts& at = t_[first].immutable.syntax;
        if (at.member_kind != ItemKind::None || at.paren_depth > 0 || is_port_direction(kind(first)) ||
            kind(first) == TK::ImportKeyword || kind(first) == TK::ExportKeyword)
            return;
        const size_t op = first_beside(first, end, [&](size_t k) {
            return is_assignment_op(kind(k)) && role(k) != TokenRole::RelationalLessEqual;
        });
        if (op != npos && role(op) == TokenRole::None)
            set_role(op, TokenRole::StatementAssign);
    }
    // `module m (input logic [7:0] a = 1, b, bus_if.master c);` -- the ports
    // of a header take the roles of declarators, too, and what each starts
    // with a PortDirection or a PortTypeName.  A name alone is a declarator
    // after a port that declares (`b`), and else a non-ANSI header's.  A macro
    // alone is none (`` `PORTS ``, `` `P, ``): what it stands for is not known,
    // so not whether the names after it declare.  One that ends an item is the
    // last token of its element, too, and keeps the macro's role where it is a
    // name (`` input logic `NM ``).
    void header_ports() {
        for (size_t open = 0; open < size(); ++open) {
            const size_t close = match(open);
            if (bracket(open) != BracketKind::PortList || close == npos || close < open)
                continue;
            bool ansi = false;
            size_t comma = open; // the next one, for the elements macros end before it, too
            for (size_t begin = open + 1, end = 0; begin < close; begin = end + 1) {
                if (comma < begin)
                    comma = first_top_level_comma(begin, close);
                end = comma;
                size_t first = next_code_before(begin, end);
                size_t macro = npos;
                for (size_t k = begin; k < end && macro == npos; ++k)
                    if (ends_element(k, open))
                        macro = k;
                // Where the element's tokens stop: at the `,`, or after the macro.
                const size_t stop = macro == npos ? end : macro + 1;
                if (macro != npos)
                    end = macro;
                while (first != npos && t_[first].lex.in_attribute_instance)
                    first = next_code_before(first + 1, stop);
                // `.a(x)`, `input .a(x)`, `{a, b}` -- an explicit port and a
                // non-ANSI header's concatenation declare no name.
                const size_t second = first == npos ? npos : next_code_before(first + 1, stop);
                if (first != npos && is_port_direction(kind(first)))
                    set_role(first, TokenRole::PortDirection);
                if (first == npos || kind(first) == TK::Dot || kind(first) == TK::OpenBrace ||
                    (second != npos && role(second) == TokenRole::NamedItemDot))
                    continue;
                VariableDeclaration d;
                size_t eq = npos;
                declaration_semicolon(first, stop, eq);
                if (read_port(first, stop, eq, d)) {
                    ansi = true;
                    if (role(first) == TokenRole::None &&
                        (kind(first) == TK::Identifier || kind(first) == TK::InterfaceKeyword))
                        set_role(first, TokenRole::PortTypeName);
                    if (d.packed != npos && role(d.packed) == TokenRole::None)
                        set_role(d.packed, TokenRole::PackedDimensionOpen);
                    declarators(d.name, stop);
                } else if (kind(first) != TK::MacroUsage ||
                           next_code_before(invocation_end(first) + 1, stop) != npos) {
                    // Only a port that declares has a default: `(a = 1, b)`.
                    ansi = ansi || eq != npos;
                    if (ansi)
                        declarators(first, stop);
                }
            }
        }
    }
    // What declares_variable() or read_port() read: the packed dimension's
    // `[` (npos without one), the first declarator's name, and the `;`, or
    // where the read stopped when none came.
    struct VariableDeclaration {
        size_t packed = npos;
        size_t name = npos;
        size_t end = npos;
    };
    // `a, b [2] = '{0, 1}` -- each declarator from the first one's `name` up
    // to `end`: its name takes DeclaratorName, the `[` of its first unpacked
    // dimension TrailingDimensionOpen, the `=` before its initializer
    // InitializerAssign.  What starts with no name (`a, , b`,
    // while the user types) is no declarator, and ends none after it.
    void declarators(size_t name, size_t end) {
        for (size_t begin = name; begin < end;) {
            const size_t first = next_code_before(begin, end);
            const size_t comma = first_top_level_comma(begin, end);
            begin = comma + 1;
            if (first == npos || !is_identifier_like(t_[first]))
                continue;
            if (role(first) == TokenRole::None)
                set_role(first, TokenRole::DeclaratorName);
            const size_t eq = first_beside(first, comma, [&](size_t k) { return kind(k) == TK::Equals; });
            if (eq != npos)
                set_role(eq, TokenRole::InitializerAssign);
            const size_t dimension = first_beside(first, eq != npos ? eq : comma,
                                                  [&](size_t k) { return kind(k) == TK::OpenBracket; });
            if (dimension != npos)
                set_role(dimension, TokenRole::TrailingDimensionOpen);
        }
    }
    static bool opens_group(TK k) {
        return k == TK::OpenParenthesis || k == TK::OpenBracket || k == TK::OpenBrace || k == TK::ApostropheOpenBrace;
    }
    // The closer of the group `open` starts when it closes before `end`, else npos.
    size_t close_before(size_t open, size_t end) const {
        const size_t close = match(open);
        return close == npos || close <= open || close >= end ? npos : close;
    }
    // The declaration's top-level `;` before `end`, or npos; `eq` its first
    // top-level `=`.
    size_t declaration_semicolon(size_t first, size_t end, size_t& eq) const {
        const size_t semi = first_beside(first, end, [&](size_t k) { return kind(k) == TK::Semicolon; });
        eq = first_beside(first, semi == npos ? end : semi, [&](size_t k) { return kind(k) == TK::Equals; });
        return semi;
    }
    // The first code token in [first, end) that `is` holds for and that stands
    // in no bracket `first` is not in, else npos.  A `(` never closed, as
    // while the user types, holds nothing past its item.
    template <class Is>
    size_t first_beside(size_t first, size_t end, Is is) const {
        const size_t around = t_[first].immutable.syntax.enclosing_open;
        for (size_t k = first; k < end; ++k)
            if (code(t_[k]) && t_[k].immutable.syntax.enclosing_open == around && is(k))
                return k;
        return npos;
    }
    // The first top-level `,` in [begin, end), else `end`.
    size_t first_top_level_comma(size_t begin, size_t end) const {
        for (size_t k = begin; k < end; ++k) {
            if (!code(t_[k]))
                continue;
            if (opens_group(kind(k))) {
                k = close_before(k, end);
                if (k == npos)
                    break;
            } else if (kind(k) == TK::Comma) {
                return k;
            }
        }
        return end;
    }
    // The name of the declarator in [begin, end), past the type: the last
    // word; dimensions, groups and a net's delay hold none.  A macro spells the
    // name only where no word is one: in `` logic `W a `KEEP `` one stands for
    // a range and one for an attribute.
    size_t declared_name(size_t begin, size_t end) const {
        size_t word = npos, macro = npos;
        for (size_t k = begin; k < end; ++k) {
            if (!code(t_[k]))
                continue;
            if (opens_group(kind(k))) {
                k = close_before(k, end);
                if (k == npos)
                    break;
            } else if (kind(k) == TK::Hash) {
                k = delay_end(k, end);
            } else if (kind(k) == TK::MacroUsage) {
                macro = std::min(macro, k);
            } else if (is_identifier_like(t_[k])) {
                word = k;
            }
        }
        return word != npos ? word : macro;
    }
    // `input my_cls#(int, 3)::t [1:0] a = f(x, y), b;` -- a port declared in a
    // body, read up to `end`.  A clocking block's `input v;` is a signal.
    bool declares_port(size_t first, size_t end, VariableDeclaration& out) const {
        const SyntaxFacts& at = t_[first].immutable.syntax;
        if (!is_port_direction(kind(first)) || at.paren_depth != 0 || at.in_clocking_block)
            return false;
        size_t eq = npos;
        const size_t semi = declaration_semicolon(first, end, eq);
        return semi != npos && read_port(first, semi, eq, out);
    }
    // The first declarator of the port from `first` up to its `,`, or `end`;
    // `eq` as declaration_semicolon() gives it.
    bool read_port(size_t first, size_t end, size_t eq, VariableDeclaration& out) const {
        const size_t stop = first_top_level_comma(first + 1, eq == npos ? end : eq);
        const size_t name = declared_name(declared_type_end(first, stop) + 1, stop);
        if (name == npos)
            return false;
        size_t packed = npos;
        for (size_t k = first + 1; k < name && packed == npos; ++k)
            if (kind(k) == TK::OpenBracket &&
                t_[k].immutable.syntax.enclosing_open == t_[first].immutable.syntax.enclosing_open)
                packed = k;
        out = {packed, name, end};
        return true;
    }
    // Does a variable declaration var_declaration lines up start at `first`
    // (past attributes), read up to `end`?  `out` gets what it read.  A
    // leading type keyword is not enough: `void'(...)` and `int'(x)` are
    // casts, `static function base #(T) create();` is a subroutine header,
    // `int W = 8)` inside parentheses a later line of a wrapped list, `input`
    // a port's, `virtual class` a class; and a name before a name is not
    // either: `arr[i] <= d;`, `x[0]: y = 1;`, `data[0] < data[1];`,
    // `ifs[i].ready = r;` and `memory u_mem();` are no declarations.  A
    // declaration broken past its `=` is one by what comes before the `=`.
    bool declares_variable(size_t first, size_t end, VariableDeclaration& out) const {
        if (first == npos || end <= first || is_port_direction(kind(first)))
            return false;
        // A struct member is a declaration inside parentheses too:
        // `parameter type t = struct packed { logic a; }`.
        const size_t open = t_[first].immutable.syntax.enclosing_open;
        if (t_[first].immutable.syntax.paren_depth > 0 && !(open != npos && bracket(open) == BracketKind::StructBody))
            return false;
        const size_t after_first = next_code_before(first + 1, end);
        if (after_first != npos && kind(after_first) == TK::Apostrophe)
            return false;
        for (size_t k = first; k < end; ++k)
            if (code(t_[k]) && (kind(k) == TK::FunctionKeyword || kind(k) == TK::TaskKeyword))
                return false;
        size_t eq = npos;
        size_t semi = declaration_semicolon(first, end, eq);
        if (semi == npos && eq == npos)
            return false;
        if (semi == npos)
            semi = end;
        // `tri0 t;`, `genvar g;`, `local int b;`, `virtual my_if vif;`.
        const TK lead = kind(first);
        bool plausible = has_trait(lead, DeclarationLeading) || lead == TK::VarKeyword || has_trait(lead, NetType) ||
                         lead == TK::GenVarKeyword || lead == TK::LocalKeyword || lead == TK::ProtectedKeyword;
        if (lead == TK::VirtualKeyword) {
            // `virtual class base;` declares a class, not a handle.
            const size_t nx = next_code_before(first + 1, semi);
            plausible = nx != npos && kind(nx) != TK::ClassKeyword;
        }
        // `local::x = 1;` -- `local::` (in an inline constraint) scopes a
        // name; it qualifies no declaration.
        if (lead == TK::LocalKeyword) {
            const size_t nx = next_code_before(first + 1, semi);
            plausible = nx == npos || kind(nx) != TK::DoubleColon;
        }
        // The last token of a leading type name.
        size_t type_last = first;
        if (!plausible && is_identifier_like(t_[first])) {
            type_last = type_name_end(first, semi);
            const size_t nx = next_code_before(type_last + 1, semi);
            plausible = nx != npos && (is_identifier_like(t_[nx]) || kind(nx) == TK::OpenBracket);
        }
        if (!plausible)
            return false;
        // A declaration's only top-level assignment is its initializer `=`,
        // and it holds no case item's colon, no expression operator and no
        // member select past a dimension.
        const size_t stop = eq == npos ? semi : eq;
        for (size_t k = first; k < stop; ++k)
            if (code(t_[k]) && role(k) == TokenRole::CaseItemColon)
                return false;
        bool after_select = false;
        for (size_t k = first; k < stop; ++k) {
            if (!code(t_[k]))
                continue;
            const TK kk = kind(k);
            if (opens_group(kk)) {
                // `static enum {A, B} x;` spans lines, as `enum {A, B} x;`.
                if (bracket(k) == BracketKind::EnumBody || bracket(k) == BracketKind::StructBody)
                    return false;
                const bool select = kk == TK::OpenBracket;
                k = close_before(k, stop);
                if (k == npos)
                    break;
                after_select = after_select || select;
            } else if (is_assignment_op(kk) || is_expression_operator(kk) || (after_select && kk == TK::Dot)) {
                return false;
            }
        }
        const size_t first_delim = first_top_level_comma(first + 1, stop);
        type_last = declared_type_end(first, first_delim);
        const size_t first_name = declared_name(type_last + 1, first_delim);
        if (first_name == npos)
            return false;
        // `memory u_mem();`, `sub u_c [3:0] (...)` -- a parenthesised tail
        // after the name instantiates; a macro named as the declarator
        // (`logic `CAT(foo, _q);`) is one unit.
        const size_t name_end = kind(first_name) == TK::MacroUsage ? invocation_end(first_name) : first_name;
        if (name_end >= semi)
            return false;
        size_t after_name = next_code(name_end + 1);
        while (after_name != npos && kind(after_name) == TK::OpenBracket && match(after_name) != npos)
            after_name = next_code(match(after_name) + 1);
        if (after_name != npos && after_name < semi && kind(after_name) == TK::OpenParenthesis)
            return false;
        size_t packed = npos;
        for (size_t k = type_last + 1; k < first_name; ++k)
            if (kind(k) == TK::OpenBracket) {
                packed = k;
                break;
            }
        // `arr[p.value] = 3;` -- a name inside the dimension subscripts.
        if (packed != npos) {
            const size_t close = match(packed);
            if (close != npos && first_name > packed && first_name < close)
                return false;
        }
        out = {packed, first_name, semi};
        return true;
    }

    ItemKind item_kind(size_t i) const { return t_[i].immutable.syntax.item_kind; }
    BracketKind bracket(size_t i) const { return t_[i].immutable.syntax.bracket; }
    void set_bracket(size_t open, BracketKind k) {
        t_[open].immutable.syntax.bracket = k;
        const size_t close = match(open);
        if (close != npos && close > open)
            t_[close].immutable.syntax.bracket = k;
    }
    // The code token before `i`, npos at the start.
    size_t prev_code(size_t i) const {
        while (i-- > 0)
            if (code(t_[i]))
                return i;
        return npos;
    }
    // The first code token at or after `i` and before `end`, npos if none.
    size_t next_code_before(size_t i, size_t end) const {
        const size_t n = next_code(i);
        return n < end ? n : npos;
    }
    bool depth0(size_t i) const {
        const SyntaxFacts& s = t_[i].immutable.syntax;
        return s.paren_depth == 0 && s.bracket_depth == 0 && s.brace_depth == 0;
    }

    // `#(d) x = 1;`, `x = #(d) y;`, `assign #(1) a = b;`, `always #(5)` --
    // a `#(` that times a statement is a delay: a DelayHash, its `(` a
    // Grouping.  One after a name passes a type's parameters (`cls#(8)::f()`)
    // and stays a ParameterHash; so does every one in a declaration or an
    // instance (`wire #(1) w;`, `and #(1) g (...)`).
    void delays() {
        size_t prev = npos;
        for (size_t i = 0; i < size(); ++i) {
            if (!code(t_[i]))
                continue;
            if (kind(i) == TK::Hash && role(i) == TokenRole::ParameterHash) {
                const bool after_name = prev != npos && (kind(prev) == TK::Identifier || kind(prev) == TK::MacroUsage);
                const size_t open = next_code(i + 1);
                if (open != npos && (delay_[i] || (item_kind(i) == ItemKind::Statement && !after_name))) {
                    set_role(i, TokenRole::DelayHash);
                    set_bracket(open, BracketKind::Grouping);
                }
            }
            prev = i;
        }
    }

    // The `)` closing a control header or a timing control: `if (c)`,
    // `@(e)`, a delay's `#(d)`, and any `#(...)` list.
    bool closes_header(size_t i) const {
        if (kind(i) != TK::CloseParenthesis)
            return false;
        const BracketKind k = bracket(i);
        if (k == BracketKind::ControlHeader || k == BracketKind::EventList || is_parameter_list(k))
            return true;
        const size_t open = match(i);
        const size_t hash = open == npos || open >= i ? npos : prev_code(open);
        return k == BracketKind::Grouping && hash != npos && role(hash) == TokenRole::DelayHash;
    }
    // Can the code token `p` end an operand?  A name, a literal, a closer,
    // a postfix `++`; not a macro that ends its item, nor the end of a timing
    // control (`@(e) ++i;`, `##1 !b`), a control header (`if (c) |a`) or a
    // property's abort condition (`disable iff (r) |a`, `accept_on (r) |a`).
    // Any other `iff` takes an expression: `@(e iff (a) & b)`.
    bool ends_operand(size_t p) const {
        if (ends_item(p) || control_before(p) != npos || bracket(p) == BracketKind::ControlHeader)
            return false;
        if (kind(p) == TK::CloseParenthesis && match(p) != npos && match(p) < p)
            if (const size_t owner = prev_code(match(p)); owner != npos) {
                const TK o = kind(owner);
                const size_t before = o == TK::IffKeyword ? prev_code(owner) : npos;
                if ((before != npos && kind(before) == TK::DisableKeyword) || o == TK::AcceptOnKeyword ||
                    o == TK::RejectOnKeyword || o == TK::SyncAcceptOnKeyword || o == TK::SyncRejectOnKeyword)
                    return false;
            }
        const TK k = kind(p);
        if (k == TK::DoublePlus || k == TK::DoubleMinus)
            return role(p) != TokenRole::PrefixOperator;
        return is_identifier_like(t_[p]) || t_[p].lex.continues_vector_literal || k == TK::IntegerLiteral ||
               k == TK::RealLiteral || k == TK::TimeLiteral || k == TK::UnbasedUnsizedLiteral ||
               k == TK::StringLiteral || k == TK::Dollar || k == TK::CloseParenthesis || k == TK::CloseBracket ||
               k == TK::CloseBrace || k == TK::ThisKeyword || k == TK::SuperKeyword || k == TK::NullKeyword;
    }
    // A `<=` is a NonblockingAssign as its item's first assignment operator
    // outside every delimiter -- after a timing control or a control
    // header, an item's statement starts again (`@(e) q <= d;`).  Inside
    // one (`if (a <= b)`, `{a <= b}`) or after another (`y = a <= b;`,
    // `q <= a <= b;`) it compares.
    //
    // An operator that starts an item or a member, or after nothing that can
    // end an operand (`=`, `(`, `,`, `?`, another operator, a keyword, a
    // macro that ends its item) has no left operand: a PrefixOperator -- `-a`, `&c`, `~^x`, `++i`, and a
    // binary-only one (`@*`).  After an operand `-`, `&`, ... are binary and
    // `++`/`--` postfix.  A `<=` that would assign takes PrefixOperator there
    // too (`q = 1;` then `<= d;`, half-written): it still assigns, but
    // continues no line.  So does one inside a delimiter or after another
    // assignment (`{a; <= b}`): with no left operand there is nothing to
    // compare.  A stream's `<<` keeps its own role.
    void operators() {
        bool assigned = false;
        size_t prev = npos;
        size_t before_attribute = npos;
        size_t attribute_end = npos;
        for (size_t i = 0; i < size(); ++i) {
            const TK k = kind(i);
            const auto no_left_operand = [&] {
                if (prev == npos || t_[i].immutable.syntax.starts_item || member_start(i) || !ends_operand(prev))
                    return true;
                // `` `WAIT ++i; ``: no operand follows a postfix one, so the
                // macro is no operand.
                const size_t next = next_code(i + 1);
                return (k == TK::DoublePlus || k == TK::DoubleMinus) && invocation_of(prev) != npos && next != npos &&
                       kind(next) == TK::Identifier;
            };
            if (k == TK::LessThanEquals) {
                const SyntaxFacts& s = t_[i].immutable.syntax;
                const bool nested = s.paren_depth > 0 || s.bracket_depth > 0 || s.brace_depth > 0;
                const bool prefix = no_left_operand();
                set_role(i, prefix             ? TokenRole::PrefixOperator
                            : nested || assigned ? TokenRole::RelationalLessEqual
                                                 : TokenRole::NonblockingAssign);
            } else if ((is_unary_op(k) || is_sign_or_reduction_op(k) || is_binary_op(k)) &&
                       role(i) == TokenRole::None && no_left_operand()) {
                set_role(i, TokenRole::PrefixOperator);
            }
            // The roles above go on every token of their kind, a directive's
            // or verbatim text's too, as the predicates they replace answered
            // for any token; only code tokens move the walk's state.
            if (!code(t_[i]))
                continue;
            if (t_[i].immutable.syntax.starts_item || k == TK::Semicolon || k == TK::BeginKeyword ||
                has_trait(k, ClosesBlock) || role(i) == TokenRole::CaseItemColon)
                assigned = false;
            if (ends_item(i) || closes_header(i))
                assigned = false;
            else if (depth0(i) && is_assignment_op(k))
                assigned = true;
            // An attribute is no operand: `(* k *) (* l *) ++i`, `a (* k *) + b`.
            if (k == TK::OpenParenthesis && t_[i].lex.in_attribute_instance && match(i) != npos &&
                next_code(i + 1) != npos && kind(next_code(i + 1)) == TK::Star) {
                before_attribute = prev;
                attribute_end = match(i);
            }
            prev = i == attribute_end ? before_attribute : i;
        }
    }

    // An instance's or a named gate's brackets, read from the item starting
    // at `i`: its first token past attributes and a label, or the one after
    // a macro call that leads it (`` `ALERT() dma #(...) dut (...); ``), or
    // the instantiated module of a `bind`.
    void instance(size_t i) {
        size_t ms = i;
        while (ms != npos && (item_kind(ms) == ItemKind::Attribute || item_kind(ms) == ItemKind::Label))
            ms = next_code(ms + 1);
        if (ms == npos || t_[ms].immutable.syntax.item_first != i)
            return;
        if (gate(ms) || module_instance(ms))
            return;
        if (kind(ms) == TK::MacroUsage) {
            const size_t h = next_code(invocation_end(ms) + 1);
            if (h != npos && t_[h].immutable.syntax.item_first == i && (gate(h) || module_instance(h)))
                return;
        }
        // `bind fifo chk u_chk (...)`, `bind top.u_a: u_b chk u_chk (...)`
        // -- the target runs from `bind` to the instantiated module.
        if (kind(ms) == TK::BindKeyword)
            for (size_t h = next_code(ms + 1); h != npos && bind_target(h); h = next_code(h + 1))
                if (module_instance(h))
                    return;
    }
    bool bind_target(size_t h) const {
        const TK k = kind(h);
        return is_identifier_like(t_[h]) || k == TK::Dot || k == TK::Colon || k == TK::Comma ||
               k == TK::OpenBracket || k == TK::CloseBracket || k == TK::IntegerLiteral;
    }
    // Past one `[...]` at `x`, if it is one: the code token after it.
    size_t past_dimension(size_t x) const {
        return x != npos && kind(x) == TK::OpenBracket && past_group(x) != x ? next_code(past_group(x) + 1) : x;
    }
    size_t past_dimensions(size_t x) const {
        for (size_t y; (y = past_dimension(x)) != x;)
            x = y;
        return x;
    }
    size_t past_attributes(size_t x) const {
        while (x != npos && t_[x].lex.in_attribute_instance)
            x = next_code(x + 1);
        return x;
    }
    // `sub u (...)`, `sub #(.W(8)) u (...)`, `sub u_arr[3:0][1:0] (...)`,
    // `sub (* keep *) u (...)`, `sub u1 (...), u2 (...)`, a name at `h`: the
    // module, `[#(...)] [dim] name {dim} (`.  Its `(`s are InstancePorts,
    // its `#(` InstanceParams when the name follows it directly.
    bool module_instance(size_t h) {
        if (!is_identifier_like(t_[h]))
            return false;
        size_t x = next_code(h + 1);
        size_t params = npos;
        if (x != npos && kind(x) == TK::Hash) {
            const size_t open = next_code(x + 1);
            if (open == npos || kind(open) != TK::OpenParenthesis || past_group(open) == open)
                return false;
            params = open;
            x = next_code(past_group(open) + 1);
        }
        const size_t before_dim = x;
        x = past_attributes(past_dimension(x));
        if (x == npos || kind(x) != TK::Identifier)
            return false;
        const size_t ports = past_dimensions(next_code(x + 1));
        if (ports == npos || kind(ports) != TK::OpenParenthesis)
            return false;
        set_bracket(ports, BracketKind::InstancePorts);
        if (params != npos && past_dimension(before_dim) == before_dim)
            set_bracket(params, BracketKind::InstanceParams);
        // `, u2 (...)` -- a later instance of the same item.
        for (size_t open = ports; past_group(open) != open;) {
            const size_t comma = next_code(past_group(open) + 1);
            if (comma == npos || kind(comma) != TK::Comma)
                break;
            const size_t name = past_attributes(next_code(comma + 1));
            if (name == npos || kind(name) != TK::Identifier)
                break;
            open = past_dimensions(next_code(name + 1));
            if (open == npos || kind(open) != TK::OpenParenthesis || t_[open].immutable.syntax.paren_depth != 0)
                break;
            set_bracket(open, BracketKind::InstancePorts);
        }
        return true;
    }
    // `and g1 (y, a, b), g2 (...)`, `and #1 g (...)`, `bufif0 (strong0,
    // weak1) #(1:2:3) b1 (...)` -- a named gate at `h`: `[(strength)]
    // [#delay] name {dim} (`.  Its `(`s are GateTerminals.  In a property
    // `not s1(a)` instantiates a sequence.
    bool gate(size_t h) {
        if (!is_gate_keyword(kind(h)) || t_[h].immutable.syntax.in_property_expr)
            return false;
        size_t x = next_code(h + 1);
        if (x != npos && kind(x) == TK::OpenParenthesis)
            x = next_code(past_group(x) + 1);
        if (x != npos && kind(x) == TK::Hash) {
            const size_t d = next_code(x + 1);
            x = d == npos ? npos : next_code(past_group(d) + 1);
        }
        if (x == npos || kind(x) != TK::Identifier)
            return false;
        size_t open = past_dimensions(next_code(x + 1));
        if (open == npos || kind(open) != TK::OpenParenthesis)
            return false;
        set_bracket(open, BracketKind::GateTerminals);
        while (past_group(open) != open) {
            const size_t comma = next_code(past_group(open) + 1);
            if (comma == npos || kind(comma) != TK::Comma)
                break;
            const size_t name = next_code(comma + 1);
            if (name == npos || kind(name) != TK::Identifier)
                break;
            open = past_dimensions(next_code(name + 1));
            if (open == npos || kind(open) != TK::OpenParenthesis)
                break;
            set_bracket(open, BracketKind::GateTerminals);
        }
        return true;
    }

    // `logic m [4];`, `input logic [7:0] d [2]`, `my_t m [4] = '{...};`,
    // `int a[], b[$];` -- the `[` at `open` starts a declarator's unpacked
    // dimension: it follows the declared name and, past the declarator's
    // dimensions, a `;`, a `,`, an assignment or a port list's `)` comes;
    // and the list element it is in -- back to the `;` or `,` at its depth,
    // the `(`/`{` around it, a colon, a control header or timing control,
    // a block keyword, an `else`, but not before its item -- declares.
    bool trailing_dimension(size_t open) const {
        if (open == 0 || !is_identifier_like(t_[open - 1]))
            return false;
        const SyntaxFacts& sx = t_[open].immutable.syntax;
        // `a ##1 d [=3];` -- an SVA repetition, not a declarator's dimension.
        if (sx.in_covergroup || sx.bracket == BracketKind::Repetition)
            return false;
        const size_t close = match(open);
        if (close == npos)
            return false;
        // `logic b [2][3];` -- the declarator's later dimensions come first.
        size_t after = next_code(close + 1);
        while (after != npos && kind(after) == TK::OpenBracket && match(after) != npos)
            after = next_code(match(after) + 1);
        if (after == npos)
            return false;
        const TK ak = kind(after);
        // The last ANSI port or function argument is followed by the list's `)`.
        const bool ends_port_list =
            ak == TK::CloseParenthesis && match(after) != npos &&
            (bracket(after) == BracketKind::PortList ||
             (bracket(after) == BracketKind::SubroutineFormals &&
              t_[match(after)].immutable.topology.after_subroutine_keyword));
        if (!(ak == TK::Semicolon || ak == TK::Comma || is_assignment_op(ak) || ends_port_list))
            return false;
        const size_t elem = element_start(open, true);
        if (elem == npos || elem >= open)
            return false;
        // A declarator's dimensions come before its initializer: `assign y =
        // arr[3:0];` is an expression however it began.
        for (size_t i = elem; i < open; ++i)
            if (is_assignment_op(kind(i)))
                return false;
        // `` `MACRO m[0] = 1; `` -- more often a statement macro before an
        // assignment than a macro-named type.
        if (kind(elem) == TK::MacroUsage && is_assignment_op(ak))
            return false;
        if (declares(open, elem, open))
            return true;
        // A later declarator of a multi-name declaration is only a name
        // (`int da[], q[$];`); it declares when the declaration it
        // continues does.
        const size_t first = element_start(open, false);
        if (elem != open - 1 || first == npos || first >= elem)
            return false;
        size_t first_end = first;
        while (first_end < elem &&
               !(kind(first_end) == TK::Comma && t_[first_end].immutable.syntax.paren_depth == sx.paren_depth &&
                 t_[first_end].immutable.syntax.brace_depth == sx.brace_depth))
            ++first_end;
        return declares(open, first, first_end);
    }
    // Where the list element holding the `[` at `open` starts (with
    // `stop_at_comma` false, the whole declaration: `int a[], b[$];`).  A
    // declaration never nests in an expression's braces or parentheses, so
    // `{mem[g], ...}` and `` `CHECK(m[k], 0) `` index.  Nor does a declarator
    // follow a control header or timing control (`foreach (m[i]) m[i] = 0;`,
    // `@(posedge clk) m[0] <= x;`), a colon at its depth (a case item, a
    // label, a pattern key `'{hi: a[3:0]}`), a block's opener or closer, an
    // `else`, a block name, or a macro that ends its item.  A `#(...)` after
    // a type name overrides its parameters (`mailbox #(int) mb [2];`).
    size_t element_start(size_t open, bool stop_at_comma) const {
        const SyntaxFacts& at = t_[open].immutable.syntax;
        const size_t item = at.item_first;
        size_t begin = npos;
        for (size_t i = prev_code(open); i != npos && (item == npos || i >= item); i = prev_code(i)) {
            const SyntaxFacts& s = t_[i].immutable.syntax;
            const TK k = kind(i);
            const bool here = s.paren_depth == at.paren_depth && s.brace_depth == at.brace_depth;
            if (s.paren_depth < at.paren_depth || s.brace_depth < at.brace_depth)
                break;
            if (here && (k == TK::Semicolon || (stop_at_comma && k == TK::Comma)))
                break;
            if (here && s.bracket_depth == at.bracket_depth && k == TK::Colon)
                break;
            if ((closes_header(i) && !closes_parameter_override(i)) || ends_item(i))
                break;
            // `struct { ... } s [2];` is one element: a `}` ends none.
            if ((has_trait(k, ClosesBlock) && k != TK::CloseBrace) || has_trait(k, OuterClose) ||
                k == TK::BeginKeyword || k == TK::ForkKeyword || k == TK::GenerateKeyword || k == TK::ElseKeyword)
                break;
            const size_t before = prev_code(i);
            if (before != npos && role(before) == TokenRole::BlockNameColon)
                break;
            begin = i;
        }
        // `(* ram_style = "block" *) reg [7:0] mem [256];` -- the
        // declaration starts after its attribute.
        while (begin != npos && begin < open && t_[begin].lex.in_attribute_instance)
            begin = next_code_before(begin + 1, open);
        return begin;
    }
    bool closes_parameter_override(size_t close) const {
        const size_t po = match(close);
        const size_t hash = po == npos ? npos : prev_code(po);
        const size_t type = hash == npos || kind(hash) != TK::Hash ? npos : prev_code(hash);
        return type != npos && kind(type) == TK::Identifier;
    }
    // Does the element from `first` up to `last` declare?  A declaring
    // keyword leads it, an interface modport names its type, or two names
    // stand in it at the `[`'s depth with no member select and no operator
    // between (a user-defined type and the declarator).
    bool declares(size_t open, size_t first, size_t last) const {
        const TK k = kind(first);
        if (has_trait(k, DeclarationLeading) || is_port_direction(k) || has_trait(k, NetType) ||
            k == TK::ParameterKeyword || k == TK::LocalParamKeyword || k == TK::TypedefKeyword ||
            k == TK::VarKeyword || k == TK::LocalKeyword ||
            k == TK::ProtectedKeyword || k == TK::StructKeyword || k == TK::UnionKeyword || k == TK::EnumKeyword)
            return true;
        // `my_if.mp ifa [2];`
        if (modport_typed_declarator(first, last))
            return true;
        const SyntaxFacts& at = t_[open].immutable.syntax;
        int names = 0;
        for (size_t i = first; i < last; ++i) {
            if (!code(t_[i]))
                continue;
            if (kind(i) == TK::Dot)
                return false;
            const SyntaxFacts& s = t_[i].immutable.syntax;
            const bool own_depth = s.paren_depth == at.paren_depth && s.bracket_depth == at.bracket_depth &&
                                   s.brace_depth == at.brace_depth;
            if (own_depth && is_expression_operator(kind(i)))
                return false;
            // `pkg::arr[i]` names one thing, and so does `w[i][j]`.
            const size_t before = prev_code(i);
            if (own_depth && is_identifier_like(t_[i]) &&
                !(before != npos && before >= first && kind(before) == TK::DoubleColon))
                ++names;
        }
        return names >= 2;
    }
    // `my_if.mp name`: exactly a name, a `.`, a name and the declarator,
    // from `first` up to (not including) `last`.
    bool modport_typed_declarator(size_t first, size_t last) const {
        size_t at = first;
        for (const TK want : {TK::Identifier, TK::Dot, TK::Identifier, TK::Identifier}) {
            if (at == npos || at >= last || kind(at) != want)
                return false;
            at = next_code(at + 1);
        }
        return at != npos && at >= last;
    }

    // ---- writing ----------------------------------------------------------

    Place inner() const {
        const Frame& f = frames_.back();
        if (f.scope == Scope::Top)
            return {0, npos};
        return {f.items_level, f.header};
    }
    void open(size_t i, Place p) {
        first_ = i;
        level_ = p.level;
        parent_ = p.parent;
        marked_to_ = i;
        at_ = p;
        base_ = frames_.size();
        ends_with_item_ = npos;
        closed_ = false;
    }
    // Write the item's facts on its tokens up to `last`, as part `kind`.
    void mark_through(size_t last, ItemKind kind) {
        for (; marked_to_ <= last && marked_to_ < size(); ++marked_to_) {
            SyntaxFacts& s = t_[marked_to_].immutable.syntax;
            s.item_first = first_;
            s.item_parent = parent_;
            s.item_level = level_;
            s.item_kind = kind;
            s.starts_item = marked_to_ == first_;
            if (this->kind(marked_to_) == TK::ImportKeyword && header_line(marked_to_))
                s.role = TokenRole::HeaderImport;
            mark_block_level(marked_to_);
            if (!is_comment(t_[marked_to_]))
                last_noncomment_ = marked_to_;
        }
    }
    // The keyword of a header without a body: `extern module m (input a);`.
    bool extern_header(size_t k) const {
        const size_t before = has_trait(kind(k), ModuleLikeHeader) ? prev_code(k) : npos;
        return before != npos && kind(before) == TK::ExternKeyword;
    }
    // A module header's own `import`, `#` or port list `(`; one inside a list
    // of the header (`input foo#(8) x`) is a line of that list.
    bool header_line(size_t i) const {
        const size_t header = t_[i].immutable.topology.header_keyword;
        return header != npos &&
               t_[i].immutable.syntax.enclosing_open == t_[header].immutable.syntax.enclosing_open &&
               (kind(i) == TK::ImportKeyword || kind(i) == TK::Hash || bracket(i) == BracketKind::PortList);
    }
    // block_level and in_outer_unit of token `i` of the item being written.
    // Here, and nowhere else, a token opens or closes a block: a keyword or a
    // block macro at an item's edge, one inside it (a struct's `{`, a macro's
    // argument: `` `W(begin) ``), and those a format-off region leaves
    // unmatched.  What an item leaves open is a block for the items after it.
    void mark_block_level(size_t i) {
        SyntaxFacts& s = t_[i].immutable.syntax;
        const TK k = kind(i);
        if (closer(i))
            close_block(k, k == TK::MacroUsage ? invocation_end(i) + 1 : past_block_name(i) + 1);
        s.block_level = at_.level;
        s.in_outer_unit = frames_.back().in_unit;
        // At the header's keyword, whatever level its block is at, but for an
        // `import`, a clause one level in.
        if (header_line(i)) {
            const SyntaxFacts& header = t_[t_[i].immutable.topology.header_keyword].immutable.syntax;
            s.block_level = static_cast<uint16_t>(header.block_level + (s.role == TokenRole::HeaderImport ? 1 : 0));
            s.in_outer_unit = header.in_outer_unit;
        }
        if (opens_block(i)) {
            open_block(opener_kind(i), i);
            if (ends_with_item(i) && ends_with_item_ >= frames_.size())
                ends_with_item_ = frames_.size() - 1;
        }
        for (const BlockEdge& edge : t_[i].immutable.region_edges) {
            if (edge.closes)
                close_block(edge.keyword, npos);
            else
                open_block(edge.keyword, npos);
        }
    }
    // The block of `opener`, written at `i` (npos: verbatim text hides it).
    // This decides its place.
    void open_block(TK opener, size_t i) {
        go_on();
        Follow follow = Follow::None;
        if (i != npos && in_argument(i) && left_open(i))
            at_ = argument_place(opener, i, follow);
        push(is_case_keyword(opener) ? Scope::Case : Scope::Block, opener, follow);
        at_ = inner();
    }
    // Does `i` stand in a macro's argument, outside any other bracket?
    bool in_argument(size_t i) const {
        const size_t open = t_[i].immutable.syntax.enclosing_open;
        if (open == npos || open < first_)
            return false;
        const size_t before = prev_code(open);
        return before != npos && kind(before) == TK::MacroUsage;
    }
    // Does the block that `i` opens in a macro's argument stay open after it?
    bool left_open(size_t i) {
        if (i > argument_read_) {
            left_open_.clear();
            argument_read_ = std::max(i, match(t_[i].immutable.syntax.enclosing_open));
            if (argument_read_ == npos)
                argument_read_ = size();
            OpenBlocks open;
            for (size_t x = i; x < argument_read_; ++x) {
                if (!code(t_[x]))
                    continue;
                if (closer(x)) {
                    if (const size_t m = closed_block(open, kind(x)); m != npos) {
                        open.cut(m);
                        left_open_.resize(m);
                    }
                } else if (opens_block(x)) {
                    open.push(opener_kind(x), left_open_.size());
                    left_open_.push_back(x);
                }
            }
        }
        return std::binary_search(left_open_.begin(), left_open_.end(), i);
    }
    // Where the block that `i` leaves open for the code after its macro lies:
    // where it would without the macro, one level in for each brace-less
    // header in the argument before it.  A `begin` stands on its header's
    // line, and `else if` is one header, also when the macro starts between
    // the two (`` if (c) `W(begin) ``, `` else `W(if (c) begin) ``).
    // `follow`: what may continue the block's own header.
    Place argument_place(TK opener, size_t i, Follow& follow) const {
        const bool joins = opener == TK::BeginKeyword || opener == TK::ForkKeyword;
        const size_t open = t_[i].immutable.syntax.enclosing_open;
        size_t headers = 0;
        size_t lead = i;  // the first token that a level hangs on
        size_t x = prev_code(i);
        for (; x != npos && x > open; x = prev_code(x)) {
            const TK k = kind(x);
            if (k == TK::Semicolon || k == TK::Comma || closer(x) || opens_block(x))
                break;
            if (k == TK::CloseParenthesis && match(x) != npos && match(x) < x) {
                x = match(x);
            } else if (is_else(x) || role(x) == TokenRole::Process || starts_controlled_statement(x)) {
                if (headers == 0 && joins)
                    follow = k == TK::IfKeyword ? Follow::Else : k == TK::DoKeyword ? Follow::While : Follow::None;
                if (!(is_else(x) && kind(lead) == TK::IfKeyword && prev_code(lead) == x))
                    ++headers;
                lead = x;
            }
        }
        const size_t before = prev_code(first_);
        const Frame& below = frames_.back();
        const bool same_line = below.scope == Scope::Body && frames_.size() == base_ && prev_code(open) == first_ &&
                               prev_code(lead) == x &&
                               (lead == i ? joins : kind(lead) == TK::IfKeyword && before != npos && is_else(before));
        const Place at = same_line ? Place{below.level, below.parent} : at_;
        const size_t in = joins && headers > 0 ? headers - 1 : headers;
        return {static_cast<uint16_t>(std::min<size_t>(at.level + in, UINT16_MAX)), at.parent};
    }
    // `after`: the token after the closer, npos when verbatim text hides it.
    void close_block(TK closer, size_t after) {
        go_on();
        const size_t m = closed_block(open_frames_, closer);
        if (m == npos) {
            unanswered_.push_back({closer, blocks_opened_});
            return;
        }
        at_ = closer_place(m, closer);
        closed_follow_ = frames_[m].follow;
        cut_frames(m);
        if (m >= base_)
            return;
        base_ = m;
        closed_ = true;
        after_closed_ = after;
        item_ended();
    }
    // Where the closer `c` of the block at `m` stands: at its header's level.
    // `` if (c) `MY_BEGIN `` / ... / `end`: an `end` or a `join` stands in the
    // statement's column, as after a `begin` or a `fork`, which would share
    // the header's line; any other closer in the macro's.
    Place closer_place(size_t m, TK c) const {
        const bool in_statement = frames_[m].opener == TK::MacroUsage && frames_[m - 1].scope == Scope::Body &&
                                  (closes(c, TK::BeginKeyword) || closes(c, TK::ForkKeyword));
        const Frame& f = frames_[in_statement ? m - 1 : m];
        return {f.level, f.parent};
    }
    // The item goes on past the block it closed (`` `W(end else begin) ``):
    // that ended the constructs complete() says, and an `else` stands where
    // the one it continues does.  In a format-off region no token says whether
    // one follows, so a construct that may take one is taken to.
    void go_on() {
        if (!closed_)
            return;
        if (after_closed_ != npos) {
            complete(after_closed_);
            at_ = pending_ != Follow::None ? pending_place_ : inner();
            pending_ = Follow::None;
        } else {
            if (closed_follow_ != Follow::Else)
                while (frames_.back().scope == Scope::Body && frames_.back().follow != Follow::Else)
                    frames_.pop_back();
            at_ = inner();
        }
        closed_ = false;
        base_ = frames_.size();
    }
    // The item leaves blocks open for the items after it: say so on its first
    // token.  The first of them is its header's own, which `follow` continues.
    bool leaves_open(Follow follow = Follow::None) {
        if (ends_with_item_ < frames_.size())
            cut_frames(ends_with_item_);
        if (frames_.size() <= base_)
            return false;
        if (follow != Follow::None)
            frames_[base_].follow = follow;
        t_[first_].immutable.syntax.item_body = ItemBody::Block;
        return true;
    }
    // An item of one token: a directive line, an own-line comment.
    void single(size_t i, ItemKind kind) {
        open(i, inner());
        mark_through(i, kind);
    }
    // The item ends at `last`, a part `kind`.  Returns where the next one
    // can start.
    size_t finish(size_t last, ItemKind kind) {
        mark_through(last, kind);
        if (!leaves_open()) {
            item_ended();
            complete(marked_to_);
        }
        return marked_to_;
    }

    // ---- the stack -----------------------------------------------------------

    void cut_frames(size_t size) {
        frames_.resize(size);
        open_frames_.cut(size);
        if (ends_with_item_ >= size)
            ends_with_item_ = npos;
    }
    // An item ended before `pos`.  A brace-less body it was the whole of is
    // done, and with it the construct that owns the body, which is an item
    // of the frame below -- unless an `else` or a do-while's `while`
    // continues that construct, or the one whose block the item closed.
    void complete(size_t pos) {
        size_t ahead = npos;
        bool looked = false;
        if (closed_ && continues(closed_follow_, at_, pos, ahead, looked))
            return;
        while (frames_.back().scope == Scope::Body) {
            const Frame f = frames_.back();
            frames_.pop_back();
            if (continues(f.follow, {f.level, f.parent}, pos, ahead, looked))
                return;
        }
    }
    bool continues(Follow follow, Place place, size_t pos, size_t& ahead, bool& looked) {
        if (follow == Follow::None)
            return false;
        if (!looked) {
            ahead = peek(pos);
            looked = true;
        }
        if (!code_at(ahead))
            return false;
        if (follow == Follow::Else ? !is_else(ahead) : kind(ahead) != TK::WhileKeyword)
            return false;
        pending_ = follow;
        pending_place_ = place;
        return true;
    }
    // Does the block `opener` opens hold statements, where its items assign?  A
    // generate block's do not.  A block macro may stand for any of them.
    static bool holds_statements(TK opener) {
        return opener == TK::BeginKeyword || opener == TK::ForkKeyword ||
               opener == TK::FunctionKeyword || opener == TK::TaskKeyword ||
               opener == TK::MacroUsage;
    }
    // Open a frame at the item being written.
    void push(Scope scope, TK opener, Follow follow = Follow::None) {
        const uint16_t items = at_.level == UINT16_MAX ? at_.level : static_cast<uint16_t>(at_.level + 1);
        // case_frame()'s answer, kept per frame: a brace-less body and a block
        // macro's block see through to the frame below.
        const Frame& below = frames_.back();
        const bool macros = scope == Scope::Block && opener == TK::MacroUsage;
        const size_t case_at = scope == Scope::Body || macros ? below.case_at
                               : scope == Scope::Case         ? frames_.size()
                                                              : npos;
        const bool case_items = scope == Scope::Case || (macros && below.case_items);
        const bool in_unit = below.in_unit || opens_unit(opener);
        // What follows a brace-less body stands where its header does.
        const bool statements = scope == Scope::Body ? below.statements : holds_statements(opener);
        if (scope != Scope::Body) {
            open_frames_.push(opener, frames_.size());
            ++blocks_opened_;
        }
        frames_.push_back(Frame{scope, follow, opener, first_, at_.parent, at_.level, items, false,
                                case_at, case_items, in_unit, statements, blocks_opened_});
    }
    // The next item is the one the header being written owns.
    void push_body(Follow follow) {
        push(Scope::Body, TK::Unknown, follow);
        t_[first_].immutable.syntax.item_body = ItemBody::BraceLess;
    }

    // ---- items -------------------------------------------------------------

    // At an item boundary.
    size_t step(size_t i) {
        const Tok& t = t_[i];
        if (is_comment(t)) {
            // A trailing comment belongs to the item it trails; an own-line
            // one between items is a CommentLine item (attached to the next
            // item -- a relation not stored).
            if (is_trailing_comment(t) && last_noncomment_ != npos) {
                SyntaxFacts& s = t_[i].immutable.syntax;
                const SyntaxFacts& p = t_[last_noncomment_].immutable.syntax;
                s.item_first = p.item_first;
                s.item_parent = p.item_parent;
                s.item_level = p.item_level;
                s.item_kind = p.item_kind;
                s.starts_item = false;
                mark_block_level(i);
            } else {
                single(i, ItemKind::CommentLine);
            }
            return i + 1;
        }
        if (t.lex.is_directive) {
            single(i, ItemKind::DirectiveLine);
            return i + 1;
        }
        if (!code(t))
            return region(i);
        return item(i);
    }

    // Verbatim text between items (a format-off region): an item of its own.
    size_t region(size_t i) {
        open(i, inner());
        return finish(i, ItemKind::Unknown);
    }
    // Verbatim text at `x` whose block keywords all open a block: a
    // format-off region that leaves them open for the code after it.
    bool region_opens_blocks(size_t x) const {
        const auto& edges = t_[x].immutable.region_edges;
        return !edges.empty() && std::ranges::none_of(edges, &BlockEdge::closes);
    }
    // A code token at an item boundary.
    size_t item(size_t i) {
        Place place = inner();
        const Follow pending = pending_;
        pending_ = Follow::None;
        if (pending != Follow::None)
            place = pending_place_;
        if (closer(i))
            return footer(i);
        open(i, place);
        if (pending == Follow::While) {
            set_role(i, TokenRole::DoWhileWhile);
            return statement(i);
        }
        if (pending == Follow::None && frames_.back().case_items && !starts_unlabelled_statement(i))
            return case_item(i);
        const size_t k = prefixes(i);
        if (k == npos)
            return size();
        return main_part(k);
    }

    // Where a case item's label belongs, a keyword no label can start with:
    // a block's, a process's, `else`, `if`, a loop, a (`unique`) `case`, or a
    // block macro (it may hold case items).  The statement it starts is read
    // as one, so the blocks in it still pair with their closers.
    bool starts_unlabelled_statement(size_t i) const {
        size_t k = i;
        while (k != npos && (kind(k) == TK::UniqueKeyword || kind(k) == TK::Unique0Keyword ||
                             kind(k) == TK::PriorityKeyword))
            k = next_code(k + 1);
        return k != npos && (stops_item(k) || starts_controlled_statement(k));
    }
    // `(* attr *)` and `l1:` before an item: its prefix parts.  Returns the
    // first token after them (npos at the end).
    size_t prefixes(size_t i) {
        size_t k = i;
        for (;;) {
            size_t last = npos;
            ItemKind kind = ItemKind::None;
            if (t_[k].lex.in_attribute_instance) {
                last = k;
                for (size_t x = next_code(k + 1); x != npos && t_[x].lex.in_attribute_instance; x = next_code(x + 1))
                    last = x;
                kind = ItemKind::Attribute;
            } else if (k == first_ && k != no_label_ && label_colon(k) != npos) {
                last = label_colon(k);
                set_role(last, TokenRole::LabelColon);
                kind = ItemKind::Label;
            } else {
                return k;
            }
            const size_t next = next_code(last + 1);
            // A comment after a prefix stays with it.
            mark_through(next == npos ? size() - 1 : next - 1, kind);
            if (next == npos)
                return npos;
            k = next;
        }
    }
    // `lbl:` -- a name and a colon where a statement or item starts: the
    // colon, or npos.  Not a block name's colon, and not one inside
    // parentheses or brackets.
    size_t label_colon(size_t i) const {
        if (kind(i) != TK::Identifier)
            return npos;
        const size_t colon = next_code(i + 1);
        if (colon == npos || kind(colon) != TK::Colon || role(colon) == TokenRole::BlockNameColon)
            return npos;
        const SyntaxFacts& s = t_[colon].immutable.syntax;
        return s.paren_depth == 0 && s.bracket_depth == 0 ? colon : npos;
    }
    // The item's main part, from `ms` (after its prefixes).
    size_t main_part(size_t ms) {
        size_t k = ms;
        size_t prev = npos;  // the code token before `k` in this part
        // A timing control leads the statement it controls: `#5 y = 1;`,
        // `@(posedge c) begin`.
        while (timing_control(k)) {
            if (kind(k) == TK::Hash)
                delay_[k] = 1;
            const size_t e = control_end(k);
            const size_t x = next_code(e + 1);
            if (x == npos)
                return finish(e, ItemKind::Unknown);
            if (kind(x) == TK::Semicolon)
                return finish(x, ItemKind::Statement);
            // `#5 lbl: x = 1;` -- the statement a timing control leads may
            // have a label of its own.
            const size_t colon = label_colon(x);
            if (colon != npos)
                set_role(colon, TokenRole::LabelColon);
            prev = e;
            k = x;
        }
        while (qualifier(k)) {
            const size_t x = next_code(k + 1);
            if (x == npos)
                return finish(k, ItemKind::Unknown);
            prev = k;
            k = x;
        }
        // `l1: end`, `#5 end`: what came before is an item of its own.
        if (k != first_ && (closer(k) || is_else(k))) {
            if (prev != npos)
                mark_through(prev, ItemKind::Unknown);
            complete(marked_to_);
            return marked_to_;
        }

        const TK kk = kind(k);
        const TokenRole r = role(k);
        if (block_opener(k)) {
            if (kk == TK::MacroUsage)
                decide_here(k);
            const size_t e = block_opener_end(k);
            mark_through(e, ItemKind::BlockHeader);
            leaves_open();
            if (kk == TK::OpenBrace)
                no_label_ = next_code(e + 1);
            return e + 1;
        }
        if (r == TokenRole::Process) {
            size_t h = k;
            const size_t x = next_code(k + 1);
            if (x != npos && has_trait(kind(x), TimingControl)) {
                if (kind(x) == TK::Hash)
                    delay_[x] = 1;
                h = control_end(x);
            }
            const size_t next = header(h, Follow::None, ItemKind::Statement);
            // The one statement of a process: a module's item follows it.
            if (frames_.back().scope == Scope::Body)
                frames_.back().statements = false;
            return next;
        }
        if (is_case_keyword(kk) && r == TokenRole::ScopeOpen) {
            size_t h = k;
            const size_t open = kk == TK::RandCaseKeyword ? npos : next_code(k + 1);
            if (open != npos && kind(open) == TK::OpenParenthesis)
                h = past_group(open);
            const size_t x = next_code(h + 1);
            if (x != npos && (kind(x) == TK::InsideKeyword || kind(x) == TK::MatchesKeyword))
                h = x;
            mark_through(h, ItemKind::BlockHeader);
            leaves_open();
            entered_[k] = 1;
            return h + 1;
        }
        if (kk == TK::IfKeyword && r != TokenRole::PropertyOperator)
            return header(paren_header_end(k), Follow::Else, ItemKind::BlockHeader);
        if ((kk == TK::ForKeyword || kk == TK::ForeachKeyword || kk == TK::WhileKeyword ||
             kk == TK::RepeatKeyword) &&
            r != TokenRole::PropertyOperator && r != TokenRole::IntraAssignRepeat)
            return header(paren_header_end(k), Follow::None, ItemKind::BlockHeader);
        if (kk == TK::ForeverKeyword)
            return header(k, Follow::None, ItemKind::BlockHeader);
        if (kk == TK::DoKeyword)
            return header(k, Follow::While, ItemKind::BlockHeader);
        if (kk == TK::ElseKeyword && r != TokenRole::PropertyOperator) {
            // `else if (c)` is one header, and another `else` may follow it.
            // A comment between them makes the `if` the else's body, as
            // clang-format nests it: `else` / `// c` / `if (c)`.
            const size_t x = next_code(k + 1);
            bool commented = false;
            for (size_t c = k + 1; x != npos && c < x && !commented; ++c)
                commented = is_comment(t_[c]);
            if (x != npos && !commented && kind(x) == TK::IfKeyword && role(x) != TokenRole::PropertyOperator)
                return header(paren_header_end(x), Follow::Else, ItemKind::BlockHeader);
            return header(k, Follow::None, ItemKind::BlockHeader);
        }
        if (r == TokenRole::DesignUnitOpen || (r == TokenRole::ScopeOpen && kk != TK::OpenBrace))
            return block_keyword(k);
        if (has_trait(kk, Assertion))
            return assertion(k);
        // `extern module m import p::*; (input a);`: a header without a body.
        if (extern_header(k))
            return finish(header_semicolon(k), ItemKind::Declaration);
        return statement(k);
    }

    // The `)` of the header `(` after `k`, or `k` when none follows.
    size_t paren_header_end(size_t k) const {
        const size_t open = next_code(k + 1);
        if (open == npos || kind(open) != TK::OpenParenthesis)
            return k;
        return past_group(open);
    }

    // A header that owns the next item, ending at `h`: a control's `)`, a
    // process (with its timing control), `do`, `else`, a case item's colon.
    // A block opener right after it joins it (`if (c) begin`, `always_ff
    // @(posedge clk) begin`, `A: begin`) and its block is one level deeper;
    // else the body is the next item, one level deeper.  A block macro is no
    // keyword of the language: it is the body, a statement that opens a
    // block (`` always_comb `MY_BEGIN ... `MY_END ``), as the formatter laid
    // it out before items.
    size_t header(size_t h, Follow follow, ItemKind kind) {
        const size_t x = peek(h + 1);
        // `always_comb` / format-off `begin` / format-on: a format-off region
        // that leaves blocks open joins its header as their opener would.
        if (x != npos && !code_at(x) && region_opens_blocks(x)) {
            mark_through(x, kind == ItemKind::Statement ? ItemKind::BlockHeader : kind);
            leaves_open(follow);
            return x + 1;
        }
        if (code_at(x) && block_opener(x) && t_[x].lex.kind != TK::MacroUsage) {
            const size_t e = block_opener_end(x);
            mark_through(e, kind == ItemKind::Statement ? ItemKind::BlockHeader : kind);
            leaves_open(follow);
            if (t_[x].lex.kind == TK::OpenBrace)
                no_label_ = next_code(e + 1);
            return e + 1;
        }
        mark_through(h, kind);
        push_body(follow);
        return h + 1;
    }

    // A block keyword's header: a design unit, a class, a subroutine, a
    // covergroup, a property, a clocking block, `generate`, `specify`, ...
    size_t block_keyword(size_t k) {
        const TK kk = kind(k);
        size_t h = k;
        if (kk == TK::GenerateKeyword || kk == TK::SpecifyKeyword || kk == TK::TableKeyword) {
            h = k;
        } else if (kk == TK::RandSequenceKeyword) {
            const size_t open = next_code(k + 1);
            if (open != npos && kind(open) == TK::OpenParenthesis)
                h = past_group(open);
        } else {
            h = header_semicolon(k);
        }
        mark_through(h, ItemKind::BlockHeader);
        leaves_open();
        return h + 1;
    }
    // The `;` ending the header that starts at `k`: brackets crossed whole,
    // a module header's own `import p::*;` crossed too.  Short of one, the
    // last code token before what stops an item.
    size_t header_semicolon(size_t k) const {
        const bool module_like = has_trait(kind(k), ModuleLikeHeader);
        bool import = false;
        size_t last = k;
        for (size_t x = next_code(k + 1); x != npos; x = next_code(x + 1)) {
            if (stops_item(x))
                return last;
            const TK xk = kind(x);
            if (xk == TK::ImportKeyword)
                import = true;
            if (xk == TK::Semicolon) {
                const size_t after = next_code(x + 1);
                const bool header_import = module_like && import && after != npos &&
                                           (kind(after) == TK::ImportKeyword || kind(after) == TK::Hash ||
                                            kind(after) == TK::OpenParenthesis);
                if (!header_import)
                    return x;
                import = false;
            }
            x = past_group(x);
            last = x;
        }
        return last;
    }

    // An assertion: `assert (c)`, `assert property (p)`, `assert final (c)`,
    // `cover #0 (c)`, `expect (p)`.  Its action block is a body, like an
    // `if`'s, and an `else` may follow.
    size_t assertion(size_t k) {
        size_t x = next_code(k + 1);
        while (x != npos && (kind(x) == TK::PropertyKeyword || kind(x) == TK::SequenceKeyword ||
                             kind(x) == TK::FinalKeyword))
            x = next_code(x + 1);
        if (x != npos && kind(x) == TK::Hash) {
            x = next_code(x + 1);
            if (x != npos)
                x = next_code(x + 1);
        }
        if (x == npos || kind(x) != TK::OpenParenthesis || past_group(x) == x)
            return statement(k);
        const size_t h = past_group(x);
        const size_t y = next_code(h + 1);
        if (y != npos && kind(y) == TK::Semicolon) {
            const size_t z = peek(y + 1);
            if (!code_at(z) || !is_else(z))
                return finish(y, ItemKind::Statement);
            // `assert (c); else $error;` -- a null pass statement.
            mark_through(y, ItemKind::BlockHeader);
            pending_ = Follow::Else;
            pending_place_ = {level_, parent_};
            return y + 1;
        }
        if (y != npos && is_else(y)) {
            mark_through(h, ItemKind::BlockHeader);
            pending_ = Follow::Else;
            pending_place_ = {level_, parent_};
            return h + 1;
        }
        no_label_ = next_code(h + 1);
        const size_t next = header(h, Follow::Else, ItemKind::BlockHeader);
        // The action is no brace-less body (`assert (c) x = 1;`): it stands
        // at the assertion's own level, as the formatter laid it out before
        // items -- on the assertion's line, not indented under it.  Its
        // `else` and the else's body are an `if`'s.
        if (frames_.back().scope == Scope::Body) {
            frames_.back().items_level = level_;
            t_[first_].immutable.syntax.item_body = ItemBody::Action;
        }
        return next;
    }

    // A case item: its labels through its colon, the CaseItemColon, a
    // header whose body is the next item.  The labels are expressions, so
    // the colon is the first `:` among them that no `?` owns (`c ? 1 : 2:`).
    // `default` may have none (`default ;`, `default x = 0;`).  Any other
    // item with no colon before a `;` or a block keyword is Unknown.
    size_t case_item(size_t i) {
        const bool is_default = kind(i) == TK::DefaultKeyword;
        int questions = 0;
        size_t last = npos;
        for (size_t x = i; x != npos; x = next_code(x + 1)) {
            if (x > i && stops_item(x))
                break;
            const TK k = kind(x);
            if (is_question(x)) {
                ++questions;
            } else if (k == TK::Colon && role(x) != TokenRole::BlockNameColon) {
                if (questions == 0) {
                    set_role(x, TokenRole::CaseItemColon);
                    case_frame()->fresh = true;
                    return header(x, Follow::None, ItemKind::CaseItem);
                }
                --questions;
            } else if (k == TK::Semicolon) {
                return is_default ? header(i, Follow::None, ItemKind::CaseItem) : finish(x, ItemKind::Unknown);
            }
            if (k == TK::MacroUsage) {
                // `` `INCLUDE_ITEMS(f) `` / `default:` -- a macro where labels
                // would stand can be an item of its own.
                const size_t e = invocation_end(x);
                if (decide(x, true, false) == MacroEnd::Ends)
                    return finish(e, classify(i, e));
                x = e;
            } else {
                x = past_group(x);
            }
            last = x;
        }
        if (is_default)
            return header(i, Follow::None, ItemKind::CaseItem);
        return finish(last, ItemKind::Unknown);
    }

    // The cases the walk crossed without entering: inside a group (an
    // assertion's property, `assert property (case (s) 1: a; endcase);`) or
    // a macro's arguments.  Their items are no items of the file, but their
    // labels end in a CaseItemColon all the same: each item's labels run to
    // the first `:` no `?` owns, its body to a `;`, to a macro statement's
    // end, to a nested case's `endcase` or to the `end` of its `begin`; a
    // `;` inside a block ends no item.  One forward walk per outermost
    // case, nested ones on a stack; a case left open ends with the group
    // around it.
    struct LooseCase {
        bool labels;  // looking for the item's colon
        int questions;
        int blocks;   // `begin`/`fork` open in the item's body
    };
    void loose_cases() {
        std::vector<LooseCase> cases;
        for (size_t i = 0; i < size(); ++i) {
            if (!code(t_[i]) || !is_case_keyword(kind(i)) || entered_[i])
                continue;
            cases.clear();
            for (size_t x = next_code(enter_loose(i, cases) + 1); x != npos; x = next_code(x + 1)) {
                const TK k = kind(x);
                if (k == TK::CloseParenthesis || k == TK::CloseBracket || k == TK::CloseBrace)
                    break;
                if (k == TK::EndCaseKeyword) {
                    cases.pop_back();
                    if (cases.empty())
                        break;
                    // The nested case was one statement of the enclosing
                    // case's item: it ends that item only when no block of
                    // the item is open around it.
                    if (cases.back().blocks == 0)
                        cases.back() = {true, 0, 0};
                    continue;
                }
                if (is_case_keyword(k)) {
                    x = enter_loose(x, cases);
                    continue;
                }
                LooseCase& c = cases.back();
                if (k == TK::BeginKeyword || role(x) == TokenRole::ForkBlock) {
                    ++c.blocks;
                } else if (k == TK::EndKeyword || k == TK::JoinKeyword || k == TK::JoinAnyKeyword ||
                           k == TK::JoinNoneKeyword) {
                    if (c.blocks > 0 && --c.blocks == 0)
                        c = {true, 0, 0};
                } else if (c.blocks > 0) {
                    x = k == TK::MacroUsage ? invocation_end(x) : past_group(x);
                } else if (k == TK::Semicolon) {
                    c = {true, 0, 0};
                } else if (c.labels && is_question(x)) {
                    ++c.questions;
                } else if (c.labels && k == TK::Colon && role(x) != TokenRole::BlockNameColon) {
                    if (c.questions == 0) {
                        set_role(x, TokenRole::CaseItemColon);
                        c.labels = false;
                    } else {
                        --c.questions;
                    }
                } else if (k == TK::MacroUsage) {
                    const bool ends = decide(x, true, !c.labels) == MacroEnd::Ends;
                    x = invocation_end(x);
                    if (!c.labels && ends)
                        c = {true, 0, 0};
                } else {
                    x = past_group(x);
                }
            }
        }
    }
    // Enter the loose case at `c`: the last token of its header.
    size_t enter_loose(size_t c, std::vector<LooseCase>& cases) {
        entered_[c] = 1;
        cases.push_back({true, 0, 0});
        size_t h = c;
        const size_t open = kind(c) == TK::RandCaseKeyword ? npos : next_code(c + 1);
        if (open != npos && kind(open) == TK::OpenParenthesis)
            h = past_group(open);
        const size_t x = next_code(h + 1);
        if (x != npos && (kind(x) == TK::InsideKeyword || kind(x) == TK::MatchesKeyword))
            h = x;
        return h;
    }

    // Any other item, its kind read from `k` (past its timing controls and
    // qualifiers): it runs to its `;` or to a macro that ends it.  A
    // statement block's `{` in it makes it a header (`constraint c {`,
    // `x.randomize() with {`); a block keyword or a closer ends it before
    // them, an Unknown item.
    size_t statement(size_t k) {
        size_t last = npos;
        for (size_t x = k; x < size();) {
            const Tok& t = t_[x];
            if (!code(t)) {
                if (x > k && !is_comment(t) && !t.lex.is_directive && !t.immutable.region_edges.empty())
                    return finish(last, ItemKind::Unknown);
                ++x;
                continue;
            }
            if (x > k && stops_item(x))
                return finish(last, ItemKind::Unknown);
            // `` x = 3 `SEMI `FOO(a, b) if (a) y = 1; `` -- after a macro
            // invocation that ends no item, a keyword that only starts a
            // statement starts the next item: what the macros stand for ended
            // this one.  The macro carries no MacroItemEnd, so its line goes
            // on.
            if (x > k && last != npos && invocation_of(last) != npos && starts_controlled_statement(x))
                return finish(last, classify(k, last));
            const TK xk = kind(x);
            if (xk == TK::Semicolon || table_macro_row(x))
                return finish(x, classify(k, x));
            if (xk == TK::MacroUsage) {
                const size_t e = invocation_end(x);
                if (decide_here(x) == MacroEnd::Ends)
                    return finish(e, classify(k, e));
                last = e;
                x = e + 1;
                continue;
            }
            if (xk == TK::OpenBrace && role(x) == TokenRole::ScopeOpen &&
                t.immutable.syntax.bracket != BracketKind::StructBody) {
                mark_through(x, ItemKind::BlockHeader);
                leaves_open();
                no_label_ = next_code(x + 1);
                return x + 1;
            }
            last = past_group(x);
            x = last + 1;
        }
        return finish(last, ItemKind::Unknown);
    }

    // `` `ROW(0, 1) `` on a line of its own in a UDP table: a macro that holds
    // its row's `;`, unless the next line carries the row on (`: 1;`).
    bool table_macro_row(size_t x) const {
        const std::string_view row = t_[x].lex.text;
        if (!t_[x].lex.is_table_row || row.front() != '`')
            return false;
        const size_t open = row.find('(');
        int depth = 0;
        for (size_t p = open; p < row.size(); ++p) {
            depth += row[p] == '(' ? 1 : row[p] == ')' ? -1 : 0;
            if (depth == 0 && p + 1 != row.size())
                return false; // `` `A(0) : 1 ``
        }
        const std::string_view name = row.substr(0, open);
        if (depth != 0 || name.find_first_of(" \t:") != std::string_view::npos)
            return false;
        const size_t next = next_code(x + 1);
        return next != npos && t_[next].lex.is_table_row && t_[next].lex.text.front() != ':';
    }

    // A keyword that can only start a statement and owns the one after it:
    // `if`, `case`, a loop, `do` -- not a property's or a production's
    // operator, nor an intra-assignment `repeat`.
    bool starts_controlled_statement(size_t x) const {
        const TK k = kind(x);
        const TokenRole r = role(x);
        if (r == TokenRole::PropertyOperator || r == TokenRole::IntraAssignRepeat)
            return false;
        return k == TK::IfKeyword || k == TK::ForKeyword || k == TK::ForeachKeyword || k == TK::WhileKeyword ||
               k == TK::RepeatKeyword || k == TK::ForeverKeyword || k == TK::DoKeyword || is_case_keyword(k);
    }

    // What an item ending at `last` is, from its first token past timing
    // controls and qualifiers.
    ItemKind classify(size_t k, size_t last) const {
        const TK kk = kind(k);
        if (kk == TK::MacroUsage) {
            const size_t e = invocation_end(k);
            const size_t after = e < last ? next_code(e + 1) : npos;
            return e == last || (after == last && kind(last) == TK::Semicolon) ? ItemKind::MacroItem
                                                                                : ItemKind::Statement;
        }
        if (role(k) == TokenRole::Prototype)
            return ItemKind::Declaration;
        // Inside a type.
        if (kk == TK::SignedKeyword || kk == TK::UnsignedKeyword || kk == TK::PackedKeyword)
            return ItemKind::Statement;
        if (has_trait(kk, TypeKeyword) || has_trait(kk, NetType) || has_trait(kk, DeclarationLeading)) {
            // `void'(f());`, `int'(x)`: a cast.
            const size_t x = next_code(k + 1);
            return x != npos && kind(x) == TK::Apostrophe ? ItemKind::Statement : ItemKind::Declaration;
        }
        switch (kk) {
        case TK::VarKeyword:
        case TK::ParameterKeyword:
        case TK::LocalParamKeyword:
        case TK::TypedefKeyword:
        case TK::GenVarKeyword:
        case TK::SpecParamKeyword:
        case TK::InputKeyword:
        case TK::OutputKeyword:
        case TK::InOutKeyword:
        case TK::RefKeyword:
        case TK::ImportKeyword:
        case TK::ExportKeyword:
        case TK::ModPortKeyword:
        case TK::StructKeyword:
        case TK::UnionKeyword:
        case TK::EnumKeyword:
        case TK::InterconnectKeyword:
        case TK::LetKeyword:
        case TK::NetTypeKeyword:
        case TK::ConstraintKeyword: return ItemKind::Declaration;
        case TK::AndKeyword:
        case TK::OrKeyword:
        case TK::NandKeyword:
        case TK::NorKeyword:
        case TK::XorKeyword:
        case TK::XnorKeyword:
        case TK::BufKeyword:
        case TK::NotKeyword:
        case TK::BufIf0Keyword:
        case TK::BufIf1Keyword:
        case TK::NotIf0Keyword:
        case TK::NotIf1Keyword:
        case TK::TranKeyword:
        case TK::TranIf0Keyword:
        case TK::TranIf1Keyword:
        case TK::RtranKeyword:
        case TK::RtranIf0Keyword:
        case TK::RtranIf1Keyword:
        case TK::PullUpKeyword:
        case TK::PullDownKeyword:
        case TK::CmosKeyword:
        case TK::RcmosKeyword:
        case TK::NmosKeyword:
        case TK::PmosKeyword:
        case TK::RnmosKeyword:
        case TK::RpmosKeyword:
        case TK::BindKeyword: return ItemKind::Instance;
        case TK::Identifier: return classify_named(k, last);
        default: return ItemKind::Statement;
        }
    }
    // `T x;`, `p::T [3:0] x;`, `my_if.mp x;` declare; `sub u (...);`, `sub
    // #(8) u (...);` instantiate; anything else after a name is a statement.
    ItemKind classify_named(size_t k, size_t last) const {
        auto next = [&](size_t x) {
            const size_t n = next_code(x + 1);
            return n != npos && n <= last ? n : npos;
        };
        size_t y = next(type_name_end(k, last + 1));
        while (y != npos && kind(y) == TK::OpenBracket)
            y = next(past_group(y));
        if (y == npos || kind(y) != TK::Identifier)
            return ItemKind::Statement;
        size_t z = next(y);
        while (z != npos && kind(z) == TK::OpenBracket)
            z = next(past_group(z));
        return z != npos && kind(z) == TK::OpenParenthesis ? ItemKind::Instance : ItemKind::Declaration;
    }

    // A closer at an item boundary: the footer of the block it closes,
    // through `: name` (and a statement block `}`'s `;`), at its header's
    // level.  A closer with nothing open to close is a footer of its own; a
    // design unit's (`endclass`) at the file's level, as the opener nothing
    // read as one (an unknown macro, `modul m;`) ends no block around it.
    size_t footer(size_t i) {
        const size_t m = closed_block(open_frames_, kind(i));
        size_t e = kind(i) == TK::MacroUsage ? invocation_end(i) : past_block_name(i);
        // A `;` after the closer is the closer's own, unless what it closes is
        // a statement: a `}`'s, and the one ending a property or a production
        // whose expression is a `case`.
        const SyntaxFacts& s = t_[i].immutable.syntax;
        if (kind(i) == TK::CloseBrace ||
            (kind(i) == TK::EndCaseKeyword && (s.in_property_expr || s.in_production))) {
            const size_t semi = next_code(e + 1);
            if (semi != npos && kind(semi) == TK::Semicolon)
                e = semi;
        }
        open(i, m != npos ? closer_place(m, kind(i)) : closes_unit(kind(i)) ? Place{0, npos} : inner());
        // `ok = r.randomize() with { ... } && y;` -- the call is an operand,
        // and its statement goes on.
        const size_t next = next_code(i + 1);
        if (kind(i) == TK::CloseBrace && match(i) != npos && next != npos && opens_with_block(t_, match(i)) &&
            (is_binary_op(kind(next)) || kind(next) == TK::MatchesKeyword || is_conditional(role(next)))) {
            mark_through(i, ItemKind::BlockFooter);
            // The `}` ended no construct around the statement.
            closed_ = false;
            base_ = frames_.size();
            at_ = inner();
            return statement(next);
        }
        return finish(e, ItemKind::BlockFooter);
    }
};

} // namespace svfmt
