#include "autowire.hpp"
#include "../design_units.hpp"
#include "../lsp_position.hpp"
#include "../syntax_index_shared.hpp"
#include <algorithm>
#include <set>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>

using namespace slang;
using namespace slang::syntax;
using syntax_edit::ByteRange;
using syntax_edit::Document;

struct SignalDecl {
    std::string name;
    std::string type;
    std::string unpacked;
    std::string module_name;
};

// ── The missing signals ──────────────────────────────────────────────────────

/// The innermost module on @p line, the first one of the file when negative.
static const ModuleDeclarationSyntax* module_at(const Document& doc, const SyntaxNode& root,
                                                int line) {
    const ByteRange lines{lsp_position_to_byte_offset(doc.text, std::max(line, 0), 0),
                          lsp_position_to_byte_offset(doc.text, std::max(line, 0) + 1, 0)};
    const ModuleDeclarationSyntax* found = nullptr;
    auto visitor = makeSyntaxVisitor([&](auto& self, const ModuleDeclarationSyntax& node) {
        const auto range = line < 0 ? std::nullopt : doc.find(node);
        if (line < 0 ? !found : range && range->overlaps(lines)) {
            found = &node;
            self.visitDefault(node);
        }
    });
    root.visit(visitor);
    return found;
}

/// The declaration of @p signal, connected to @p port_name of @p module_name.
/// Nullopt when that port does not drive it.
static std::optional<SignalDecl> driven_by_port(DesignUnits& units, const std::string& module_name,
                                                const std::string& port_name, std::string signal) {
    SignalDecl decl{std::move(signal), "logic", "", module_name};
    const auto* unit = units.find(module_name);
    if (!unit)
        return decl;
    const auto it = unit->module->port_by_name.find(port_name);
    if (it == unit->module->port_by_name.end())
        return decl;
    const auto& port = unit->module->ports[it->second];
    if (!port.direction.empty() && port.direction != "output" && port.direction != "inout")
        return std::nullopt;
    decl.unpacked = port.unpacked_dimensions;
    // `reg` is the older word for the same type.
    const auto& type = port.signal_decl_type;
    if (type.starts_with("reg "))
        decl.type = "logic" + type.substr(3);
    else if (!type.empty() && type != "reg")
        decl.type = type;
    return decl;
}

static std::vector<SignalDecl> missing_signals(const ModuleDeclarationSyntax& module,
                                               DesignUnits& units) {
    std::vector<SignalDecl> instances, assigns, combs;
    const auto target = [](const ExpressionSyntax& node) {
        return node.kind == SyntaxKind::AssignmentExpression
                   ? simple_identifier_from_expr(node.as<BinaryExpressionSyntax>().left)
                   : std::string{};
    };
    bool in_comb = false;
    auto visitor = makeSyntaxVisitor(
        [&](auto&, const HierarchyInstantiationSyntax& node) {
            const std::string module_name(node.type.valueText());
            for (const auto* inst : node.instances) {
                for (const auto* connection : inst->connections) {
                    const auto* named = connection->as_if<NamedPortConnectionSyntax>();
                    if (!named)
                        continue;
                    const std::string port(named->name.valueText());
                    // `.b` connects the signal of that name.
                    auto signal = named->openParen ? simple_identifier_from_expr(named->expr) : port;
                    if (signal.empty())
                        continue;
                    if (auto decl = driven_by_port(units, module_name, port, std::move(signal)))
                        instances.push_back(std::move(*decl));
                }
            }
        },
        [&](auto&, const ContinuousAssignSyntax& node) {
            for (const auto* assignment : node.assignments)
                assigns.push_back({target(*assignment), "logic", "", "__assign__"});
        },
        [&](auto& self, const ProceduralBlockSyntax& node) {
            in_comb = node.kind == SyntaxKind::AlwaysCombBlock;
            self.visitDefault(node);
            in_comb = false;
        },
        [&](auto& self, const BinaryExpressionSyntax& node) {
            if (in_comb)
                combs.push_back({target(node), "logic", "", "__always_comb__"});
            self.visitDefault(node);
        },
        [&](auto& self, const ModuleDeclarationSyntax& node) {
            if (&node == &module)
                self.visitDefault(node);
        });
    module.visit(visitor);

    auto known = syntax_edit::declared_names(module);
    std::vector<SignalDecl> result;
    for (auto* signals : {&instances, &assigns, &combs})
        for (auto& signal : *signals)
            if (!signal.name.empty() && known.insert(signal.name).second)
                result.push_back(std::move(signal));
    return result;
}

