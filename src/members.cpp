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

void Analyzer::add_members(ProjectNames& names,
                           const std::vector<std::vector<names::DeclRef>>& levels,
                           Members& result) const {
    const auto& project = names.project;
    const auto detail_of = [&](names::DeclRef ref) -> std::string {
        const std::string uri(project.uri(ref));
        const auto [known, added] = names.details.try_emplace(uri);
        if (added) {
            std::shared_ptr<const DocumentState> open;
            for (const auto& each : names.open)
                if (const auto state = each.lock();
                    state && uri_from_path(state->normalized_path) == uri)
                    open = state;
            if (open)
                known->second = details_of(get_dynamic_index(*open), open->uri);
            else if (const auto extra = names.extra.lock())
                if (const auto at = names.place->find(uri); at != names.place->end())
                    known->second = details_of((*extra)[at->second].index_ref(), uri);
        }
        const auto& decl = project.decl(ref);
        const auto at = known->second.find({decl.line, decl.col});
        return at == known->second.end() ? std::string{} : at->second;
    };
    std::unordered_set<std::string> have;
    for (const auto& member : result.members)
        have.insert(member.name);
    int level = 0;
    for (const auto& decls : levels) {
        for (const auto& ref : decls)
            if (std::string name(project.name(ref)); !name.empty() && have.insert(name).second)
                result.members.push_back(
                    {std::move(name), project.decl(ref).kind, detail_of(ref), level});
        ++level;
    }
}

Analyzer::Members Analyzer::members_of_class(const std::shared_ptr<const DocumentState>& state,
                                             std::pair<int, int> place) const {
    if (!state || !state->tree)
        return {};
    std::vector<std::shared_ptr<const DocumentState>> states{state};
    std::shared_ptr<const ProjectParseInputs> inputs;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [uri, each] : docs_)
            if (each && each->tree && uri != state->uri)
                states.push_back(each);
        inputs = parse_inputs_;
    }
    std::ranges::sort(states, {}, [](const auto& each) { return each->uri; });
    std::shared_ptr<ProjectNames> names;
    {
        std::lock_guard<std::mutex> lock(project_names_mutex_);
        if (project_names_ && project_names_->is_of(states, project_names_->extra.lock(), inputs))
            names = project_names_;
    }
    if (!names)
        names = project_names(states, extra_index_snapshot_ptr(), inputs, Expand::Known);

    const std::lock_guard<std::mutex> one_at_a_time(names->mutex);
    const auto& project = names->project;
    ++place.first; // the graph's lines are 1-based
    const auto at_place = [&](const auto& each) {
        return std::pair{each.line, each.col} == place;
    };
    Members result;
    for (const auto shard : project.shards_of(uri_from_path(state->normalized_path))) {
        const auto& graph = project.graph(shard);
        std::vector<names::DeclRef> found;
        if (const auto decl = std::ranges::find_if(
                graph.decls,
                [&](const auto& each) {
                    return each.kind == names::DeclKind::Class && at_place(each);
                });
            decl != graph.decls.end())
            found.push_back({shard, uint32_t(decl - graph.decls.begin())});
        else if (const auto use = std::ranges::find_if(graph.uses, at_place);
                 use != graph.uses.end())
            found = names->display.resolve(shard, *use).decls;
        for (const auto& cls : found)
            if (const auto kind = project.decl(cls).kind;
                kind == names::DeclKind::Class || kind == names::DeclKind::Typedef)
                add_members(*names, names->display.members(cls).levels, result);
    }
    return result;
}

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
        add_members(*names, found.levels, *result);
    }
    return result;
}
