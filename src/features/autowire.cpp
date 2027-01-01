#include "autowire.hpp"
#include "../design_units.hpp"
#include "../port_type.hpp"
#include "../project_names.hpp"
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
    TypeText type;
    std::string unpacked;
    std::string module_name;
};

// ── The missing signals ──────────────────────────────────────────────────────

/// A signal the module drives, and where.
struct Driven {
    SignalDecl decl;
    slang::parsing::Token name;
};

/// The declaration of a signal connected to @p port_name of the @p unit called
/// @p module_name.  Nullopt when that port does not drive it.
static std::optional<SignalDecl> driven_by_port(const DesignUnits::Unit* unit,
                                                const OutsideInstance* outside,
                                                const std::string& module_name,
                                                const std::string& port_name) {
    SignalDecl decl{{}, {"logic", ""}, "", module_name};
    if (!unit)
        return decl;
    const auto it = unit->module->port_by_name.find(port_name);
    if (it == unit->module->port_by_name.end())
        return decl;
    const auto& port = unit->module->ports[it->second];
    if (!port.direction.empty() && port.direction != "output" && port.direction != "inout")
        return std::nullopt;
    auto signal = (*outside)({port.signal_type, port.unpacked_dimensions});
    decl.unpacked = std::move(signal.unpacked);
    if (!signal.type.empty())
        decl.type = std::move(signal.type);
    return decl;
}

static std::vector<SignalDecl> missing_signals(const DocumentState& state, const Document& doc,
                                               const ModuleDeclarationSyntax& module,
                                               DesignUnits& units) {
    std::vector<Driven> instances, assigns, combs;
    const auto assigned = [](std::vector<Driven>& to, const ExpressionSyntax& node,
                             const char* group) {
        if (node.kind == SyntaxKind::AssignmentExpression)
            if (const auto name = plain_name(node.as<BinaryExpressionSyntax>().left))
                to.push_back({{{}, {"logic", ""}, "", group}, name});
    };
    bool in_comb = false;
    auto visitor = makeSyntaxVisitor(
        [&](auto&, const HierarchyInstantiationSyntax& node) {
            const std::string module_name(node.type.valueText());
            const auto* unit = units.find(module_name);
            std::optional<OutsideInstance> outside;
            if (unit)
                outside.emplace(*unit->module, node.parameters, doc.sm);
            for (const auto* inst : node.instances) {
                for (const auto* connection : inst->connections) {
                    const auto* named = connection->as_if<NamedPortConnectionSyntax>();
                    if (!named)
                        continue;
                    // `.b` connects the signal of that name.
                    const auto signal = named->openParen
                                            ? plain_name(connection_expression(named->expr))
                                            : named->name;
                    if (!signal)
                        continue;
                    if (auto decl = driven_by_port(unit, outside ? &*outside : nullptr, module_name,
                                                   std::string(named->name.valueText())))
                        instances.push_back({std::move(*decl), signal});
                }
            }
        },
        [&](auto&, const ContinuousAssignSyntax& node) {
            for (const auto* assignment : node.assignments)
                assigned(assigns, *assignment, "__assign__");
        },
        [&](auto& self, const ProceduralBlockSyntax& node) {
            in_comb = node.kind == SyntaxKind::AlwaysCombBlock;
            self.visitDefault(node);
            in_comb = false;
        },
        [&](auto& self, const BinaryExpressionSyntax& node) {
            if (in_comb)
                assigned(combs, node, "__always_comb__");
            self.visitDefault(node);
        },
        [&](auto& self, const ModuleDeclarationSyntax& node) {
            if (&node == &module)
                self.visitDefault(node);
        });
    module.visit(visitor);

    OwnNames own(state);
    const auto place = [&](const slang::parsing::Token& name) {
        // What an `include file writes stands where the module does.
        auto at = doc.spelled(name);
        if (!at)
            at = doc.typed(module.header->name);
        return doc.position(at->begin);
    };
    std::set<std::string> taken;
    std::vector<SignalDecl> result;
    for (auto* signals : {&instances, &assigns, &combs})
        for (auto& [decl, name] : *signals) {
            decl.name = name.valueText();
            if (decl.name.empty() || taken.contains(decl.name) ||
                own.declares(decl.name, place(name)))
                continue;
            taken.insert(decl.name);
            result.push_back(std::move(decl));
        }
    return result;
}

// ── Format declarations ───────────────────────────────────────────────────────

static std::string name_and_dimensions(const SignalDecl& s) {
    const auto name = syntax_edit::written_name(s.name);
    return s.unpacked.empty() ? name : name + " " + s.unpacked;
}

static std::string format_one_decl(const SignalDecl& s, size_t type_width, size_t packed_width) {
    const auto& [type, packed] = s.type;
    std::string line = type;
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
        type_width = std::max(type_width, s.type.name.size());
        packed_width = std::max(packed_width, s.type.packed.size());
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

std::optional<AutowireResult> autowire(const DocumentState& state, DesignUnits& units,
                                       const AutowireOptions& options, int target_line) {
    const auto doc = Document::of(state);
    const auto* module = doc ? syntax_edit::module_at(*doc, state.tree->root(), target_line) : nullptr;
    if (!module)
        return std::nullopt;
    auto signals = missing_signals(state, *doc, *module, units);
    if (signals.empty())
        return std::nullopt;
    std::set<std::string> names;
    for (const auto& signal : signals)
        names.insert(signal.name);

    AutowireResult result;
    auto lines = format_declarations(signals, options);
    lines.push_back("");
    try {
        result.edit = syntax_edit::declare(
            *doc, *module,
            [&](const MemberSyntax& member) { return syntax_edit::count_uses(member, names) > 0; },
            lines);
    } catch (const syntax_edit::Refusal& refusal) {
        throw syntax_edit::Refusal{"cannot declare signals in module '" +
                                   std::string(module->header->name.valueText()) +
                                   "': " + refusal.reason};
    }

    if (options.sort_by_name)
        std::ranges::sort(signals, {}, &SignalDecl::name);
    result.preview.push_back("Will add:");
    for (const auto& s : signals)
        result.preview.push_back("  " + s.type.text() + " " + name_and_dimensions(s) + ";");
    return result;
}
