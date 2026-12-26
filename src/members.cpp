// What can be written after a dot or a `::`, for completion.
// The resolver decides; see docs/dev/name-resolution.md.

#include "dynamic_file_index.hpp"
#include "project_names.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace {

/// The types of what a file declares, as written, by the place of the name.
using Details = std::map<std::pair<int, int>, std::string>;

Details details_of(const SyntaxIndex& index, const std::string& uri) {
    Details result;
    const auto add = [&](const auto& entry, const std::string& text) {
        if (text.empty())
            return;
        if (const auto at = index.source_uri(entry.file_id); at.empty() || at == uri)
            result.emplace(std::pair{entry.line, entry.col}, text);
    };
    for (const auto& cls : index.classes) {
        for (const auto& field : cls.fields)
            add(field, field.type);
        for (const auto& method : cls.methods)
            add(method, method.return_type);
    }
    for (const auto& type : index.typedefs) {
        add(type, type.resolved);
        for (const auto& field : type.fields)
            add(field, field.type);
    }
    for (const auto& module : index.modules)
        for (const auto& port : module.ports)
            add(port, port.direction.empty() ? port.type : port.direction + " " + port.type);
    for (const auto& value : index.values)
        add(value, value.type);
    return result;
}

} // namespace

std::optional<Analyzer::Members>
Analyzer::members_after(const std::shared_ptr<const DocumentState>& state,
                        std::pair<int, int> behind, std::pair<int, int> next) const {
    if (!state || !state->tree)
        return std::nullopt;
    std::vector<std::shared_ptr<const DocumentState>> states{state};
    std::shared_ptr<const ProjectParseInputs> inputs;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [uri, each] : docs_)
            if (each && each->tree && uri != state->uri)
                states.push_back(each);
        inputs = parse_inputs_;
    }
    const auto extra = extra_index_snapshot_ptr();
    const auto names = project_names(states, extra, inputs, Expand::Known);
    const auto& project = names->project;
    ++behind.first; // the uses are 1-based in line
    ++next.first;

    const std::lock_guard<std::mutex> one_at_a_time(names->mutex);
    std::optional<Members> result;
    std::unordered_set<std::string_view> have;
    std::unordered_map<std::string_view, Details> details;
    const auto detail_of = [&](names::DeclRef ref) -> std::string {
        const auto uri = project.uri(ref);
        const auto [known, added] = details.try_emplace(uri);
        if (added) {
            const std::string file(uri);
            const auto open = std::ranges::find(states, file, [](const auto& each) {
                return uri_from_path(each->normalized_path);
            });
            if (open != states.end())
                known->second = details_of(get_dynamic_index(**open), (*open)->uri);
            else if (const auto at = names->place->find(file); at != names->place->end())
                known->second = details_of((*extra)[at->second].index_ref(), file);
        }
        const auto& decl = project.decl(ref);
        const auto at = known->second.find({decl.line, decl.col});
        return at == known->second.end() ? std::string{} : at->second;
    };
    for (const auto shard : project.shards_of(uri_from_path(state->normalized_path))) {
        const auto& graph = project.graph(shard);
        const auto use = std::ranges::find_if(graph.uses, [&](const names::Use& each) {
            const std::pair at{each.line, each.col};
            return each.role == names::Role::Unwritten ? at == behind
                                                       : (each.role == names::Role::Member ||
                                                          each.role == names::Role::Scoped) &&
                                                             at == next;
        });
        if (use == graph.uses.end())
            continue;
        if (!result)
            result.emplace();
        const auto found = names->display.members(shard, *use);
        result->array |= found.array;
        result->scope = use->role == names::Role::Scoped ||
                        (use->role == names::Role::Unwritten &&
                         graph.exprs[use->qualifier].kind == names::ExprKind::Scoped);
        const auto of = use->role == names::Role::Unwritten ? graph.exprs[use->qualifier].base
                                                            : use->qualifier;
        result->super |= of != names::kNone && graph.exprs[of].kind == names::ExprKind::Super;
        int level = 0;
        for (const auto& decls : found.levels) {
            for (const auto& ref : decls)
                if (const auto name = project.name(ref); !name.empty() && have.insert(name).second)
                    result->members.push_back(
                        {std::string(name), project.decl(ref).kind, detail_of(ref), level});
            ++level;
        }
    }
    return result;
}
