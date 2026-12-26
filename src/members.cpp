// What can be written after a dot or a `::`, for completion.
// The resolver decides; see docs/dev/name-resolution.md.

#include "dynamic_file_index.hpp"
#include "project_names.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <map>
#include <span>
#include <string_view>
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

/// How the expression @p id is written, for comparing it with one of another graph.
void spell(const names::Graph& graph, names::Id id, std::string& out) {
    for (; id != names::kNone && out.size() < 4096; id = graph.exprs[id].base) {
        const auto& each = graph.exprs[id];
        out += char('A' + int(each.kind));
        if (each.name != names::kNone)
            out += graph.text(each.name);
        out += '(';
        // The scope of `struct {}` has another number after an edit.
        if (each.kind == names::ExprKind::Scope)
            return;
        spell(graph, each.args, out);
        out += ')';
    }
}

/// Whether the packages, modules and classes around @p scope, and itself, are @p path.
bool is_at(const names::Graph& graph, names::Id scope, std::span<const std::string> path) {
    for (; scope != names::kNone; scope = graph.scopes[scope].parent) {
        const auto& each = graph.scopes[scope];
        if (each.kind != names::ScopeKind::Package && each.kind != names::ScopeKind::Module &&
            each.kind != names::ScopeKind::Interface && each.kind != names::ScopeKind::Class)
            continue;
        if (path.empty() || graph.text(each.name) != path.back())
            return false;
        path = path.first(path.size() - 1);
    }
    return path.empty();
}

/// The class at @p path; see Analyzer::members_of_class().
struct ClassPlace {
    std::vector<names::Id> scopes;        ///< of its declaration
    std::vector<const names::Use*> named; ///< the `f` of a body `C::f`
    std::vector<std::string> bases;       ///< what each of them extends, or the `C`, as written
};

ClassPlace find_class(const names::Graph& graph, std::span<const std::string> path) {
    ClassPlace found;
    if (path.empty())
        return found;
    if (const auto split = path.back().find("::"); split != std::string::npos) {
        const auto cls = std::string_view(path.back()).substr(0, split);
        const auto [first, last] =
            graph.used(graph.find(std::string_view(path.back()).substr(split + 2)));
        for (const auto* use = first; use != last; ++use)
            if (use->role == names::Role::Scoped && use->qualifier != names::kNone &&
                graph.exprs[use->qualifier].name != names::kNone &&
                graph.text(graph.exprs[use->qualifier].name) == cls &&
                is_at(graph, use->scope, path.first(path.size() - 1))) {
                found.named.push_back(use);
                spell(graph, use->qualifier, found.bases.emplace_back());
            }
        return found;
    }
    for (names::Id id = 0; id < graph.scopes.size(); ++id)
        if (graph.scopes[id].kind == names::ScopeKind::Class && is_at(graph, id, path)) {
            found.scopes.push_back(id);
            spell(graph, graph.scopes[id].base, found.bases.emplace_back());
        }
    return found;
}

const names::Graph* graph_of(const std::vector<names::File>& files, const std::string& uri) {
    const auto it = std::ranges::find(files, uri, &names::File::uri);
    return it == files.end() ? nullptr : it->graph.get();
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
                                             const std::vector<std::string>& path) const {
    if (!state || !state->tree)
        return {};
    std::vector<std::shared_ptr<const DocumentState>> states;
    std::shared_ptr<const ProjectParseInputs> inputs;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [uri, each] : docs_)
            if (each && each->tree && uri != state->uri)
                states.push_back(each);
        inputs = parse_inputs_;
    }
    states.push_back(state);
    std::shared_ptr<ProjectNames> names;
    {
        std::lock_guard<std::mutex> lock(project_names_mutex_);
        if (project_names_ && project_names_->inputs == inputs)
            names = project_names_;
    }
    const auto uri = uri_from_path(state->normalized_path);
    const auto* own = graph_of(*document_names(*state), uri);
    const auto bases = own ? find_class(*own, path).bases : std::vector<std::string>{};
    if (bases.empty())
        return {};
    // Compared as both texts have it, not with macros of other files expanded.
    if (!names || std::ranges::none_of(names->written, [&](const auto& files) {
            const auto* then = graph_of(*files, uri);
            return then && find_class(*then, path).bases == bases;
        }))
        names = project_names(states, extra_index_snapshot_ptr(), inputs, Expand::Known);

    const std::lock_guard<std::mutex> one_at_a_time(names->mutex);
    Members result;
    for (const auto shard : names->project.shards_of(uri)) {
        const auto place = find_class(names->project.graph(shard), path);
        for (const auto scope : place.scopes)
            add_members(*names, names->display.members_of_this(shard, scope).levels, result);
        for (const auto* use : place.named)
            add_members(*names, names->display.members(shard, *use).levels, result);
    }
    return result;
}

std::optional<Analyzer::Members>
Analyzer::members_after(const std::shared_ptr<const DocumentState>& state,
                        std::pair<int, int> behind) const {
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

    const std::lock_guard<std::mutex> one_at_a_time(names->mutex);
    std::optional<Members> result;
    for (const auto shard : project.shards_of(uri_from_path(state->normalized_path))) {
        const auto& graph = project.graph(shard);
        // The name right behind the dot, or the mark that there is none.
        const auto use = std::ranges::find_if(graph.uses, [&](const names::Use& each) {
            return std::pair{each.line, each.col} == behind && each.macro == names::kNone &&
                   (each.role == names::Role::Member || each.role == names::Role::Scoped ||
                    each.role == names::Role::Unwritten);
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
