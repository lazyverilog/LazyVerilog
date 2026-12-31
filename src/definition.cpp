// What a name at a place is declared as, for go-to-definition and hover.
// The resolver decides; see docs/dev/name-resolution.md.

#include "declaration_text.hpp"
#include "dynamic_file_index.hpp"
#include "project_names.hpp"
#include "string_utils.hpp"

#include <algorithm>

Location location_of(const names::Project& project, names::DeclRef decl,
                     std::span<const std::shared_ptr<const DocumentState>> states) {
    const auto& declared = project.decl(decl);
    const std::string uri(project.uri(decl));
    const auto open = std::ranges::find(
        states, uri, [](const auto& each) { return uri_from_path(each->normalized_path); });
    return {open == states.end() ? uri : (*open)->uri, declared.line - 1, declared.col,
            declared.line - 1, declared.col + lsp_column_width(project.name(decl))};
}

namespace {

/// Of a name that a graph has at that place.
NameMeaning written_at(const names::Project& project, names::Resolver& resolver,
                       std::string_view uri, const IdentifierAtPosition& name,
                       std::initializer_list<names::Form> forms) {
    NameMeaning result;
    const auto is_there = [&](const auto& each) {
        return each.line == name.line + 1 && each.col == name.col;
    };
    // The first reading of the file, else what another one has there.
    for (const bool again : {false, true}) {
        const auto each_shard = [&](auto&& visit) {
            for (const auto shard : project.shards_of(uri))
                if (const auto& file = project.file(shard); file.again == again)
                    visit(shard, *file.graph, file.graph->find(name.name));
        };
        each_shard([&](uint32_t shard, const names::Graph& graph, names::Id id) {
            const auto [first, last] = graph.declared(id);
            for (const auto* decl = first; decl != last; ++decl)
                if (is_there(*decl) && graph.files[decl->file] == uri) {
                    result.decls.push_back({shard, uint32_t(decl - graph.decls.data())});
                    result.written = true;
                }
        });
        if (result.written)
            return result;
        for (const auto form : forms) {
            each_shard([&](uint32_t shard, const names::Graph& graph, names::Id id) {
                const auto [first, last] = graph.used(id);
                for (const auto* use = first; use != last; ++use) {
                    if (!is_there(*use) || use->form != form)
                        continue;
                    result.written = true;
                    const auto answer = resolver.resolve(shard, *use);
                    if (result.doubt.empty() && answer.undeclared)
                        result.doubt = kUndeclaredReceiver;
                    else if (result.doubt.empty() && answer.kind == names::Meaning::Unknown)
                        result.doubt = answer.why;
                    std::ranges::copy(answer.decls, std::back_inserter(result.decls));
                }
            });
            if (!result.decls.empty())
                return result;
        }
        if (result.written)
            return result;
    }
    return result;
}

/// What @p name means in the text of the macro @p macro: what it does where a call of
/// that writes it.
std::vector<names::DeclRef> meaning_in_macro(const names::Project& project,
                                             names::Resolver& resolver, std::string_view uri,
                                             std::string_view macro, std::string_view name) {
    const auto in = [&](uint32_t shard) -> std::vector<names::DeclRef> {
        const auto& graph = project.graph(shard);
        const auto by = graph.find(macro);
        if (by == names::kNone)
            return {};
        const auto [first, last] = graph.used(graph.find(name));
        for (const auto* use = first; use != last; ++use)
            if (use->macro == by)
                if (auto answer = resolver.resolve(shard, *use); !answer.decls.empty())
                    return std::move(answer.decls);
        return {};
    };
    for (const auto shard : project.shards_of(uri))
        if (auto found = in(shard); !found.empty())
            return found;
    for (uint32_t shard = 0; shard < project.shards().size(); ++shard)
        if (auto found = in(shard); !found.empty())
            return found;
    return {};
}

} // namespace

NameMeaning meaning_at(const names::Project& project, names::Resolver& resolver,
                       const DocumentState& state, const IdentifierAtPosition& name,
                       std::initializer_list<names::Form> forms) {
    const auto uri = uri_from_path(state.normalized_path);
    auto result = written_at(project, resolver, uri, name, forms);
    if (result.written)
        return result;
    if (const auto macro = define_around(state, name.line); !macro.empty()) {
        result.decls = meaning_in_macro(project, resolver, uri, macro, name.name);
        result.written = !result.decls.empty();
    }
    return result;
}

struct Analyzer::Declared {
    std::vector<std::shared_ptr<const DocumentState>> states;
    std::shared_ptr<const std::vector<ExtraIndexInfo>> extra;
    std::shared_ptr<const ProjectNames> names;
    names::DeclRef decl;
};

