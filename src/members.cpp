// What can be written after a dot or a `::`, for completion.
// The resolver decides; see docs/dev/name-resolution.md.

#include "declaration_text.hpp"
#include "project_names.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace {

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

/// The class at @p path, or the bodies `C::f` there; see Analyzer::members_of_class().
struct ClassPlace {
    std::vector<names::Id> scopes;
    std::vector<std::string> bases; ///< what each of them extends, or the `C`, as written
};

/// What a scope adds to a path: nothing for one without a name of its own.
std::string step_of(const names::Graph& graph, const names::Scope& scope) {
    const auto name = graph.text(scope.name);
    switch (scope.kind) {
    case names::ScopeKind::Package:
    case names::ScopeKind::Module:
    case names::ScopeKind::Interface:
    case names::ScopeKind::Class:
        return std::string(name);
    case names::ScopeKind::Generate:
        return name.starts_with('#') ? std::string{} : std::string(name);
    case names::ScopeKind::Subroutine:
        if (scope.base != names::kNone && graph.exprs[scope.base].name != names::kNone)
            return std::string(graph.text(graph.exprs[scope.base].name)) +
                   "::" + std::string(name);
        return {};
    default:
        return {};
    }
}

ClassPlace find_class(const names::Graph& graph, const std::vector<std::string>& path) {
    ClassPlace found;
    for (names::Id id = 0; id < graph.scopes.size(); ++id) {
        const auto kind = graph.scopes[id].kind;
        if (path.empty() ||
            (kind != names::ScopeKind::Class && kind != names::ScopeKind::Subroutine) ||
            step_of(graph, graph.scopes[id]) != path.back())
            continue;
        size_t left = path.size();
        bool same = true;
        for (auto at = id; same && at != names::kNone; at = graph.scopes[at].parent)
            if (const auto step = step_of(graph, graph.scopes[at]); !step.empty())
                same = left > 0 && step == path[--left];
        if (!same || left != 0)
            continue;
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

void Analyzer::add_members(const ProjectNames& names,
                           std::span<const std::shared_ptr<const DocumentState>> states,
                           const std::vector<std::vector<names::DeclRef>>& levels,
                           Members& result) const {
    const auto& project = names.project;
    DeclarationTexts texts(project, states);
    std::unordered_set<std::string> have;
    for (const auto& member : result.members)
        have.insert(member.name);
    int level = 0;
    for (const auto& decls : levels) {
        for (const auto& ref : decls)
            if (std::string name(project.name(ref)); !name.empty() && have.insert(name).second)
                result.members.push_back(
                    {std::move(name), project.decl(ref).kind, texts.type(ref), level});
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
        for (const auto scope : find_class(names->project.graph(shard), path).scopes)
            add_members(*names, states, names->display.members_of_this(shard, scope).levels, result);
    }
    return result;
}

Analyzer::NamesAround
Analyzer::names_around(const std::shared_ptr<const DocumentState>& state) const {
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
    auto names = project_names(states, extra, inputs, Expand::Known);
    return {std::move(states), std::move(names)};
}

std::optional<Analyzer::Members>
Analyzer::members_after(const std::shared_ptr<const DocumentState>& state,
                        std::pair<int, int> behind) const {
    if (!state || !state->tree)
        return std::nullopt;
    const auto [states, names] = names_around(state);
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
        add_members(*names, states, found.levels, *result);
    }
    return result;
}

Analyzer::Fitting Analyzer::fitting(const std::shared_ptr<const DocumentState>& state,
                                    std::pair<int, int> name, int selects,
                                    std::span<const std::string_view> candidates) const {
    Fitting result;
    if (!state || !state->tree)
        return result;
    const auto names = names_around(state).names;
    ++name.first; // the uses are 1-based in line

    const std::lock_guard<std::mutex> one_at_a_time(names->mutex);
    for (const auto shard : names->project.shards_of(uri_from_path(state->normalized_path)))
        for (const auto& use : names->project.graph(shard).uses) {
            if (std::pair{use.line, use.col} != name || use.macro != names::kNone)
                continue;
            const auto found = names->display.fitting(shard, use, selects, candidates);
            if (found.literals.empty() && found.values.empty())
                continue;
            result.literals.assign(found.literals.begin(), found.literals.end());
            result.values.assign(found.values.begin(), found.values.end());
            return result;
        }
    return result;
}
