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
        add_members(around, around.names->completion.visible(shard, place, units).levels, wants,
                    result);
    return result;
}

std::string Analyzer::closed_at(const std::shared_ptr<const DocumentState>& state,
                                std::pair<int, int> place) const {
    if (!state || !state->tree)
        return {};
    const auto names = names_around(state).names;
    ++place.first; // the scopes are 1-based in line
    for (const auto shard : names->project.shards_of(uri_from_path(state->normalized_path))) {
        const auto& graph = names->project.graph(shard);
        if (const auto name = graph.name_of(graph.scopes[graph.scope_at(place)]); !name.empty())
            return std::string(name);
    }
    return {};
}

std::shared_ptr<const DocumentState>
Analyzer::read_at(const std::shared_ptr<const DocumentState>& state, size_t offset) const {
    if (!state || !state->tree)
        return state;
    while (offset > 0 && is_identifier_char(state->text[offset - 1])) // where the name begins
        --offset;
    const auto names = names_around(state).names;
    const auto shards = names->project.shards_of(uri_from_path(state->normalized_path));
    const names::Graph nothing; // as of a file of `define`s
    const auto before = std::string_view(state->text).substr(0, offset);
    const auto line = std::ranges::count(before, '\n');
    const auto col = lsp_column_width(before.substr(before.rfind('\n') + 1));
    const auto text = names::reading_at(
        state->text, shards.empty() ? nothing : names->project.graph(shards.front()),
        int(line) + 1, int(col), offset);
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
                   graph.behind(each).base != names::kNone;
        });
        if (use == graph.uses.end())
            continue;
        if (!result)
            result.emplace();
        const auto found = names->completion.members(shard, *use);
        const auto [of, by] = graph.behind(*use);
        if (by == names::By::Specialization && found.levels.empty())
            return std::nullopt; // of a module
        for (const auto method : found.methods)
            if (std::ranges::find(result->methods, method) == result->methods.end())
                result->methods.emplace_back(method);
        result->by = by;
        result->constructor |= found.body || graph.exprs[of].kind == names::ExprKind::Super;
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
            const auto found = names->completion.fitting(shard, use, selects, candidates);
            if (found.literals.empty() && found.values.empty())
                continue;
            result.literals.assign(found.literals.begin(), found.literals.end());
            result.values.assign(found.values.begin(), found.values.end());
            return result;
        }
    return result;
}
