#pragma once

// The item parser: SyntaxPass's second step (spec section "Items" of part 3,
// docs/superpowers/specs/2026-12-22-formatter-structure-design.md).
//
// One forward, keyword-driven pass over the stream that splits it into items
// -- a statement, a declaration, an instance, a case item's labels, a block's
// header or footer, a directive or comment line -- as clang-format's
// UnwrappedLineParser splits C++ into lines.  It reads the facts SyntaxPass
// wrote before it (matching_token, role, bracket, keyword traits,
// macro_role, may_end_macro_statement) and never scans backward: a decision
// is made at the first token of an item, looking ahead only.  It writes the
// item fields of SyntaxFacts, and the roles that need to know where an item
// starts: a case item's CaseItemColon, a statement label's LabelColon and a
// do-while's DoWhileWhile.
//
// The nesting is an explicit stack (no recursion), so a deep nest costs no
// call stack, and every token is visited a bounded number of times: one
// linear pass.
//
// It never fails.  What it does not recognise is an Unknown item that runs to
// the next `;`, to a block keyword or to a closer, whichever comes first; a
// closer with nothing open to close is a footer of its own; a file that ends
// inside a block leaves it open.

#include "formatter_token.hpp"

#include <cstdint>
#include <vector>

namespace svfmt {

class StructureParser {
public:
    explicit StructureParser(TokenStream& tokens) : t_(tokens) {}

    void run() {
        frames_.assign(1, Frame{Scope::Top, Follow::None, TK::Unknown, npos, npos, 0});
        pending_ = Follow::None;
        last_noncomment_ = npos;
        no_label_ = npos;
        entered_.assign(t_.size(), 0);
        size_t i = 0;
        while (i < t_.size())
            i = step(i);
        loose_cases();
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
        // its level.  The frame's own items are one level deeper.
        size_t header;
        size_t parent;
        uint16_t level;
    };
    struct Place {
        uint16_t level;
        size_t parent;
    };

    TokenStream& t_;
    std::vector<Frame> frames_;
    // The item being written: its first token, parent and level, and the
    // first of its tokens not written yet.
    size_t first_ = npos;
    size_t parent_ = npos;
    uint16_t level_ = 0;
    size_t marked_to_ = 0;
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
    // decided labels: after a process whose timing control admits none
    // (`always @e l: x = 1;`, see control_admits_label()), after an
    // assertion (`assert (c) l: x = 1;`) and inside a statement block's `{`.
    size_t no_label_ = npos;

    // ---- token facts -------------------------------------------------------

