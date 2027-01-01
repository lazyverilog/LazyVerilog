#include "syntax_edit.hpp"
#include "../quiet_text.hpp"
#include "../string_utils.hpp"
#include "../syntax_index_shared.hpp"
#include "formatter.hpp"

#include <algorithm>

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

using namespace slang;
using namespace slang::syntax;
using slang::parsing::Token;

namespace syntax_edit {

// ── The document ─────────────────────────────────────────────────────────────

std::optional<Document> Document::of(const DocumentState& state) {
    if (!state.tree || state.tree->getSourceBufferIds().empty())
        return std::nullopt;
    return Document{state.tree->sourceManager(), state.tree->getSourceBufferIds().front(),
                    state.text};
}

std::optional<ByteRange> Document::spelled(const Token& token) const {
    SourceRange range(token.location(), token.location() + token.rawText().size());
    while (sm.isMacroLoc(range.start()))
        range = sm.getExpansionRange(range.start());
    if (range.start().buffer() != buffer || range.end().buffer() != buffer)
        return std::nullopt;
    return ByteRange{range.start().offset(), range.end().offset()};
}

std::optional<ByteRange> Document::find(const SyntaxNode& node) const {
    const auto first = node.getFirstToken();
    const auto last = node.getLastToken();
    if (first && last && !first.isMissing() && !last.isMissing()) {
        const auto from = spelled(first);
        const auto to = spelled(last);
        return from && to ? std::optional(ByteRange{from->begin, to->end}) : std::nullopt;
    }
    // Half typed: up to the last token that is there.
    std::optional<ByteRange> range;
    for (auto it = node.tokens_begin(); it != node.tokens_end(); ++it) {
        const Token token = *it;
        if (!token || token.isMissing())
            continue;
        const auto at = spelled(token);
        if (!at)
            return std::nullopt;
        range = range ? ByteRange{range->begin, at->end} : *at;
    }
    return range;
}

ByteRange Document::spelled(const SyntaxNode& node) const {
    const auto first = spelled(node.getFirstToken());
    const auto last = spelled(node.getLastToken());
    if (!first || !last)
        throw Refusal{"an include file writes part of it"};
    return {first->begin, last->end};
}

ByteRange Document::typed(const Token& token) const {
    if (!token || token.isMissing())
        throw Refusal{"it is not complete"};
    const auto range = spelled(token);
    if (!range || sm.isMacroLoc(token.location()))
        throw Refusal{"a macro or include file writes part of it"};
    return *range;
}

std::string Document::slice(ByteRange range) const {
    return std::string(text.substr(range.begin, range.end - range.begin));
}

std::string Document::expression(const SyntaxNode& node, ByteRange range) const {
    return slice(range) + (node.getLastToken().rawText().starts_with('\\') ? " " : "");
}

namespace {

size_t line_begin(std::string_view text, size_t offset) {
    const auto newline = offset == 0 ? std::string_view::npos : text.rfind('\n', offset - 1);
    return newline == std::string_view::npos ? 0 : newline + 1;
}

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }

} // namespace

static std::string_view indent_of_line(std::string_view text, size_t offset) {
    const size_t begin = line_begin(text, offset);
    size_t end = begin;
    while (end < text.size() && (text[end] == ' ' || text[end] == '\t'))
        ++end;
    return text.substr(begin, end - begin);
}

std::string Document::indent_at(size_t offset) const {
    return std::string(indent_of_line(text, offset));
}

bool Document::starts_line(size_t offset) const {
    return line_begin(text, offset) + indent_at(offset).size() == offset;
}

std::pair<int, int> Document::position(size_t offset) const {
    return lsp_position_of_byte_offset(text, offset);
}

// ── Lists ────────────────────────────────────────────────────────────────────

std::vector<Comment> read_gap(std::string_view gap) {
    std::vector<Comment> out;
    bool new_line = false;
    for (size_t i = 0; i < gap.size();) {
        const char c = gap[i];
        if (c == '\n') {
            new_line = true;
            if (!out.empty())
                out.back().ends_line = true;
        }
        if (c == '\n' || is_space(c)) {
            ++i;
            continue;
        }
        if (gap.substr(i, 2) == "(*")
            throw Refusal{"there is an attribute in the list"};
        const size_t end = past_comment(gap, i);
        if (end == i)
            throw Refusal{"there is a macro or directive in the list"};
        auto text = gap.substr(i, end - i);
        while (text.ends_with('\r'))
            text.remove_suffix(1);
        out.push_back({std::string(text), new_line, text.starts_with("//")});
        new_line = false;
        i = end;
    }
    return out;
}

