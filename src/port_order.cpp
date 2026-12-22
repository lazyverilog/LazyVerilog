#include "port_order.hpp"

#include <slang/diagnostics/Diagnostics.h>
#include <slang/parsing/Token.h>
#include <slang/parsing/TokenKind.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/text/SourceManager.h>

#include <utility>

using namespace slang;
using namespace slang::syntax;
using slang::parsing::Token;
using slang::parsing::TokenKind;
using slang::parsing::TriviaKind;

namespace {

/// The tokens an `ifdef family directive skipped, or null for another directive.
const TokenList* disabled_tokens(const SyntaxNode& directive) {
    if (const auto* conditional = directive.as_if<ConditionalBranchDirectiveSyntax>())
        return &conditional->disabledTokens;
    if (const auto* unconditional = directive.as_if<UnconditionalBranchDirectiveSyntax>())
        return &unconditional->disabledTokens;
    return nullptr;
}

template <typename Fn> void for_each_directive(const Token& token, Fn&& fn) {
    if (!token)
        return;
    const auto trivia = token.trivia();
    for (const auto& piece : trivia)
        if (piece.kind == TriviaKind::Directive && piece.syntax())
            fn(*piece.syntax());
}

/// The names a non-ANSI header entry connects to inside the module.
void add_internal_names(const PortExpressionSyntax* expr,
                        std::unordered_set<std::string_view>& names) {
    if (!expr)
        return;
    if (const auto* reference = expr->as_if<PortReferenceSyntax>()) {
        names.insert(reference->name.valueText());
    } else if (const auto* concat = expr->as_if<PortConcatenationSyntax>()) {
        for (const auto* reference : concat->references)
            names.insert(reference->name.valueText());
    }
}

/// Fills @p slots and the internal @p names from the header; false for a list
/// that does not write its ports out (`(.*)`).
bool read_header_ports(const PortListSyntax& list, std::vector<PortSlot>& slots,
                       std::unordered_set<std::string_view>& names) {
    const auto add = [&](const Token& name, bool has_default) {
        slots.push_back({std::string(name.rawText()), has_default});
        names.insert(name.valueText());
    };
    if (const auto* ansi = list.as_if<AnsiPortListSyntax>()) {
        for (const auto* port : ansi->ports) {
            if (const auto* implicit = port->as_if<ImplicitAnsiPortSyntax>())
                add(implicit->declarator->name, implicit->declarator->initializer != nullptr);
            else if (const auto* explicit_port = port->as_if<ExplicitAnsiPortSyntax>())
                add(explicit_port->name, false);
            else
                return false;
        }
        return true;
    }
    if (const auto* non_ansi = list.as_if<NonAnsiPortListSyntax>()) {
        for (const auto* port : non_ansi->ports) {
            PortSlot slot; // no name: `a[3:0]`, `{a, b}` and an empty entry
            if (const auto* explicit_port = port->as_if<ExplicitNonAnsiPortSyntax>()) {
                slot.name = explicit_port->name.rawText();
                add_internal_names(explicit_port->expr, names);
            } else if (const auto* implicit = port->as_if<ImplicitNonAnsiPortSyntax>()) {
                const auto* reference = implicit->expr->as_if<PortReferenceSyntax>();
                if (reference && !reference->select)
                    slot.name = reference->name.rawText();
                add_internal_names(implicit->expr, names);
            }
            slots.push_back(std::move(slot));
        }
        return true;
    }
    return false;
}

} // namespace

std::optional<size_t> offset_in_buffer(const SourceManager& sm, SourceLocation location,
                                       BufferID buffer) {
    while (location.valid()) {
        if (location.buffer() != buffer)
            location = sm.getFullyExpandedLoc(location);
        if (location.buffer() == buffer)
            return location.offset();
        location = sm.getIncludedFrom(location.buffer());
    }
    return std::nullopt;
}

bool follows_conditional_directive(const Token& token) {
    bool found = false;
    for_each_directive(token, [&](const SyntaxNode& directive) {
        found = found || disabled_tokens(directive) != nullptr;
    });
    return found;
}

std::vector<SourceLocation> parse_error_locations(const SyntaxTree& tree) {
    std::vector<SourceLocation> out;
    // slang has no const accessor; this only reads.
    for (const auto& diagnostic : const_cast<SyntaxTree&>(tree).diagnostics())
        if (diagnostic.isError())
            out.push_back(tree.sourceManager().getFullyExpandedLoc(diagnostic.location));
    return out;
}

