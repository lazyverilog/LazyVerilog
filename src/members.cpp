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

struct AskedClass {
    std::string name;
    std::string base;  ///< as spell() has it
    bool body{false};  ///< it is the `C` of `C::f`
};

std::string base_of(const names::Graph& graph, const names::Decl& decl) {
    std::string base;
    if (decl.inner != names::kNone)
        spell(graph, graph.scopes[decl.inner].base, base);
    return base;
}

std::optional<AskedClass> class_at(const names::Graph& graph, std::pair<int, int> place) {
    const auto at_place = [&](const auto& each) {
        return std::pair{each.line, each.col} == place;
    };
    for (const auto& decl : graph.decls)
        if (decl.kind == names::DeclKind::Class && at_place(decl))
            return AskedClass{std::string(graph.text(decl.name)), base_of(graph, decl)};
    if (const auto use = std::ranges::find_if(graph.uses, at_place); use != graph.uses.end())
        return AskedClass{std::string(graph.text(use->name)), {}, true};
    return std::nullopt;
}

bool is_class(const names::Graph& graph, const names::Decl& decl, const AskedClass& asked) {
    return decl.kind == names::DeclKind::Class && graph.text(decl.name) == asked.name &&
           base_of(graph, decl) == asked.base;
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
    ++place.first; // the graph's lines are 1-based
    const auto uri = uri_from_path(state->normalized_path);
    const auto files = document_names(*state);
    const auto own = std::ranges::find(*files, uri, &names::File::uri);
    if (own == files->end())
        return {};
    const auto asked = class_at(*own->graph, place);
    if (!asked)
        return {};
    for (const bool last : {false, true}) {
        if (last)
            names = project_names(states, extra_index_snapshot_ptr(), inputs, Expand::Known);
        else if (!names)
            continue;
        const std::lock_guard<std::mutex> one_at_a_time(names->mutex);
        const auto& project = names->project;
        Members result;
        bool known = false;
        for (const auto shard : project.shards_of(uri)) {
            std::vector<names::DeclRef> found;
            const auto& graph = project.graph(shard);
            if (asked->body) {
                const auto use = std::ranges::find_if(graph.uses, [&](const auto& each) {
                    return each.role == names::Role::Type && graph.text(each.name) == asked->name;
                });
                if (use != graph.uses.end())
                    found = names->display.resolve(shard, *use).decls;
            } else {
                for (uint32_t i = 0; i < graph.decls.size(); ++i)
                    if (is_class(graph, graph.decls[i], *asked))
                        found.push_back({shard, i});
            }
            for (const auto& cls : found)
                if (const auto kind = project.decl(cls).kind;
                    kind == names::DeclKind::Class || kind == names::DeclKind::Typedef) {
                    known = true;
                    add_members(*names, names->display.members(cls).levels, result);
                }
        }
        if (known || last)
            return result;
    }
    return {};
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