std::vector<Edit> append_to_list(const Document& doc, const List& list,
                                 const std::vector<std::string>& items) {
    if (items.empty())
        return {};
    const size_t begin = list.last ? list.last->end : list.open.end;
    auto gap = doc.slice({begin, list.close.begin});
    if (list.comma)
        if (const auto comma = gap.find(','); comma != std::string::npos)
            gap[comma] = ' ';
    const auto comments = read_gap(gap);

    // Where the new items start: behind every comment of what is there.
    size_t at = list.close.begin;
    while (at > begin && (is_space(doc.text[at - 1]) || doc.text[at - 1] == '\n'))
        --at;
    const bool closes_own_line = doc.starts_line(list.close.begin);
    const bool own_lines = !list.last || doc.starts_line(list.last->begin) ||
                           std::ranges::any_of(comments, [](const auto& c) { return c.ends_line; });
    const auto base = doc.indent_at(list.open.begin);
    const auto indent = list.last && doc.starts_line(list.last->begin)
                            ? doc.indent_at(list.last->begin)
                            : base + "    ";

    std::string text;
    for (size_t i = 0; i < items.size(); ++i) {
        text += i > 0 ? "," : "";
        text += own_lines ? "\n" + indent : " ";
        text += items[i];
    }
    if (!closes_own_line && (!list.last || (own_lines && !comments.empty())))
        text += "\n" + base;

    if (!list.last || list.comma)
        return {{{at, at}, text}};
    if (at == begin)
        return {{{at, at}, "," + text}};
    return {{{begin, begin}, ","}, {{at, at}, text}};
}

// ── Lines ────────────────────────────────────────────────────────────────────

Edit insert_lines_after(const Document& doc, size_t offset, const std::vector<std::string>& lines,
                        const std::string& indent) {
    // Past a comment that ends the line: it is about the code before it.
    size_t at = offset;
    while (at < doc.text.size() && doc.text[at] != '\n') {
        if (is_space(doc.text[at])) {
            ++at;
        } else {
            const auto end = past_comment(doc.text, at);
            if (end == at || doc.text.substr(at, end - at).find('\n') != std::string_view::npos)
                break;
            at = end;
        }
    }

    std::string text;
    if (at < doc.text.size() && doc.text[at] == '\n') {
        for (const auto& line : lines)
            text += (line.empty() ? "" : indent + line) + "\n";
        return {{at + 1, at + 1}, text};
    }
    // Code follows on the line, or the text ends there.
    for (const auto& line : lines)
        text += "\n" + (line.empty() ? "" : indent + line);
    size_t next = offset;
    while (next < doc.text.size() && is_space(doc.text[next]))
        ++next;
    return {{offset, next}, text + "\n" + indent};
}

std::string apply(std::string_view text, std::vector<Edit> edits) {
    std::ranges::stable_sort(edits, {}, [](const Edit& edit) { return edit.range.begin; });
    std::string out;
    size_t at = 0;
    for (const auto& edit : edits) {
        out += text.substr(at, edit.range.begin - at);
        out += edit.text;
        at = edit.range.end;
    }
    return out.append(text.substr(at));
}

Edit formatted(std::string_view text, Edit edit, const FormatOptions& format) {
    const auto indent = indent_of_line(text, edit.range.begin);
    std::string out;
    for (const char c : format_emit_text(edit.text, format)) {
        out += c;
        if (c == '\n')
            out += indent;
    }
    edit.text = std::move(out);
    return edit;
}

std::string written_name(std::string_view name) {
    if (name.starts_with('\\') || is_free_identifier(name))
        return as_expression(name);
    return "\\" + std::string(name) + " ";
}

std::string as_expression(std::string_view name) {
    return std::string(name) + (name.starts_with('\\') ? " " : "");
}

// ── Declarations of a module ─────────────────────────────────────────────────

const ModuleDeclarationSyntax* module_at(const Document& doc, const SyntaxNode& root, int line,
                                         int col) {
    const ByteRange lines{lsp_position_to_byte_offset(doc.text, std::max(line, 0), 0),
                          lsp_position_to_byte_offset(doc.text, std::max(line, 0) + 1, 0)};
    const auto cursor = col < 0 ? doc.text.npos : lsp_position_to_byte_offset(doc.text, line, col);
    const ModuleDeclarationSyntax* found = nullptr;
    bool around_cursor = false;
    auto visitor = makeSyntaxVisitor([&](auto& self, const ModuleDeclarationSyntax& node) {
        if (line < 0) {
            found = found ? found : &node;
            return;
        }
        const auto range = doc.find(node);
        if (!range || !range->overlaps(lines))
            return;
        if (const bool around = range->contains(cursor); around || !around_cursor) {
            found = &node;
            around_cursor = around;
        }
        self.visitDefault(node);
    });
    root.visit(visitor);
    return found;
}