    size_t size() const { return t_.size(); }
    TK kind(size_t i) const { return t_[i].lex.kind; }
    TokenRole role(size_t i) const { return t_[i].immutable.syntax.role; }
    size_t match(size_t i) const { return t_[i].immutable.syntax.matching_token; }
    static bool is_comment(const Tok& t) { return t.lex.comment_kind != CommentLexemeKind::None; }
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
    size_t invocation_end(size_t i) const {
        const size_t open = next_code(i + 1);
        if (open != npos && role(open) == TokenRole::MacroArguments && match(open) != npos && match(open) > open)
            return match(open);
        return i;
    }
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
        return name == npos ? colon : name;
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
    // Does a closer of kind `c` answer the opener of `f`?  (A block-end
    // macro is a MacroUsage, and answers a block macro.)
    static bool closes(TK c, const Frame& f) {
        const TK o = f.opener;
        switch (c) {
        case TK::MacroUsage: return o == TK::MacroUsage;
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
    // A frame a closer of a statement block (`end`, `join*`, `endcase`,
    // `}`, a block macro) does not look past for its opener: a design unit,
    // a class, a subroutine.  Their own end keywords look as far as needed.
    static bool bounds_statement_blocks(TK opener) {
        return has_trait(opener, OuterOpen) || has_trait(opener, BlockDesignUnitOpen) ||
               opener == TK::FunctionKeyword || opener == TK::TaskKeyword;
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
        case TK::InterfaceKeyword: return role(i) != TokenRole::DesignUnitOpen;
        default: return false;
        }
    }
    // A timing control that leads a statement: `@(e)`, `@e`, `@*`, `#5`,
    // `#(d)`, `##1`, `wait (c)`.
    bool timing_control(size_t i) const {
        const TK k = kind(i);
        if (k == TK::At || k == TK::Hash || k == TK::DoubleHash)
            return true;
        if (k != TK::WaitKeyword)
            return false;
        const size_t open = next_code(i + 1);
        return open != npos && kind(open) == TK::OpenParenthesis;
    }
    // The last token of the timing control at `i`.
    size_t control_end(size_t i) const {
        const size_t x = next_code(i + 1);
        if (x == npos)
            return i;
        const TK k = kind(x);
        if (k == TK::OpenParenthesis || k == TK::OpenBracket)
            return past_group(x);
        if (kind(i) == TK::WaitKeyword)
            return i;
        if (k == TK::Star && kind(i) == TK::At)
            return x;
        if (k == TK::MacroUsage)
            return invocation_end(x);
        if (k != TK::Identifier && k != TK::SystemIdentifier && k != TK::IntegerLiteral && k != TK::RealLiteral &&
            k != TK::TimeLiteral)
            return i;
        // `@ev.triggered`, `@(cb)` aside: a dotted name.
        size_t e = x;
        for (size_t dot = next_code(e + 1); dot != npos && kind(dot) == TK::Dot; dot = next_code(e + 1)) {
            const size_t name = next_code(dot + 1);
            if (name == npos || kind(name) != TK::Identifier)
                break;
            e = name;
        }
        return e;
    }
    // Does the invocation at `macro` (ending at `end`) end its item?  The
    // existing decision, read as it is: the macro's configured role, else
    // SyntaxPass's TopologyFacts::may_end_macro_statement.
    bool macro_ends_item(size_t macro, size_t end) const {
        const MacroRole r = t_[macro].lex.macro_role;
        switch (r) {
        case MacroRole::StatementTerminatorLike: return true;
        case MacroRole::ObjectLikeExpr:
        case MacroRole::FunctionLikeExpr:
        case MacroRole::ControlFlowLike:
        case MacroRole::BlockBeginLike: return false;
        default: break;
        }
        if (forces_line_break(r)) {
            const size_t x = next_code(end + 1);
            return x == npos || kind(x) != TK::Semicolon;
        }
        return t_[end].immutable.topology.may_end_macro_statement;
    }

    // ---- writing ----------------------------------------------------------

    Place inner() const {
        const Frame& f = frames_.back();
        if (f.scope == Scope::Top)
            return {0, npos};
        return {static_cast<uint16_t>(f.level == UINT16_MAX ? f.level : f.level + 1), f.header};
    }
    void open(size_t i, Place p) {
        first_ = i;
        level_ = p.level;
        parent_ = p.parent;
        marked_to_ = i;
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
            if (!is_comment(t_[marked_to_]))
                last_noncomment_ = marked_to_;
        }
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
        complete(marked_to_);
        return marked_to_;
    }

    // ---- the stack -----------------------------------------------------------

    // An item ended before `pos`.  A brace-less body it was the whole of is
    // done, and with it the construct that owns the body, which is an item
    // of the frame below -- unless an `else` or a do-while's `while`
    // continues that construct.
    void complete(size_t pos) {
        size_t ahead = npos;
        bool looked = false;
        while (frames_.back().scope == Scope::Body) {
            const Frame f = frames_.back();
            frames_.pop_back();
            if (continues(f, pos, ahead, looked))
                return;
        }
    }
    bool continues(const Frame& f, size_t pos, size_t& ahead, bool& looked) {
        if (f.follow == Follow::None)
            return false;
        if (!looked) {
            ahead = peek(pos);
            looked = true;
        }
        if (!code_at(ahead))
            return false;
        if (f.follow == Follow::Else ? !is_else(ahead) : kind(ahead) != TK::WhileKeyword)
            return false;
        pending_ = f.follow;
        pending_place_ = {f.level, f.parent};
        return true;
    }
    void push(Scope scope, Follow follow, TK opener) {
        frames_.push_back(Frame{scope, follow, opener, first_, parent_, level_});
    }

    // ---- items -------------------------------------------------------------