std::optional<Analyzer::Declared>
Analyzer::declared_by(const std::shared_ptr<const DocumentState>& state,
                      const IdentifierAtPosition& name) const {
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
    const auto look = [&]() -> std::pair<bool, std::optional<names::DeclRef>> {
        const std::lock_guard<std::mutex> one_at_a_time(names->mutex);
        const auto& project = names->project;
        // Of `.clk,` the port of the instance: the signal here is in plain sight.
        auto [decls, written, doubt] =
            meaning_at(project, names->definition, *state, name,
                       {names::Form::Plain, names::Form::ImplicitPortName,
                        names::Form::ImplicitPortValue});
        if (decls.empty())
            return {written, std::nullopt};
        auto decl = decls.front();
        const auto location = location_of(project, decl, states);
        if (project.decl(decl).kind == names::DeclKind::Instance && location.uri == state->uri &&
            location.line == name.line && location.col == name.col)
            if (const auto unit = names->definition.unit_of(decl); !unit.decls.empty())
                decl = unit.decls.front();
        return {true, decl};
    };
    auto [written, decl] = look();
    if (!written) {
        names = read_unread(names, state, name.name, states, *extra);
        decl = look().second;
    }
    if (!decl)
        return std::nullopt;
    return Declared{std::move(states), extra, std::move(names), *decl};
}

std::optional<Location>
Analyzer::declaration_of(const std::shared_ptr<const DocumentState>& state,
                         const IdentifierAtPosition& name) const {
    const auto found = declared_by(state, name);
    if (!found)
        return std::nullopt;
    return location_of(found->names->project, found->decl, found->states);
}

namespace {

/// The ports of the @p word at @p at in @p index, which is of @p uri.
std::string ports_of_unit(const SyntaxIndex& index, const std::string& uri,
                          const names::Decl& at, const std::string& word) {
    const auto module = std::ranges::find_if(index.modules, [&](const ModuleEntry& each) {
        const auto in = index.source_uri(each.file_id);
        return each.line == at.line && each.col == at.col && (in.empty() || in == uri);
    });
    if (module == index.modules.end() || module->ports.empty())
        return {};
    size_t directions = 0;
    size_t types = 0;
    for (const auto& port : module->ports) {
        directions = std::max(directions, port.direction.size());
        types = std::max(types, port.type.size());
    }
    std::string result = "```\n" + word + " " + module->name;
    for (const auto& port : module->ports)
        result += "\n  " + port.direction + std::string(directions - port.direction.size(), ' ') +
                  "  " + port.type + std::string(types - port.type.size(), ' ') + "  " + port.name;
    return result + "\n```";
}

std::string subroutine_text(const names::Project& project, names::DeclRef decl,
                            DeclarationTexts& texts) {
    auto result = std::string(word_for(project, decl)) + ' ';
    if (const auto returned = texts.type(decl); !returned.empty())
        result += returned + ' ';
    result += std::string(project.name(decl)) + '(';
    const auto formals = texts.formals(decl);
    if (formals.size() == 1)
        result += formals.front();
    else
        for (size_t i = 0; i < formals.size(); ++i)
            result += (i == 0 ? "\n    " : ",\n    ") + formals[i] +
                      (i + 1 == formals.size() ? "\n" : "");
    return "```\n" + result + ")\n```";
}

} // namespace

std::optional<SymbolInfo> Analyzer::described(const std::shared_ptr<const DocumentState>& state,
                                              const IdentifierAtPosition& name) const {
    const auto found = declared_by(state, name);
    if (!found)
        return std::nullopt;
    const auto& project = found->names->project;
    const auto& decl = project.decl(found->decl);
    DeclarationTexts texts(project, found->states);
    SymbolInfo info{.name = std::string(project.name(found->decl)),
                    .kind = std::string(word_for(project, found->decl)),
                    .line = decl.line - 1,
                    .col = decl.col};
    switch (decl.kind) {
    case names::DeclKind::Module:
    case names::DeclKind::Interface: {
        const std::string uri(project.uri(found->decl));
        const auto open = std::ranges::find(found->states, uri, [](const auto& each) {
            return uri_from_path(each->normalized_path);
        });
        if (open != found->states.end())
            info.doc = ports_of_unit(get_structural_index(**open), uri, decl, info.kind);
        else if (const auto shard = found->names->place->find(uri);
                 shard != found->names->place->end())
            info.doc = ports_of_unit((*found->extra)[shard->second].index_ref(), uri, decl,
                                     info.kind);
        break;
    }
    case names::DeclKind::Genvar: info.detail = "genvar"; break;
    default:
        if (decl.word == names::Word::Function || decl.word == names::Word::Task) {
            info.doc = subroutine_text(project, found->decl, texts);
            break;
        }
        info.detail = decl.kind == names::DeclKind::TypeParameter ? "type"
                                                                  : texts.type(found->decl);
        if (decl.kind == names::DeclKind::Parameter ||
            decl.kind == names::DeclKind::TypeParameter)
            if (const auto given = texts.value(found->decl); !given.empty())
                info.detail += (info.detail.empty() ? "= " : " = ") + given;
    }
    return info;
}
