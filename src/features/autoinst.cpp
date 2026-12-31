#include "autoinst.hpp"
#include "../design_units.hpp"
#include "../port_order.hpp"
#include "instance_edit.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

using namespace instance_edit;

namespace {

/// The ports of @p module as the code of another file writes them, in order.
std::vector<std::string> port_names(const ModuleEntry& module) {
    std::vector<std::string> names;
    std::unordered_set<std::string_view> seen;
    for (const auto& port : module.ports)
        if (!port.is_parameter() && !port.name.empty() && seen.insert(port.name).second)
            names.push_back(port.name);
    return names;
}

/// Names the connections of a positional @p list, whose order has to be known.
void name_connections(ConnectionList& list, const ModuleEntry& module) {
    if (module.port_order.status != PortOrderStatus::Known)
        throw Refusal{"its connections are positional, and the order of the module's ports is not "
                      "certain"};
    const auto& slots = module.port_order.slots;
    while (!list.items.empty() && list.items.back().kind == Connection::Kind::Blank &&
           list.items.size() > 1) {
        auto tail = std::move(list.items.back().after);
        list.items.pop_back();
        append(list.items.back().after, std::move(tail));
    }
    if (list.items.size() > slots.size())
        throw Refusal{"it has " + std::to_string(list.items.size()) +
                      " connections, the module has " + std::to_string(slots.size()) + " ports"};
    for (size_t i = 0; i < list.items.size(); ++i) {
        auto& item = list.items[i];
        const bool blank = item.kind == Connection::Kind::Blank;
        if (slots[i].name.empty())
            throw Refusal{"port " + std::to_string(i + 1) + " of the module has no name"};
        item.name = bare_port_name(slots[i].name);
        if (blank && slots[i].has_default)
            throw Refusal{"a blank position gives port '" + item.name + "' its default"};
        item.kind = blank ? Connection::Kind::NamedOpen : Connection::Kind::Named;
    }
}

/// Whether the module has the ports read here in every build.
bool all_ports_read(const ModuleEntry& module) {
    switch (module.port_order.status) {
        case PortOrderStatus::Known:
        case PortOrderStatus::NotListed:
        case PortOrderStatus::Duplicate:
            return true;
        default:
            return false;
    }
}

std::vector<Item> place(ConnectionList& list, const ModuleEntry& module) {
    const auto names = port_names(module);
    std::unordered_map<std::string_view, size_t> index_of;
    size_t width = 0;
    for (size_t i = 0; i < names.size(); ++i) {
        index_of.emplace(names[i], i);
        width = std::max(width, syntax_edit::written_name(names[i]).size());
    }

    std::vector<std::optional<Item>> placed(names.size());
    bool wildcard = false;
    auto* loose = &list.head; // where a comment of no connection goes
    for (auto& item : list.items) {
        const auto it = item.kind == Connection::Kind::Wildcard ? index_of.end()
                                                                : index_of.find(item.name);
        if (it == index_of.end()) {
            // `.*`, or a port the module does not have any more.
            if (item.kind == Connection::Kind::Wildcard)
                wildcard = true;
            else if (item.kind != Connection::Kind::Blank && !all_ports_read(module))
                throw Refusal{"the module has no port '" + item.name +
                              "' in this build, and may have it in another"};
            append(*loose, std::move(item.before));
            append(*loose, std::move(item.after));
            continue;
        }
        auto& target = placed[it->second];
        if (target)
            throw Refusal{"port '" + item.name + "' is connected twice"};
        target = Item{std::move(item.value), std::move(item.before), std::move(item.after)};
        loose = &target->after;
    }
    if (wildcard)
        for (const auto& slot : module.port_order.slots)
            if (const auto it = index_of.find(bare_port_name(slot.name));
                slot.has_default && it != index_of.end() && !placed[it->second])
                throw Refusal{"'.*' may leave port '" + std::string(it->first) +
                              "' at its default"};

    std::vector<Item> out;
    for (size_t i = 0; i < names.size(); ++i) {
        const auto name = syntax_edit::written_name(names[i]);
        // A port not mentioned gets the signal of its name.
        auto item = placed[i] ? std::move(*placed[i]) : Item{.value = name};
        item.value = "." + name + std::string(width - name.size() + 1, ' ') + "(" + item.value + ")";
        out.push_back(std::move(item));
    }
    return out;
}

} // namespace

std::optional<AutoinstEdit> autoinst_named(const DocumentState& state, int line, int col,
                                           DesignUnits& units) {
    const auto doc = Document::of(state);
    const auto selection = doc ? instance_at(*doc, *state.tree, line, col) : std::nullopt;
    const auto* unit = selection ? units.find(selection->module_name) : nullptr;
    if (!unit || port_names(*unit->module).empty())
        return std::nullopt;

    AutoinstEdit result{.module_name = selection->module_name};
    try {
        if (!selection->target)
            throw Refusal{kSeveralInstances};
        check_instance(*doc, *state.tree, *selection->target);
        auto list = read_connections(*doc, *selection->target->instance);
        if (is_positional(list))
            name_connections(list, *unit->module);
        const auto items = place(list, *unit->module);
        result.edit = replace_connections(*doc, *selection->target, render(list.head, items));
    } catch (Refusal& refusal) {
        result.refusal = std::move(refusal.reason);
    }
    return result;
}