PortOrderReader::PortOrderReader(const SyntaxTree& tree)
    : sm_(tree.sourceManager()), errors_(parse_error_locations(tree)) {
    if (const auto* unit = tree.root().as_if<CompilationUnitSyntax>()) {
        for (const auto* member : unit->members)
            note_disabled_modules(*member);
        note_disabled_modules(unit->endOfFile);
    } else if (const auto* member = tree.root().as_if<MemberSyntax>()) {
        // A file of one member has that as its root, and its end only here.
        note_disabled_modules(*member);
        note_disabled_modules(tree.getMetadata().eofToken);
    }
}

void PortOrderReader::note_disabled_modules(const MemberSyntax& member) {
    // A skipped branch is trivia of the token after it: the first one of a
    // member, or the one that ends the scope.  A body's first token also has
    // the branches that hold headers only.
    note_disabled_modules(member.getFirstToken());
    if (const auto* module = member.as_if<ModuleDeclarationSyntax>()) {
        for (const auto* inner : module->members)
            note_disabled_modules(*inner);
        note_disabled_modules(module->endmodule);
    }
}

void PortOrderReader::note_disabled_modules(const Token& token) {
    for_each_directive(token, [&](const SyntaxNode& directive) {
        const auto* tokens = disabled_tokens(directive);
        if (!tokens)
            return;
        bool after_keyword = false;
        bool after_virtual = false; // `virtual interface bus_if vif;`
        for (const auto& skipped : *tokens) {
            if (std::exchange(after_virtual, skipped.kind == TokenKind::VirtualKeyword))
                continue;
            switch (skipped.kind) {
                case TokenKind::ModuleKeyword:
                case TokenKind::MacromoduleKeyword:
                case TokenKind::InterfaceKeyword:
                case TokenKind::ProgramKeyword:
                    after_keyword = true;
                    continue;
                case TokenKind::AutomaticKeyword:
                case TokenKind::StaticKeyword:
                    continue;
                case TokenKind::Identifier:
                    if (after_keyword)
                        disabled_modules_.insert(skipped.valueText());
                    break;
                default:
                    break;
            }
            after_keyword = false;
        }
    });
}

PortOrder PortOrderReader::read(const ModuleDeclarationSyntax& module) const {
    const auto& header = *module.header;
    PortOrder order;
    const auto fail = [&](PortOrderStatus status) {
        order.status = status;
        order.slots.clear();
        return order;
    };

    if (disabled_modules_.contains(header.name.valueText()))
        return fail(PortOrderStatus::ConditionalModule);

    bool conditional = false;
    bool included = false;
    const auto look = [&](const Token& token) {
        conditional = conditional || follows_conditional_directive(token);
        for_each_directive(token, [&](const SyntaxNode& directive) {
            included = included || directive.kind == SyntaxKind::IncludeDirective;
        });
    };
    look(header.semi);
    if (header.ports)
        for (auto it = header.ports->tokens_begin(); it != header.ports->tokens_end(); ++it)
            look(*it);
    if (conditional)
        return fail(PortOrderStatus::ConditionalPorts);
    // The parse may have been served the header's directives alone, and says
    // nothing about the ports that leaves out.
    if (included)
        return fail(PortOrderStatus::IncludedPorts);

    // From the end of the name or parameter list to the `;`: an unknown macro
    // there is an error and leaves its ports out of the tree.
    const Token before = header.parameters ? header.parameters->getLastToken() : header.name;
    const auto buffer = sm_.getFullyExpandedLoc(before.location()).buffer();
    const auto begin = offset_in_buffer(sm_, before.location(), buffer);
    const auto end = offset_in_buffer(sm_, header.semi.location(), buffer);
    if (header.semi.isMissing() || !begin || !end)
        return fail(PortOrderStatus::Broken);
    for (const auto error : errors_) {
        const auto at = offset_in_buffer(sm_, error, buffer);
        if (at && *begin <= *at && *at <= *end)
            return fail(PortOrderStatus::Broken);
    }

    std::unordered_set<std::string_view> internal;
    if (header.ports && !read_header_ports(*header.ports, order.slots, internal))
        return fail(PortOrderStatus::NotListed);

    // `module m(); input a;`: `a` is a port the header gives no place to.
    for (const auto* member : module.members) {
        const auto* declaration = member->as_if<PortDeclarationSyntax>();
        if (!declaration)
            continue;
        for (const auto* declarator : declaration->declarators)
            if (!internal.contains(declarator->name.valueText()))
                return fail(PortOrderStatus::NotListed);
    }

    std::unordered_set<std::string_view> seen;
    for (const auto& slot : order.slots)
        if (!slot.name.empty() && !seen.insert(bare_port_name(slot.name)).second)
            return fail(PortOrderStatus::Duplicate);

    order.status = PortOrderStatus::Known;
    return order;
}
