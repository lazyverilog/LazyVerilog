// Which subroutine a call calls, for signature help and the names of arguments.
// The resolver decides; see docs/dev/name-resolution.md.

#include "declaration_text.hpp"
#include "formal_arguments.hpp"
#include "project_names.hpp"
#include "string_utils.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>

namespace {

using Formals = std::shared_ptr<const std::vector<FormalArgument>>;

/// What a file reads of those it `include`s.  The project has one reading of a
/// header, which another file's macros may have made a different one.
class OwnReading {
  public:
    explicit OwnReading(const DocumentState& state) {
        const auto names = document_names(state);
        for (const auto& file : *names)
            if (file.graph->unexpanded.empty()) // else it is no whole one
                files_.emplace(file.uri, Reading{file.graph, {}});
    }
    /// Whether the file `include`s that of @p decl and does not read @p decl in it.
    bool lacks(const names::Project& project, names::DeclRef decl) {
        const auto it = files_.find(project.file(decl.shard).uri);
        if (it == files_.end() || it->second.graph.get() == &project.graph(decl.shard))
            return false;
        auto& [graph, places] = it->second;
        if (places.empty())
            for (const auto& each : graph->decls)
                places.emplace(each.line, each.col);
        const auto& wanted = project.decl(decl);
        return !places.contains({wanted.line, wanted.col});
    }

  private:
    struct Reading {
        std::shared_ptr<const names::Graph> graph;
        std::set<std::pair<int, int>> places;
    };
    std::unordered_map<std::string, Reading> files_;
};

/// What @p a and @p b, declarations of one subroutine, say together: only one of
/// a prototype and its body has to give the defaults.  Null when the names differ.
Formals together(const Formals& a, const Formals& b) {
    if (!a || !b || !std::ranges::equal(*a, *b, {}, &FormalArgument::name, &FormalArgument::name))
        return nullptr;
    auto both = *a;
    for (size_t i = 0; i < both.size(); ++i)
        both[i].has_default |= (*b)[i].has_default;
    return std::make_shared<const std::vector<FormalArgument>>(std::move(both));
}

} // namespace

struct Analyzer::Calls {
    std::vector<std::shared_ptr<const DocumentState>> states;
    std::shared_ptr<const ProjectNames> names;
    struct Call {
        Formals formals; ///< null when it is not known what is called
        names::DeclRef decl;
    };
    std::vector<Call> calls;
};

Analyzer::Calls Analyzer::calls_at(const std::shared_ptr<const DocumentState>& state,
                                   const std::vector<std::pair<int, int>>& positions) const {
    Calls result;
    result.calls.resize(positions.size());
    if (!state || !state->tree || positions.empty())
        return result;
    auto around = names_around(state);
    result.states = std::move(around.states);
    const auto names = std::move(around.names);
    result.names = names;
    const auto own = uri_from_path(state->normalized_path);
    const auto& project = names->project;
    std::map<std::pair<int, int>, std::vector<size_t>> wanted; // the uses are 1-based in line
    for (size_t i = 0; i < positions.size(); ++i)
        wanted[{positions[i].first + 1, positions[i].second}].push_back(i);

    const std::lock_guard<std::mutex> one_at_a_time(names->mutex);
    FormalsOf formals_of(project);
    const auto arguments_of = [&](names::DeclRef decl) -> Formals {
        const auto formals = formals_of(decl);
        if (!formals)
            return nullptr;
        std::vector<FormalArgument> result;
        for (const auto formal : *formals)
            result.push_back({std::string(project.name(formal)), project.decl(formal).has_default});
        return std::make_shared<const std::vector<FormalArgument>>(std::move(result));
    };
    OwnReading own_reading(*state);
    std::vector<bool> contradicted(positions.size());
    for (const auto shard : project.shards_of(own)) {
        for (const auto& use : project.graph(shard).uses) {
            const auto at = wanted.find({use.line, use.col});
            if (at == wanted.end() || use.macro != names::kNone)
                continue;
            const auto meaning = names->display.resolve(shard, use);
            if (meaning.kind != names::Meaning::Found || meaning.decls.empty() ||
                std::ranges::any_of(meaning.decls, [&](const auto& decl) {
                    return own_reading.lacks(project, decl);
                }))
                continue;
            Calls::Call call{arguments_of(meaning.decls.front()), meaning.decls.front()};
            for (const auto& decl : meaning.decls)
                call.formals = together(call.formals, arguments_of(decl));
            if (!call.formals)
                continue;
            for (const auto i : at->second) {
                // The file at several places, one of which may lack what it calls, or
                // a macro that uses its argument twice.
                auto& known = result.calls[i];
                if (known.formals && *call.formals != *known.formals)
                    contradicted[i] = true;
                known = call;
            }
        }
    }
    for (size_t i = 0; i < positions.size(); ++i)
        if (contradicted[i])
            result.calls[i] = {};
    return result;
}

std::vector<Analyzer::Callee>
Analyzer::callees(const std::shared_ptr<const DocumentState>& state,
                  const std::vector<std::pair<int, int>>& positions) const {
    const auto found = calls_at(state, positions);
    std::vector<Callee> result(positions.size());
    for (size_t i = 0; i < result.size(); ++i)
        if (const auto& call = found.calls[i]; call.formals)
            result[i] = {location_of(found.names->project, call.decl, found.states),
                         call.formals};
    return result;
}

std::optional<Analyzer::Signature>
Analyzer::signature_of_call(const std::shared_ptr<const DocumentState>& state,
                            std::pair<int, int> position) const {
    const auto found = calls_at(state, {position});
    const auto& call = found.calls.front();
    if (!call.formals)
        return std::nullopt;
    const auto& project = found.names->project;
    DeclarationTexts texts(project, found.states);
    Signature result{std::string(word_for(project, call.decl)), texts.type(call.decl), {}};
    auto formals = texts.formals(call.decl);
    for (size_t i = 0; i < formals.size(); ++i)
        result.formals.push_back({(*call.formals)[i].name, std::move(formals[i])});
    return result;
}