    // At an item boundary.
    size_t step(size_t i) {
        const Tok& t = t_[i];
        if (is_comment(t)) {
            // A trailing comment belongs to the item it trails; an own-line
            // one between items is a CommentLine item (attached to the next
            // item -- a relation not stored).
            if (t.immutable.comment.role == CommentRole::Trailing && last_noncomment_ != npos) {
                SyntaxFacts& s = t_[i].immutable.syntax;
                const SyntaxFacts& p = t_[last_noncomment_].immutable.syntax;
                s.item_first = p.item_first;
                s.item_parent = p.item_parent;
                s.item_level = p.item_level;
                s.item_kind = p.item_kind;
                s.starts_item = false;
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

    // Verbatim text between items (a format-off region): an item of its own,
    // Unknown.  The block keywords it leaves unmatched close and open frames
    // as they would written out.
    size_t region(size_t i) {
        open(i, inner());
        mark_through(i, ItemKind::Unknown);
        bool opened = false;
        for (const TK k : t_[i].lex.disabled_region_scope_keywords) {
            if (has_trait(k, ClosesBlock) || has_trait(k, OuterClose)) {
                // Pop to the frame it closes, if one is open.
                for (size_t j = frames_.size(); j-- > 1;) {
                    if (frames_[j].scope == Scope::Body || !closes(k, frames_[j]))
                        continue;
                    frames_.resize(j);
                    break;
                }
                opened = false;
            } else {
                push(is_case_keyword(k) ? Scope::Case : Scope::Block, Follow::None, k);
                opened = true;
            }
        }
        if (!opened)
            complete(i + 1);
        return i + 1;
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
        if (pending == Follow::None && frames_.back().scope == Scope::Case)
            return case_item(i);
        const size_t k = prefixes(i);
        if (k == npos)
            return size();
        return main_part(k);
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
    // Does a statement label stand after the timing control from `start` to
    // `end`?  As before items decided labels: after `@(e)`, `#(d)`,
    // `wait (c)`, `#5` and `#d`; not after `@e`, `@*`, `##1` or `#a.b`.
    bool control_admits_label(size_t start, size_t end) const {
        const TK e = kind(end);
        if (e == TK::CloseParenthesis)
            return kind(start) != TK::DoubleHash;
        return kind(start) == TK::Hash && end == next_code(start + 1) &&
               (e == TK::IntegerLiteral || e == TK::RealLiteral || e == TK::TimeLiteral || e == TK::Identifier);
    }

    // The item's main part, from `ms` (after its prefixes).
    size_t main_part(size_t ms) {
        size_t k = ms;
        size_t prev = npos;  // the code token before `k` in this part
        // A timing control leads the statement it controls: `#5 y = 1;`,
        // `@(posedge c) begin`.
        while (timing_control(k)) {
            const size_t e = control_end(k);
            const size_t x = next_code(e + 1);
            if (x == npos)
                return finish(e, ItemKind::Unknown);
            if (kind(x) == TK::Semicolon)
                return finish(x, ItemKind::Statement);
            // `#5 lbl: x = 1;` -- the statement a timing control leads may
            // have a label of its own.
            const size_t colon = control_admits_label(k, e) ? label_colon(x) : npos;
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
            const size_t e = block_opener_end(k);
            mark_through(e, ItemKind::BlockHeader);
            push(Scope::Block, Follow::None, opener_kind(k));
            if (kk == TK::OpenBrace)
                no_label_ = next_code(e + 1);
            return e + 1;
        }
        if (r == TokenRole::Process) {
            size_t h = k;
            const size_t x = next_code(k + 1);
            if (x != npos && (kind(x) == TK::At || kind(x) == TK::Hash)) {
                h = control_end(x);
                if (!control_admits_label(x, h))
                    no_label_ = next_code(h + 1);
            }
            return header(h, Follow::None, ItemKind::Statement);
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
            push(Scope::Case, Follow::None, kk);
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
            const size_t x = next_code(k + 1);
            if (x != npos && kind(x) == TK::IfKeyword && role(x) != TokenRole::PropertyOperator)
                return header(paren_header_end(x), Follow::Else, ItemKind::BlockHeader);
            return header(k, Follow::None, ItemKind::BlockHeader);
        }
        if (r == TokenRole::DesignUnitOpen || (r == TokenRole::ScopeOpen && kk != TK::OpenBrace))
            return block_keyword(k);
        if (has_trait(kk, Assertion))
            return assertion(k);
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
    // else the body is the next item, one level deeper.
    size_t header(size_t h, Follow follow, ItemKind kind) {
        const size_t x = peek(h + 1);
        if (code_at(x) && block_opener(x)) {
            const size_t e = block_opener_end(x);
            mark_through(e, kind == ItemKind::Statement ? ItemKind::BlockHeader : kind);
            push(Scope::Block, follow, opener_kind(x));
            if (t_[x].lex.kind == TK::OpenBrace)
                no_label_ = next_code(e + 1);
            return e + 1;
        }
        mark_through(h, kind);
        push(Scope::Body, follow, TK::Unknown);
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
        push(Scope::Block, Follow::None, kk);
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
        return header(h, Follow::Else, ItemKind::BlockHeader);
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
                    return header(x, Follow::None, ItemKind::CaseItem);
                }
                --questions;
            } else if (k == TK::Semicolon) {
                return is_default ? header(i, Follow::None, ItemKind::CaseItem) : finish(x, ItemKind::Unknown);
            }
            if (k == TK::MacroUsage)
                x = invocation_end(x);
            else
                x = past_group(x);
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
                    x = invocation_end(x);
                    if (!c.labels && t_[x].immutable.topology.may_end_macro_statement)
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
                if (x > k && !is_comment(t) && !t.lex.is_directive && !t.lex.disabled_region_scope_keywords.empty())
                    return finish(last, ItemKind::Unknown);
                ++x;
                continue;
            }
            if (x > k && stops_item(x))
                return finish(last, ItemKind::Unknown);
            const TK xk = kind(x);
            if (xk == TK::Semicolon)
                return finish(x, classify(k, x));
            if (xk == TK::MacroUsage) {
                const size_t e = invocation_end(x);
                if (macro_ends_item(x, e))
                    return finish(e, classify(k, e));
                last = e;
                x = e + 1;
                continue;
            }
            if (xk == TK::OpenBrace && role(x) == TokenRole::ScopeOpen &&
                t.immutable.syntax.bracket != BracketKind::StructBody) {
                mark_through(x, ItemKind::BlockHeader);
                push(Scope::Block, Follow::None, TK::OpenBrace);
                no_label_ = next_code(x + 1);
                return x + 1;
            }
            last = past_group(x);
            x = last + 1;
        }
        return finish(last, ItemKind::Unknown);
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
    // `T x;`, `p::T [3:0] x;` declare; `sub u (...);`, `sub #(8) u (...);`
    // instantiate; anything else after a name is a statement.
    ItemKind classify_named(size_t k, size_t last) const {
        auto next = [&](size_t x) {
            const size_t n = next_code(x + 1);
            return n != npos && n <= last ? n : npos;
        };
        size_t x = k;
        for (size_t c = next(x); c != npos && kind(c) == TK::DoubleColon; c = next(x)) {
            const size_t name = next(c);
            if (name == npos || kind(name) != TK::Identifier)
                return ItemKind::Statement;
            x = name;
        }
        size_t y = next(x);
        if (y != npos && kind(y) == TK::Hash) {
            const size_t open = next(y);
            if (open == npos || kind(open) != TK::OpenParenthesis)
                return ItemKind::Statement;
            y = next(past_group(open));
        }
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
    // level.  A closer with nothing open to close is a footer of its own.
    size_t footer(size_t i) {
        const bool unit_closer = has_trait(kind(i), OuterClose) || has_trait(kind(i), ClosesDesignUnit) ||
                                 kind(i) == TK::EndFunctionKeyword || kind(i) == TK::EndTaskKeyword;
        size_t m = frames_.size();
        for (size_t j = frames_.size(); j-- > 1;) {
            const Frame& f = frames_[j];
            if (f.scope == Scope::Body)
                continue;
            if (closes(kind(i), f)) {
                m = j;
                break;
            }
            if (!unit_closer && bounds_statement_blocks(f.opener))
                break;
        }
        size_t e = kind(i) == TK::MacroUsage ? invocation_end(i) : past_block_name(i);
        if (kind(i) == TK::CloseBrace) {
            const size_t semi = next_code(e + 1);
            if (semi != npos && kind(semi) == TK::Semicolon)
                e = semi;
        }
        if (m == frames_.size()) {
            open(i, inner());
            return finish(e, ItemKind::BlockFooter);
        }
        const Frame f = frames_[m];
        frames_.resize(m);
        open(i, {f.level, f.parent});
        mark_through(e, ItemKind::BlockFooter);
        size_t ahead = npos;
        bool looked = false;
        if (!continues(f, e + 1, ahead, looked))
            complete(e + 1);
        return e + 1;
    }
};

} // namespace svfmt