// ── Format declarations ───────────────────────────────────────────────────────

/// `logic [7:0]` as `logic` and `[7:0]`, which are columns of their own.
static std::pair<std::string_view, std::string_view> split_packed(std::string_view type) {
    size_t start = type.size();
    for (size_t end = start; end > 0 && type[end - 1] == ']';) {
        int depth = 0;
        size_t at = end;
        while (at > 0) {
            --at;
            depth += type[at] == ']' ? 1 : type[at] == '[' ? -1 : 0;
            if (depth == 0)
                break;
        }
        if (depth != 0)
            break;
        start = at;
        end = at;
        while (end > 0 && std::isspace((unsigned char)type[end - 1]))
            --end;
    }
    auto name = type.substr(0, start);
    while (!name.empty() && std::isspace((unsigned char)name.back()))
        name.remove_suffix(1);
    return {name, type.substr(start)};
}

static std::string name_and_dimensions(const SignalDecl& s) {
    const auto name = syntax_edit::written_name(s.name);
    return s.unpacked.empty() ? name : name + " " + s.unpacked;
}

static std::string format_one_decl(const SignalDecl& s, size_t type_width, size_t packed_width) {
    const auto [type, packed] = split_packed(s.type);
    std::string line(type);
    line.append(type_width - type.size() + 1, ' ');
    if (packed_width > 0) {
        line += packed;
        line.append(packed_width - packed.size() + 1, ' ');
    }
    return line + name_and_dimensions(s) + ";";
}

static std::vector<std::string> format_declarations(std::vector<SignalDecl> signals,
                                                    const AutowireOptions& options) {
    if (options.sort_by_name)
        std::ranges::sort(signals, {}, [](const SignalDecl& s) {
            return std::pair(std::string_view(s.module_name), std::string_view(s.name));
        });

    size_t type_width = 0, packed_width = 0;
    for (const auto& s : signals) {
        const auto [type, packed] = split_packed(s.type);
        type_width = std::max(type_width, type.size());
        packed_width = std::max(packed_width, packed.size());
    }

    std::vector<std::string> out;
    std::string last_module;
    for (const auto& s : signals) {
        if (options.group_by_instance && s.module_name != last_module) {
            if (!out.empty())
                out.push_back("");
            out.push_back("// " + s.module_name);
            last_module = s.module_name;
        }
        out.push_back(format_one_decl(s, type_width, packed_width));
    }
    return out;
}

// ── Main entry points ─────────────────────────────────────────────────────────

std::optional<syntax_edit::Edit> autowire_edit(const DocumentState& state, DesignUnits& units,
                                               const AutowireOptions& options, int target_line) {
    const auto doc = Document::of(state);
    const auto* module = doc ? module_at(*doc, state.tree->root(), target_line) : nullptr;
    if (!module)
        return std::nullopt;
    const auto signals = missing_signals(*module, units);
    if (signals.empty())
        return std::nullopt;
    std::set<std::string> names;
    for (const auto& signal : signals)
        names.insert(signal.name);

    auto lines = format_declarations(signals, options);
    lines.push_back("");
    return syntax_edit::declare(
        *doc, *module,
        [&](const MemberSyntax& member) { return syntax_edit::count_uses(member, names) > 0; },
        lines);
}

std::vector<std::string> autowire_preview(const DocumentState& state, DesignUnits& units,
                                          const AutowireOptions& options, int target_line) {
    const auto doc = Document::of(state);
    const auto* module = doc ? module_at(*doc, state.tree->root(), target_line) : nullptr;
    auto signals = module ? missing_signals(*module, units) : std::vector<SignalDecl>{};
    if (signals.empty())
        return {};
    if (options.sort_by_name)
        std::ranges::sort(signals, {}, &SignalDecl::name);
    std::vector<std::string> out{"Will add:"};
    for (const auto& s : signals)
        out.push_back("  " + s.type + " " + name_and_dimensions(s) + ";");
    return out;
}
