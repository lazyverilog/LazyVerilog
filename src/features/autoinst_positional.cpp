#include "../analyzer.hpp"
#include "../port_order.hpp"
#include "autoinst.hpp"
#include "instance_edit.hpp"

#include <algorithm>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>

using namespace slang;
using namespace slang::syntax;
using namespace instance_edit;
using syntax_edit::as_expression;

namespace {

std::string in_quotes(std::string_view name) { return "'" + std::string(name) + "'"; }

/// Connects a port the instance does not mention to the signal of its name.
Item fill(const PortSlot& slot, size_t index) {
    if (slot.name.empty())
        throw Refusal{"port " + std::to_string(index + 1) + " of the module has no name"};
    return {.value = as_expression(slot.name)};
}

std::vector<Item> place_ordered(std::vector<Connection> items,
                                    const std::vector<PortSlot>& slots) {
    std::vector<Item> out;
    // `(a, b, )` with a port still to come is a list being typed.  With every
    // port written, the blank is the last one, left open on purpose.
    if (!items.empty() && items.back().kind == Connection::Kind::Blank &&
        items.size() != slots.size()) {
        auto tail = std::move(items.back().after);
        items.pop_back();
        append(items.back().after, std::move(tail));
    }
    if (items.size() > slots.size())
        throw Refusal{"it has " + std::to_string(items.size()) + " connections, the module has " +
                      std::to_string(slots.size()) + " ports"};
    for (auto& item : items)
        out.push_back({std::move(item.value), std::move(item.before), std::move(item.after)});
    for (size_t i = out.size(); i < slots.size(); ++i)
        out.push_back(fill(slots[i], i));
    return out;
}

std::vector<Item> place_named(ConnectionList& list, const std::vector<PortSlot>& slots) {
    std::unordered_map<std::string_view, size_t> slot_of;
    for (size_t i = 0; i < slots.size(); ++i)
        if (!slots[i].name.empty())
            slot_of.emplace(bare_port_name(slots[i].name), i);

    std::vector<std::optional<Item>> placed(slots.size());
    bool wildcard = false;
    auto* loose = &list.head; // where a comment of no connection goes
    for (auto& item : list.items) {
        if (item.kind == Connection::Kind::Wildcard || item.kind == Connection::Kind::Blank) {
            wildcard = wildcard || item.kind == Connection::Kind::Wildcard;
            append(*loose, std::move(item.before));
            append(*loose, std::move(item.after));
            continue;
        }
        const auto it = slot_of.find(item.name);
        if (it == slot_of.end())
            throw Refusal{"the module has no port " + in_quotes(item.name)};
        auto& position = placed[it->second];
        if (position)
            throw Refusal{"port " + in_quotes(item.name) + " is connected twice"};
        if (item.kind == Connection::Kind::NamedOpen && slots[it->second].has_default)
            throw Refusal{"'." + item.name +
                          "()' leaves the port open, a blank position would give it its default"};
        position = Item{std::move(item.value), std::move(item.before), std::move(item.after)};
        loose = &position->after;
    }

    std::vector<Item> out;
    for (size_t i = 0; i < slots.size(); ++i) {
        if (wildcard && !placed[i] && slots[i].has_default)
            throw Refusal{"'.*' may leave port " + in_quotes(slots[i].name) + " at its default"};
        out.push_back(placed[i] ? std::move(*placed[i]) : fill(slots[i], i));
    }
    return out;
}

// ── The module ───────────────────────────────────────────────────────────────

struct Declaration {
    PortOrder order;
    std::string path;
};

std::vector<Declaration> find_declarations(const DocumentState& state, const std::string& module,
                                           std::span<const OpenIndexShard> opened_shards,
                                           const ProjectIndexSnapshot* project_index,
                                           const ProjectOfPath& project_of) {
    std::vector<Declaration> out;
    bool declared = false; // and not only in a branch that was not taken
    const auto add_order = [&](const PortOrder& order, const std::string& path) {
        out.push_back({order, path});
        declared = true;
    };
    const auto add_skipped = [&](const std::string& path) {
        out.push_back({{PortOrderStatus::ConditionalModule, {}}, path});
    };

    const PortOrderReader reader(*state.tree);
    auto visitor = makeSyntaxVisitor([&](auto& self, const ModuleDeclarationSyntax& node) {
        if (node.header->name.valueText() == module)
            add_order(reader.read(node), state.normalized_path);
        self.visitDefault(node);
    });
    state.tree->root().visit(visitor);
    for (const auto& skipped : reader.skipped_modules())
        if (skipped.name == module)
            add_skipped(state.normalized_path);

    const auto add = [&](const SyntaxIndex& index, const std::string& path) {
        for (const auto& entry : index.modules)
            if (entry.name == module)
                add_order(entry.port_order, path);
    };
    // An open buffer answers for its file; the file's shard may be older.
    std::unordered_set<std::string_view> open{state.normalized_path};
    for (const auto& shard : opened_shards) {
        if (!shard.state || !shard.index)
            continue;
        open.insert(shard.state->normalized_path);
        add(*shard.index, shard.state->normalized_path);
        for (const auto& skipped : shard.index->skipped_modules)
            if (skipped.name == module)
                add_skipped(shard.state->normalized_path);
    }
    if (project_index) {
        const auto add_ref = [&](const ProjectIndexModuleRef& ref) {
            const auto& path = project_index->module_path(ref);
            if (ref.shard && !open.contains(path))
                add(*ref.shard, path);
        };
        const auto others = project_index->module_duplicates.find(module);
        if (others != project_index->module_duplicates.end()) {
            for (const auto& ref : others->second)
                add_ref(ref);
        } else if (const auto it = project_index->module_by_name.find(module);
                   it != project_index->module_by_name.end()) {
            add_ref(it->second);
        }
        if (const auto it = project_index->skipped_module_paths.find(module);
            it != project_index->skipped_module_paths.end())
            for (const auto& path : it->second)
                if (!open.contains(path))
                    add_skipped(path);
    }
    if (!declared)
        return {};

    // Another project's module of the same name is another module.  As for
    // references, a file in no project may be meant, and so may every one of
    // them when this project declares none.
    const auto asking = project_of(state.normalized_path);
    if (!asking.empty()) {
        const auto foreign = std::stable_partition(out.begin(), out.end(), [&](const auto& d) {
            const auto project = project_of(d.path);
            return project.empty() || project == asking;
        });
        if (foreign != out.begin())
            out.erase(foreign, out.end());
    }
    return out;
}

std::string file_name(const std::string& path) {
    return std::filesystem::path(path).filename().string();
}

/// The one port list every declaration agrees on.
const std::vector<PortSlot>& agreed_slots(const std::vector<Declaration>& declarations) {
    for (const auto& declaration : declarations) {
        const auto in = " (" + file_name(declaration.path) + ")";
        switch (declaration.order.status) {
            case PortOrderStatus::Known:
                break;
            case PortOrderStatus::ConditionalPorts:
                throw Refusal{"its port list depends on an `ifdef" + in};
            case PortOrderStatus::ConditionalModule:
                throw Refusal{"an `ifdef selects between declarations of it" + in};
            case PortOrderStatus::IncludedPorts:
                throw Refusal{"its port list includes another file" + in};
            case PortOrderStatus::MacroPorts:
                throw Refusal{"a macro writes part of its port list" + in};
            case PortOrderStatus::PragmaPorts:
                throw Refusal{"its port list has a translate_off or translate_on comment" + in};
            case PortOrderStatus::NotListed:
                throw Refusal{"its header does not list every port" + in};
            case PortOrderStatus::Duplicate:
                throw Refusal{"its header lists a port twice" + in};
            default:
                throw Refusal{"its header has a syntax error or an unknown macro" + in};
        }
    }
    const auto& first = declarations.front();
    for (const auto& other : declarations) {
        if (other.order == first.order)
            continue;
        const bool same_name = file_name(first.path) == file_name(other.path);
        throw Refusal{"it is declared with different ports in " +
                      (same_name ? first.path : file_name(first.path)) + " and " +
                      (same_name ? other.path : file_name(other.path))};
    }
    return first.order.slots;
}

} // namespace

