#pragma once

#include "formatter_token.hpp"
#include "../config.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>

#include <slang/parsing/LexerFacts.h>

namespace svfmt {

// -----------------------------------------------------------------------------
// Formatter logging utilities
// -----------------------------------------------------------------------------
// These helpers are intentionally read-only.  They are not formatting passes,
// they own no metadata, and they must never affect formatter decisions.  Their
// only side effect is writing diagnostic text under FormatOptions::log_path.

inline void ensure_log_directory_created(const std::string& log_path) {
    // Avoid repeated metadata operations on shared filesystems.  A single
    // format request writes multiple log files, and a long server session may
    // format thousands of buffers with the same log directory.
    static std::mutex created_mutex;
    static std::unordered_set<std::string> created_paths;

    std::lock_guard<std::mutex> lock(created_mutex);
    if (created_paths.find(log_path) != created_paths.end())
        return;

    std::filesystem::create_directories(log_path);
    created_paths.insert(log_path);
}

inline std::ofstream open_log_file(const FormatOptions& opts, const std::string& filename) {
    ensure_log_directory_created(opts.log_path);
    return std::ofstream(std::filesystem::path(opts.log_path) / filename);
}

inline void write_log(const FormatOptions& opts, const std::string& filename, const std::string& text) {
    if (opts.log_path.empty())
        return;

    std::ofstream out = open_log_file(opts, filename);
    out << text;
}

inline const char* comment_role_name(CommentRole role) {
    switch (role) {
    case CommentRole::None: return "None";
    case CommentRole::Trailing: return "Trailing";
    case CommentRole::OwnLine: return "OwnLine";
    }
    return "<unknown-comment-role>";
}

inline const char* bracket_kind_name(BracketKind kind) {
    switch (kind) {
    case BracketKind::None: return "None";
    case BracketKind::ArgList: return "ArgList";
    case BracketKind::PortList: return "PortList";
    case BracketKind::ParamList: return "ParamList";
    case BracketKind::ParameterPorts: return "ParameterPorts";
    case BracketKind::SubroutineFormals: return "SubroutineFormals";
    case BracketKind::Concat: return "Concat";
    case BracketKind::Replication: return "Replication";
    case BracketKind::Pattern: return "Pattern";
    case BracketKind::Dimension: return "Dimension";
    case BracketKind::Repetition: return "Repetition";
    case BracketKind::BraceBlock: return "BraceBlock";
    case BracketKind::StructBody: return "StructBody";
    case BracketKind::Grouping: return "Grouping";
    case BracketKind::EventList: return "EventList";
    case BracketKind::ControlHeader: return "ControlHeader";
    case BracketKind::Strength: return "Strength";
    case BracketKind::Stream: return "Stream";
    case BracketKind::EnumBody: return "EnumBody";
    case BracketKind::ModportPorts: return "ModportPorts";
    case BracketKind::ConstraintBrace: return "ConstraintBrace";
    case BracketKind::InstancePorts: return "InstancePorts";
    case BracketKind::GateTerminals: return "GateTerminals";
    case BracketKind::InstanceParams: return "InstanceParams";
    }
    return "<unknown-bracket-kind>";
}

inline const char* token_role_name(TokenRole role) {
    switch (role) {
    case TokenRole::None: return "None";
    case TokenRole::CaseItemColon: return "CaseItemColon";
    case TokenRole::BlockNameColon: return "BlockNameColon";
    case TokenRole::LabelColon: return "LabelColon";
    case TokenRole::PatternKeyColon: return "PatternKeyColon";
    case TokenRole::UseClauseColon: return "UseClauseColon";
    case TokenRole::MinTypMaxColon: return "MinTypMaxColon";
    case TokenRole::TernaryQuestion: return "TernaryQuestion";
    case TokenRole::TernaryColon: return "TernaryColon";
    case TokenRole::RangeColon: return "RangeColon";
    case TokenRole::DelayHash: return "DelayHash";
    case TokenRole::ParameterHash: return "ParameterHash";
    case TokenRole::EventControl: return "EventControl";
    case TokenRole::SamplingEvent: return "SamplingEvent";
    case TokenRole::NamedItemDot: return "NamedItemDot";
    case TokenRole::StreamOperator: return "StreamOperator";
    case TokenRole::StreamOperand: return "StreamOperand";
    case TokenRole::BlockItemSemicolon: return "BlockItemSemicolon";
    case TokenRole::ForHeaderSemicolon: return "ForHeaderSemicolon";
    case TokenRole::ForkBlock: return "ForkBlock";
    case TokenRole::Process: return "Process";
    case TokenRole::PropertyOperator: return "PropertyOperator";
    case TokenRole::Prototype: return "Prototype";
    case TokenRole::DesignUnitOpen: return "DesignUnitOpen";
    case TokenRole::DoWhileWhile: return "DoWhileWhile";
    case TokenRole::IntraAssignRepeat: return "IntraAssignRepeat";
    case TokenRole::ScopeOpen: return "ScopeOpen";
    case TokenRole::ScopeClose: return "ScopeClose";
    case TokenRole::MacroArguments: return "MacroArguments";
    case TokenRole::ArrayNewInit: return "ArrayNewInit";
    case TokenRole::LoopHeaderOpen: return "LoopHeaderOpen";
    case TokenRole::ForHeaderOpen: return "ForHeaderOpen";
    case TokenRole::IfHeaderOpen: return "IfHeaderOpen";
    case TokenRole::CaseHeaderOpen: return "CaseHeaderOpen";
    case TokenRole::RandJoin: return "RandJoin";
    case TokenRole::TaggedMember: return "TaggedMember";
    case TokenRole::NonblockingAssign: return "NonblockingAssign";
    case TokenRole::RelationalLessEqual: return "RelationalLessEqual";
    case TokenRole::PrefixOperator: return "PrefixOperator";
    case TokenRole::StatementAssign: return "StatementAssign";
    case TokenRole::TrailingDimensionOpen: return "TrailingDimensionOpen";
    case TokenRole::MacroItemEnd: return "MacroItemEnd";
    case TokenRole::MacroBlockBegin: return "MacroBlockBegin";
    case TokenRole::MacroLineBreak: return "MacroLineBreak";
    case TokenRole::ExpressionMacroEnd: return "ExpressionMacroEnd";
    case TokenRole::ItemComma: return "ItemComma";
    case TokenRole::ListComma: return "ListComma";
    case TokenRole::EventSeparator: return "EventSeparator";
    case TokenRole::DeclarationStart: return "DeclarationStart";
    case TokenRole::DeclarationEnd: return "DeclarationEnd";
    case TokenRole::PortDirection: return "PortDirection";
    case TokenRole::PortTypeName: return "PortTypeName";
    case TokenRole::HeaderImport: return "HeaderImport";
    case TokenRole::PackedDimensionOpen: return "PackedDimensionOpen";
    case TokenRole::EnumValueAssign: return "EnumValueAssign";
    case TokenRole::ModportDirection: return "ModportDirection";
    case TokenRole::DeclaratorName: return "DeclaratorName";
    case TokenRole::InitializerAssign: return "InitializerAssign";
    case TokenRole::ConnectionOpen: return "ConnectionOpen";
    }
    return "<unknown-token-role>";
}

inline const char* item_kind_name(ItemKind kind) {
    switch (kind) {
    case ItemKind::None: return "None";
    case ItemKind::Statement: return "Statement";
    case ItemKind::Declaration: return "Declaration";
    case ItemKind::Instance: return "Instance";
    case ItemKind::CaseItem: return "CaseItem";
    case ItemKind::Label: return "Label";
    case ItemKind::Attribute: return "Attribute";
    case ItemKind::MacroItem: return "MacroItem";
    case ItemKind::BlockHeader: return "BlockHeader";
    case ItemKind::BlockFooter: return "BlockFooter";
    case ItemKind::DirectiveLine: return "DirectiveLine";
    case ItemKind::CommentLine: return "CommentLine";
    case ItemKind::Unknown: return "Unknown";
    }
    return "<unknown-item-kind>";
}

inline const char* comment_lexeme_kind_name(CommentLexemeKind kind) {
    switch (kind) {
    case CommentLexemeKind::None: return "None";
    case CommentLexemeKind::Line: return "Line";
    case CommentLexemeKind::Block: return "Block";
    }
    return "<unknown-comment-lexeme-kind>";
}

inline std::string token_kind_name(slang::parsing::TokenKind kind) {
    std::string_view spelling = slang::parsing::LexerFacts::getTokenKindText(kind);
    if (!spelling.empty())
        return std::string(spelling);

    // Slang intentionally does not have human spellings for every token kind
    // (for example identifiers and literals).  Keep the numeric enum value in
    // the log so unknown/new TokenKind values are still debuggable without a
    // giant hand-maintained switch.
    std::ostringstream out;
    out << "TokenKind(" << static_cast<int>(kind) << ")";
    return out.str();
}

inline std::string escaped_for_log(std::string_view text) {
    std::ostringstream out;
    for (unsigned char c : text) {
        switch (c) {
        case '\\': out << "\\\\"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        case '"': out << "\\\""; break;
        default:
            if (std::isprint(c)) {
                out << static_cast<char>(c);
            }
            else {
                out << "\\x" << std::hex << std::setw(2) << std::setfill('0')
                    << static_cast<int>(c) << std::dec << std::setfill(' ');
            }
            break;
        }
    }
    return out.str();
}

inline std::string npos_or_index(size_t value) {
    if (value == npos)
        return "npos";
    return std::to_string(value);
}

inline const char* bool01(bool value) {
    return value ? "1" : "0";
}

inline void write_token_stream_log(std::ostream& out, const TokenStream& tokens) {
    out << "TokenStream dump\n";
    out << "token_count: " << tokens.size() << "\n";
    out << "note: this file is diagnostic only; renderer output must not depend on it.\n\n";

    for (size_t i = 0; i < tokens.size(); ++i) {
        const Tok& tok = tokens[i];
        const LexemeFacts& lex = tok.lex;
        const ImmutableData& imm = tok.immutable;
        const MutableData& mut = tok.mutable_;

        out << "[" << i << "]\n";

        // LexemeFacts: immutable lexer identity.
        out << "  lex.kind: " << token_kind_name(lex.kind) << "\n";
        out << "  lex.ends_source_line: " << bool01(lex.ends_source_line) << "\n";
        out << "  lex.kind_value: " << static_cast<int>(lex.kind) << "\n";
        out << "  lex.text: \"" << escaped_for_log(lex.text) << "\"\n";
        out << "  lex.lower_text: \"" << escaped_for_log(lower_ascii(lex.text)) << "\"\n";
        out << "  lex.range: " << lex.range.start().offset() << ".." << lex.range.end().offset() << "\n";
        out << "  lex.comment_kind: " << comment_lexeme_kind_name(lex.comment_kind) << "\n";
        out << "  lex.is_directive: " << bool01(lex.is_directive) << "\n";
        out << "  lex.is_whitespace_sensitive: " << bool01(lex.is_whitespace_sensitive) << "\n";

        // SyntaxFacts: parser-ish stable facts.
        out << "  immutable.syntax.matching_token: " << npos_or_index(imm.syntax.matching_token) << "\n";
        out << "  immutable.syntax.depths: paren=" << imm.syntax.paren_depth
            << " bracket=" << imm.syntax.bracket_depth << " brace=" << imm.syntax.brace_depth << "\n";
        out << "  immutable.syntax.in_expression_bracket: "
            << bool01(imm.syntax.in_expression_bracket) << "\n";
        out << "  immutable.syntax.in_covergroup: " << bool01(imm.syntax.in_covergroup) << "\n";
        out << "  immutable.syntax.in_modport: " << bool01(imm.syntax.in_modport) << "\n";
        out << "  immutable.syntax.bracket: " << bracket_kind_name(imm.syntax.bracket) << "\n";
        out << "  immutable.syntax.role: " << token_role_name(imm.syntax.role) << "\n";
        out << "  immutable.syntax.item: first=" << npos_or_index(imm.syntax.item_first)
            << " parent=" << npos_or_index(imm.syntax.item_parent) << " starts=" << bool01(imm.syntax.starts_item)
            << " kind=" << item_kind_name(imm.syntax.item_kind) << " level=" << imm.syntax.item_level
            << " block_level=" << imm.syntax.block_level << " in_outer_unit=" << bool01(imm.syntax.in_outer_unit)
            << " member=" << item_kind_name(imm.syntax.member_kind) << "\n";

        // CommentFacts: early-frozen comment role.
        out << "  immutable.comment.role: " << comment_role_name(imm.comment.role) << "\n";
        out << "  immutable.comment.ends_item: " << bool01(imm.comment.ends_item) << "\n";

        // InputTriviaFacts: observation of original whitespace only.
        out << "  immutable.input_trivia.original_newlines_before: " << imm.input_trivia.original_newlines_before << "\n";
        out << "  immutable.input_trivia.starts_original_line: " << bool01(imm.input_trivia.starts_original_line) << "\n";
        out << "  immutable.input_trivia.original_column: " << imm.input_trivia.original_column << "\n";

        // MutableData: semantic formatting intent, emitted as diagnostics only.
        out << "  mutable.wrap: must_before=" << bool01(mut.wrap.must_break_before)
            << " must_after=" << bool01(mut.wrap.must_break_after)
            << " continuation=" << bool01(mut.wrap.continuation)
            << " line_indent=" << mut.wrap.line_indent
            << " indent_anchor=" << npos_or_index(mut.wrap.indent_anchor) << "\n";
        out << "  mutable.indent: base=" << mut.indent.base_indent
            << " continuation=" << mut.indent.continuation_indent
            << " anchor=" << npos_or_index(mut.indent.anchor_token) << "\n";
        out << "  mutable.align: enabled=" << bool01(mut.align.enabled)
            << " target_column=" << mut.align.target_column << "\n";
        out << "  mutable.space: spaces_before=" << mut.space.spaces_before << "\n";
        out << "  mutable.blank: before=" << mut.blank.before << "\n";
        out << "  mutable.macro: suppress_wrapping=" << bool01(mut.macro.suppress_wrapping) << "\n";
        out << "\n";
    }

}

inline void write_log(const FormatOptions& opts, const std::string& filename, const TokenStream& tokens) {
    if (opts.log_path.empty())
        return;

    std::ofstream out = open_log_file(opts, filename);
    write_token_stream_log(out, tokens);
}

} // namespace svfmt
