// What can be written at a place, and after a dot or a `::`, for completion.
// The resolver decides; see docs/dev/name-resolution.md.

#include "declaration_text.hpp"
#include "project_filter.hpp"
#include "project_names.hpp"
#include "string_utils.hpp"
#include "unread_names.hpp"

#include <algorithm>
#include <iterator>
#include <unordered_set>

struct Analyzer::Members::Source {
    NamesAround around;
    DeclarationTexts texts{around.names->project, around.states};
    std::vector<names::DeclRef> decls{}; ///< of each member
};

std::string Analyzer::Members::detail(size_t i) const {
    const auto decl = source->decls[i];
    auto text = source->texts.type(decl);
    return text.empty() ? std::string(word_for(source->around.names->project, decl)) : text;
}

void Analyzer::add_members(const NamesAround& around,
                           const std::vector<std::vector<names::DeclRef>>& levels, const Wants& wants,
                           Members& result) {
    const auto& project = around.names->project;
    if (!result.source)
        result.source.reset(new Members::Source{around});
    std::unordered_set<std::string> have;
    for (const auto& member : result.members)
        have.insert(member.name);
    int level = 0;
    for (const auto& decls : levels) {
        bool any = false;
        for (const auto& ref : decls) {
            const auto name = project.name(ref);
            const auto& decl = project.decl(ref);
            if (name.empty() || (wants && !wants(name, decl.kind)))
                continue;
            any = true;
            if (!have.emplace(name).second)
                continue;
            result.members.push_back(
                {std::string(name), decl.kind, level,
                 decl.type != names::kNone &&
                     project.graph(ref.shard).exprs[decl.type].kind == names::ExprKind::Enum});
            result.source->decls.push_back(ref);
        }
        level += any;
    }
}

Analyzer::Members Analyzer::visible_at(const std::shared_ptr<const DocumentState>& state,
                                       std::pair<int, int> place, const Wants& wants) const {
    if (!state || !state->tree)
        return {};
    const auto around = names_around(state);
    const auto& project = around.names->project;
    ++place.first; // the names are 1-based in line

    std::vector<uint32_t> units;
    ProjectFilter filter(around.names->inputs, project);
    const auto uri = uri_from_path(state->normalized_path);
    for (const auto& each : around.states)
        if (const auto other = uri_from_path(each->normalized_path);
            other != uri && filter.admits(other, filter.projects_of(uri)))
            std::ranges::copy(project.shards_of(other), std::back_inserter(units));
    const std::lock_guard<std::mutex> one_at_a_time(around.names->mutex);
    Members result;
    for (const auto shard : project.shards_of(uri))
        add_members(around, around.names->definition.visible(shard, place, units).levels, wants,
                    result);
    return result;
}

std::shared_ptr<const DocumentState>
Analyzer::read_at(const std::shared_ptr<const DocumentState>& state, size_t offset) const {
    if (!state || !state->tree)
        return state;
    const auto names = names_around(state).names;
    const auto shards = names->project.shards_of(uri_from_path(state->normalized_path));
    const names::Graph nothing; // as of a file of `define`s
    const auto line = std::count(state->text.begin(), state->text.begin() + offset, '\n');
    const auto text = names::reading_at(
        state->text, shards.empty() ? nothing : names->project.graph(shards.front()),
        int(line) + 1, offset);
    if (!text)
        return state;
    auto read = make_state(state->uri, *text);
    return read && read->tree ? read : state;
}

Analyzer::NamesAround
Analyzer::names_around(const std::shared_ptr<const DocumentState>& state) const {
    std::vector<std::shared_ptr<const DocumentState>> states;
    std::shared_ptr<const ProjectParseInputs> inputs;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        states = readable_buffers_locked(state);
        inputs = parse_inputs_;
    }
    auto extra = extra_index_snapshot_ptr();
    auto names = project_names(states, extra, inputs, Expand::Known);
    return {std::move(states), std::move(extra), std::move(names)};
}

std::optional<Analyzer::Members>
Analyzer::members_after(const std::shared_ptr<const DocumentState>& state,
                        std::pair<int, int> behind) const {
    if (!state || !state->tree)
        return std::nullopt;
    const auto around = names_around(state);
    const auto& names = around.names;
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
        const auto found = names->definition.members(shard, *use);
        result->array |= found.array;
        result->scope = use->role == names::Role::Scoped ||
                        (use->role == names::Role::Unwritten &&
                         graph.exprs[use->qualifier].kind == names::ExprKind::Scoped);
        const auto of = use->role == names::Role::Unwritten ? graph.exprs[use->qualifier].base
                                                            : use->qualifier;
        result->super |= of != names::kNone && graph.exprs[of].kind == names::ExprKind::Super;
        add_members(around, found.levels, {}, *result);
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
            const auto found = names->definition.fitting(shard, use, selects, candidates);
            if (found.literals.empty() && found.values.empty())
                continue;
            result.literals.assign(found.literals.begin(), found.literals.end());
            result.values.assign(found.values.begin(), found.values.end());
            return result;
        }
    return result;
}