std::set<std::string> declared_names(const ModuleDeclarationSyntax& module) {
    std::set<std::string> names;
    auto visitor = makeSyntaxVisitor(
        [&](auto& self, const DeclaratorSyntax& node) {
            names.emplace(node.name.valueText());
            self.visitDefault(node);
        },
        [&](auto&, const ExplicitAnsiPortSyntax& node) { names.emplace(node.name.valueText()); },
        [&](auto& self, const ModuleDeclarationSyntax& node) {
            if (&node == &module)
                self.visitDefault(node);
        });
    module.visit(visitor);
    return names;
}

namespace {

bool is_declaration(const MemberSyntax& member) {
    switch (member.kind) {
        case SyntaxKind::DataDeclaration:
        case SyntaxKind::NetDeclaration:
        case SyntaxKind::UserDefinedNetDeclaration:
        case SyntaxKind::PortDeclaration:
        case SyntaxKind::ParameterDeclarationStatement:
        case SyntaxKind::TypedefDeclaration:
        case SyntaxKind::ForwardTypedefDeclaration:
        case SyntaxKind::NetTypeDeclaration:
        case SyntaxKind::PackageImportDeclaration:
        case SyntaxKind::GenvarDeclaration:
        case SyntaxKind::TimeUnitsDeclaration:
            return true;
        default:
            return false;
    }
}

} // namespace

size_t count_uses(const SyntaxNode& node, const std::set<std::string>& names) {
    size_t count = 0;
    const auto check = [&](const Token& name) {
        count += names.contains(std::string(name.valueText())) ? 1 : 0;
    };
    auto visitor = makeSyntaxVisitor(
        [&](auto&, const IdentifierNameSyntax& name) { check(name.identifier); },
        [&](auto& self, const IdentifierSelectNameSyntax& name) {
            check(name.identifier);
            self.visitDefault(name);
        },
        [&](auto& self, const NamedPortConnectionSyntax& connection) {
            if (!connection.openParen)
                check(connection.name);
            self.visitDefault(connection);
        });
    node.visit(visitor);
    return count;
}

std::vector<ByteRange> conditional_chains(const Document& doc,
                                          const ModuleDeclarationSyntax& module) {
    std::vector<ByteRange> out;
    int depth = 0;
    size_t begin = 0;
    for (auto it = module.tokens_begin(); it != module.tokens_end(); ++it) {
        for (const auto& trivia : (*it).trivia()) {
            if (trivia.kind != parsing::TriviaKind::Directive)
                continue;
            const auto* directive = trivia.syntax();
            const auto location = directive->getFirstToken().location();
            if (location.buffer() != doc.buffer)
                continue;
            if (directive->kind == SyntaxKind::IfDefDirective ||
                directive->kind == SyntaxKind::IfNDefDirective) {
                if (depth++ == 0)
                    begin = location.offset();
            } else if (directive->kind == SyntaxKind::EndIfDirective && depth > 0 && --depth == 0) {
                out.push_back({begin, location.offset() + std::string_view("`endif").size()});
            }
        }
    }
    if (depth > 0)
        out.push_back({begin, doc.text.size()});
    return out;
}

Edit declare(const Document& doc, const ModuleDeclarationSyntax& module,
             const std::function<bool(const MemberSyntax&)>& uses,
             const std::vector<std::string>& lines) {
    const auto chains = conditional_chains(doc, module);
    struct Place {
        size_t at;
        std::string indent;
    };
    Place place{doc.typed(module.header->semi).end, {}};
    if (!module.members.empty())
        if (const auto first = doc.find(*module.members[0]); first && doc.starts_line(first->begin))
            place.indent = doc.indent_at(first->begin);

    // Below the declaration last seen, or below the `ifdef chain that is in:
    // a place only once what follows starts behind it.
    std::optional<Place> next;
    const auto reach = [&](size_t begin) {
        if (next && next->at <= begin) {
            place = std::move(*next);
            next.reset();
        }
    };
    bool used = false;
    for (const auto* member : module.members) {
        const auto range = doc.find(*member);
        if (range)
            reach(range->begin);
        if ((used = uses(*member)))
            break;
        if (!range || !is_declaration(*member))
            continue;
        next = Place{range->end, doc.indent_at(range->begin)};
        for (const auto& chain : chains)
            if (chain.contains(range->begin))
                next->at = chain.end;
    }
    if (!used && !module.endmodule.isMissing())
        reach(doc.typed(module.endmodule).begin);
    return insert_lines_after(doc, place.at, lines, place.indent);
}

} // namespace syntax_edit