std::optional<AutoinstEdit> autoinst_positional(const DocumentState& state, int line, int col,
                                                std::span<const OpenIndexShard> opened_shards,
                                                const ProjectIndexSnapshot* project_index,
                                                const ProjectOfPath& project_of) {
    const auto doc = Document::of(state);
    const auto selection = doc ? instance_at(*doc, *state.tree, line, col) : std::nullopt;
    if (!selection)
        return std::nullopt;
    const auto declarations = find_declarations(state, selection->module_name, opened_shards,
                                                project_index, project_of);
    if (declarations.empty())
        return std::nullopt;

    AutoinstEdit result{.module_name = selection->module_name};
    try {
        const auto& slots = agreed_slots(declarations);
        if (slots.empty())
            return std::nullopt;
        if (!selection->target)
            throw Refusal{kSeveralInstances};
        check_instance(*doc, *state.tree, *selection->target);
        auto list = read_connections(*doc, *selection->target->instance);
        const bool ordered =
            is_positional(list) || std::ranges::all_of(list.items, [](const auto& item) {
                return item.kind == Connection::Kind::Blank;
            });
        const auto items =
            ordered ? place_ordered(std::move(list.items), slots) : place_named(list, slots);
        result.edit = replace_connections(*doc, *selection->target, render(list.head, items));
    } catch (Refusal& refusal) {
        result.refusal = std::move(refusal.reason);
    }
    return result;
}
