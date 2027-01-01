#include "autoarg.hpp"
#include "../port_order.hpp"
#include "instance_edit.hpp"

#include <algorithm>
#include <unordered_map>

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>

using namespace slang;
using namespace slang::syntax;
using namespace instance_edit;

namespace {

/// The names @p module declares as ports in its body, in order.
std::vector<std::string> declared_ports(const ModuleDeclarationSyntax& module) {
    std::vector<std::string> names;
    for (const auto* member : module.members)
        if (const auto* declaration = member->as_if<PortDeclarationSyntax>())
            for (const auto* declarator : declaration->declarators)
                if (std::string name(declarator->name.valueText());
                    !name.empty() && !std::ranges::count(names, name))
                    names.push_back(std::move(name));
    return names;
}

/// The ports @p list has now; nullopt when one is more than a name.
std::optional<std::vector<std::string>> listed_ports(const PortListSyntax& list) {
    std::vector<std::string> names;
    const auto* ports = list.as_if<NonAnsiPortListSyntax>();
    if (!ports)
        return names; // `()`
    for (const auto* port : ports->ports) {
        if (port->kind == SyntaxKind::EmptyNonAnsiPort)
            continue;
        const auto* implicit = port->as_if<ImplicitNonAnsiPortSyntax>();
        const auto* name = implicit ? implicit->expr->as_if<PortReferenceSyntax>() : nullptr;
        if (!name || name->select)
            return std::nullopt;
        names.emplace_back(name->name.valueText());
    }
    return names;
}

/// Refuses a module whose ports are not the same in every build, or not all read.
void check_ports(const Document& doc, const SyntaxTree& tree, const ModuleDeclarationSyntax& module) {
    const Refusal conditional{"an `ifdef selects some of its ports"};
    const auto chains = syntax_edit::conditional_chains(doc, module);
    const auto end = doc.typed(module.header->semi).end;
    for (const auto& chain : chains)
        if (chain.begin < end)
            throw conditional;
    for (const auto* member : module.members)
        if (const auto at = member->kind == SyntaxKind::PortDeclaration ? doc.find(*member)
                                                                        : std::nullopt)
            for (const auto& chain : chains)
                if (chain.contains(at->begin))
                    throw conditional;
    for (auto it = module.tokens_begin(); it != module.tokens_end(); ++it)
        if (skips_port_declaration(*it))
            throw conditional;

    const auto whole = doc.find(module);
    for (const auto error : parse_error_locations(tree)) {
        const auto at = offset_in_buffer(doc.sm, error, doc.buffer);
        if (at && whole && whole->contains(*at))
            throw Refusal{"it has a syntax error or an unknown macro"};
    }
}

/// The items to list for @p names: each with the comments it had in @p list.
/// Those of a port that is gone stay with the one before it.
std::vector<Item> place(ConnectionList& list, const std::vector<std::string>& names) {
    std::vector<Item> items;
    std::unordered_map<std::string_view, size_t> index_of;
    for (const auto& name : names) {
        index_of.emplace(name, items.size());
        items.push_back({.value = syntax_edit::written_name(name)});
    }
    auto* loose = &list.head;
    for (auto& port : list.items) {
        if (const auto it = index_of.find(port.name); it != index_of.end()) {
            append(items[it->second].before, std::move(port.before));
            loose = &items[it->second].after;
        } else {
            append(*loose, std::move(port.before));
        }
        append(*loose, std::move(port.after));
    }
    return items;
}

std::optional<AutoargEdit> autoarg(const Document& doc, const SyntaxTree& tree,
                                   const ModuleDeclarationSyntax& module,
                                   const FormatOptions& format) {
    const auto& header = *module.header;
    const auto names = declared_ports(module);
    if (!header.ports || names.empty())
        return std::nullopt;
    if (const auto* ansi = header.ports->as_if<AnsiPortListSyntax>(); ansi && !ansi->ports.empty())
        return std::nullopt;
    const auto listed = listed_ports(*header.ports);
    if (listed == names)
        return std::nullopt;

    AutoargEdit result{.module_name = std::string(header.name.valueText())};
    try {
        if (!listed)
            throw Refusal{"its port list has more than names"};
        check_ports(doc, tree, module);
        auto list = read_port_names(doc, *header.ports);
        const auto items = place(list, names);
        const auto begin = doc.typed(header.moduleKeyword).begin;
        const auto end = doc.typed(header.semi).end;
        const auto open = doc.typed(header.ports->getFirstToken()).begin;
        const auto close = doc.typed(header.ports->getLastToken()).end;
        // The whole header, for the formatter to see what the list is of.
        auto text = doc.slice({begin, open}) + render(list.head, items) + doc.slice({close, end});
        std::erase(text, '\r');
        result.edit = syntax_edit::formatted(doc.text, {{begin, end}, std::move(text)}, format);
    } catch (Refusal& refusal) {
        result.refusal = std::move(refusal.reason);
    }
    return result;
}

} // namespace

std::optional<AutoargEdit> autoarg_at(const DocumentState& state, int line, int col,
                                      const FormatOptions& format) {
    const auto doc = Document::of(state);
    const auto* module = doc ? syntax_edit::module_at(*doc, state.tree->root(), line, col) : nullptr;
    return module ? autoarg(*doc, *state.tree, *module, format) : std::nullopt;
}

std::vector<syntax_edit::Edit> autoarg_all_modules(const DocumentState& state,
                                                   const FormatOptions& format) {
    std::vector<syntax_edit::Edit> edits;
    const auto doc = Document::of(state);
    if (!doc)
        return edits;
    auto visitor = makeSyntaxVisitor([&](auto& self, const ModuleDeclarationSyntax& node) {
        if (auto result = autoarg(*doc, *state.tree, node, format);
            result && result->refusal.empty())
            edits.push_back(std::move(result->edit));
        self.visitDefault(node);
    });
    state.tree->root().visit(visitor);
    return edits;
}
