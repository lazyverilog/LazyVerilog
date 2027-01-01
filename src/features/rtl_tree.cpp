#include "rtl_tree.hpp"

#include "../design_units.hpp"
#include "../dynamic_file_index.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace {

constexpr size_t kMaxRtlTreeDepth = 256;

/// The instances of the design the file of @p state is of, by what they are of or in.
/// Which module a name means is DesignUnits' to say: another project may have the name.
class RtlHierarchy {
  public:
    enum class Direction { Down, Up };

    RtlHierarchy(const Analyzer& analyzer, std::shared_ptr<const DocumentState> state,
                 Direction direction)
        : units_(analyzer, std::move(state)), files_(units_.files()), direction_(direction) {
        for (const auto& file : files_)
            for (const auto& entry : file.index->instances)
                if (!entry.parent_module.empty())
                    by_name_[near_end(entry)].push_back({&entry, &file});
    }

    RtlTreeNode tree(const std::string& root) { return node(root, units_.find(root), 0); }

  private:
    struct Instance {
        const InstanceEntry* entry;
        const DesignUnits::File* file; ///< that writes it
    };

    const std::string& near_end(const InstanceEntry& entry) const {
        return direction_ == Direction::Down ? entry.parent_module : entry.module_name;
    }
    const std::string& far_end(const InstanceEntry& entry) const {
        return direction_ == Direction::Down ? entry.module_name : entry.parent_module;
    }

    RtlTreeNode node(const std::string& name, const DesignUnits::Unit* unit, size_t depth) {
        RtlTreeNode node;
        node.name = name;
        if (!unit)
            return node;
        node.file = unit->written_in(unit->module->file_id);
        node.line = unit->module->line;
        node.col = unit->module->col;
        node.recursive = above_.contains(unit->module);
        if (node.recursive)
            return node;
        if (depth >= kMaxRtlTreeDepth) {
            node.truncated = true;
            return node;
        }
        const auto instances = by_name_.find(name);
        if (instances == by_name_.end())
            return node;

        above_.insert(unit->module);
        for (const auto& [entry, file] : instances->second) {
            const auto* near = units_.find(name, *file);
            if (!near || near->module != unit->module)
                continue; // of another module of that name
            const auto& next = far_end(*entry);
            const auto* far = units_.find(next, *file);
            if (direction_ == Direction::Down && far && far->module == unit->module)
                continue;
            auto child = this->node(next, far, depth + 1);
            child.inst = entry->instance_name;
            if (direction_ == Direction::Up && child.file.empty())
                child.file = file->written_in(entry->file_id);
            node.children.push_back(std::move(child));
        }
        above_.erase(unit->module);
        return node;
    }

    DesignUnits units_;
    std::vector<DesignUnits::File> files_;
    Direction direction_;
    std::unordered_map<std::string, std::vector<Instance>> by_name_;
    std::unordered_set<const ModuleEntry*> above_; ///< those the node being built is under
};

std::optional<RtlTreeNode> rtl_tree(const Analyzer& analyzer, const std::string& uri,
                                    RtlHierarchy::Direction direction) {
    auto state = analyzer.get_state(uri);
    if (!state || !state->tree)
        return std::nullopt;
    const auto& modules = get_structural_index(*state).modules;
    if (modules.empty())
        return std::nullopt;
    // The first in the text; one whose line is not known comes last.
    const auto root = std::ranges::min_element(modules, {}, [](const ModuleEntry& module) {
        return std::pair(module.line <= 0, module.line);
    });
    return RtlHierarchy(analyzer, std::move(state), direction).tree(root->name);
}

} // namespace

std::optional<RtlTreeNode> provide_rtl_tree(const Analyzer& analyzer, const std::string& uri) {
    return rtl_tree(analyzer, uri, RtlHierarchy::Direction::Down);
}

std::optional<RtlTreeNode> provide_rtl_tree_reverse(const Analyzer& analyzer,
                                                    const std::string& uri) {
    return rtl_tree(analyzer, uri, RtlHierarchy::Direction::Up);
}
