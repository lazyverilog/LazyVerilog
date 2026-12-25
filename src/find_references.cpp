// Find-references, rename and document highlight: what a name at a position
// means, and where else that is written.  See docs/dev/name-resolution.md.

#include "analyzer.hpp"
#include "cpu_budget.hpp"
#include "dynamic_file_index.hpp"
#include "name_resolver.hpp"
#include "string_utils.hpp"
#include "unread_names.hpp"

#include <algorithm>
#include <atomic>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace {

/// Files read again for the names their parse did not look at, at most.
constexpr size_t kMaxFilesReadAgain = 256;

/// The name graphs of @p state's text and of the files it `include`s, its own
/// under its canonical uri.
std::shared_ptr<const std::vector<names::File>> document_names(const DocumentState& state) {
    std::call_once(state.names_once_, [&] {
        auto files = std::make_shared<std::vector<names::File>>();
        SyntaxIndex index;
        auto graphs = names::build(*state.tree, index);
        const auto own = uri_from_path(state.normalized_path);
        for (auto& uri : index.source_files)
            if (uri == state.uri)
                uri = own;
        const auto uris = std::make_shared<const std::vector<std::string>>(index.source_files);
        for (size_t i = 0; i < graphs.size(); ++i)
            if (!graphs[i].scopes.empty())
                files->push_back({(*uris)[i], path_from_file_uri((*uris)[i]),
                                  std::make_shared<const names::Graph>(std::move(graphs[i])),
                                  uris});
        state.names_cache_ = std::move(files);
    });
    return state.names_cache_;
}

/// work(0) ... work(count - 1), on as many threads as there are processors.
void in_parallel(size_t count, const std::function<void(size_t)>& work) {
    std::atomic<size_t> next{0};
    const auto drain = [&] {
        for (size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1))
            try {
                work(i);
            } catch (const std::exception& e) {
                std::cerr << "[lazyverilog] references parse: " << e.what() << "\n";
            }
    };
    std::vector<std::thread> threads;
    for (size_t i = 1; i < std::min<size_t>(count, std::clamp(available_cpu_count(), 1u, 8u)); ++i)
        try {
            threads.emplace_back(drain);
        } catch (const std::system_error&) {
            break; // this thread does the rest
        }
    drain();
    for (auto& thread : threads)
        thread.join();
}

RefForm ref_form(names::Form form) {
    switch (form) {
    case names::Form::ImplicitPortName:
        return RefForm::ImplicitPortName;
    case names::Form::ImplicitPortValue:
        return RefForm::ImplicitPortValue;
    case names::Form::Plain:
        break;
    }
    return RefForm::Plain;
}

/// In order, and a place once.  Both halves of `.p,` are the plain name.
void sort_places(std::vector<Location>& places) {
    const auto at = [](const Location& each) { return std::tie(each.uri, each.line, each.col); };
    std::ranges::sort(places, [&](const auto& a, const auto& b) {
        return std::tuple(at(a), a.form) < std::tuple(at(b), b.form);
    });
    std::vector<Location> once;
    for (auto& each : places) {
        if (once.empty() || at(once.back()) != at(each))
            once.push_back(std::move(each));
        else if (once.back().form != each.form)
            once.back().form = RefForm::Plain;
    }
    places = std::move(once);
}

/// Which files can mean what one of a project declares: not those of a third.
class ProjectFilter {
  public:
    explicit ProjectFilter(std::shared_ptr<const ProjectParseInputs> inputs)
        : inputs_(std::move(inputs)) {}

    std::string project_of(const std::string& path) {
        const auto slash = path.find_last_of("/\\");
        const auto dir = slash == std::string::npos ? std::string{} : path.substr(0, slash);
        const auto [it, added] = by_dir_.try_emplace(dir);
        if (added && inputs_)
            it->second = inputs_->project_root_for(std::filesystem::path(path)).string();
        return it->second;
    }
    /// Whether @p path is of one of @p projects, or of none.
    bool admits(const std::string& path, const std::unordered_set<std::string>& projects) {
        const auto project = project_of(path);
        return project.empty() || projects.contains("") || projects.contains(project);
    }

  private:
    std::shared_ptr<const ProjectParseInputs> inputs_;
    std::unordered_map<std::string, std::string> by_dir_;
};

} // namespace

std::vector<Location> Analyzer::find_macro_references(const std::string& uri,
                                                      const std::string& name,
                                                      bool include_declaration,
                                                      bool this_file_only) const {
    std::vector<Location> result;
    std::unordered_set<std::string> open;
    const auto add = [&](const SyntaxIndex& index, const std::string& file, const auto& wanted) {
        for (const auto& ref : index.references) {
            if (ref.name != name || !ref.symbol_debug.starts_with("macro::"))
                continue;
            auto at = index.source_uri(ref.file_id);
            if (at.empty())
                at = file;
            const auto defines = [&](const MacroEntry& each) {
                return each.name == name && each.file_id == ref.file_id &&
                       each.line == ref.line && each.col == ref.col;
            };
            if (wanted(at) && (include_declaration || std::ranges::none_of(index.macros, defines)))
                result.push_back({at, ref.line - 1, ref.col, ref.line - 1, ref.end_col});
        }
    };
    std::vector<std::shared_ptr<const DocumentState>> states;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [open_uri, state] : docs_)
            if (state) {
                open.insert(uri_from_path(state->normalized_path));
                if (!this_file_only || open_uri == uri)
                    states.push_back(state);
            }
    }
    for (const auto& state : states)
        if (state->tree)
            add(get_dynamic_index(*state), state->uri, [&](const std::string& at) {
                return at == state->uri || (!this_file_only && !open.contains(at));
            });
    if (!this_file_only)
        for (const auto& extra : *extra_index_snapshot_ptr())
            if (!open.contains(extra.uri))
                add(extra.index_ref(), extra.uri,
                    [&](const std::string& at) { return !open.contains(at); });
    sort_places(result);
    return result;
}

std::vector<Location> Analyzer::find_references(const std::string& uri, int line, int col,
                                                bool include_declaration, bool this_file_only,
                                                std::string* rename_refusal) const {
    const auto state = get_state(uri);
    const auto target = state ? identifier_in_state(*state, uri, line, col) : std::nullopt;
    if (!target)
        return {};
    const auto& name = target->name;
    for (const auto& ref : get_dynamic_index(*state).references)
        if (ref.name == name && ref.line == target->line + 1 && ref.col == target->col &&
            ref.symbol_debug.starts_with("macro::"))
            return find_macro_references(uri, name, include_declaration, this_file_only);

    // A buffer being parsed again has no tree yet.
    if (rename_refusal) {
        std::vector<std::shared_ptr<const DocumentState>> pending;
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            for (const auto& [open_uri, open] : docs_)
                if (open && !open->tree && open->text.find(name) != std::string::npos)
                    pending.push_back(open);
        }
        for (const auto& open : pending) {
            get_parsed_state(open->uri, read_wait_limit_.load());
            if (const auto now = get_state(open->uri); now && !now->tree) {
                *rename_refusal = path_from_file_uri(open->uri) + " also writes `" + name +
                                  "` and is still being read; try again in a moment";
                return {};
            }
        }
    }

    // The project: what is open as it is open, and the index for the rest.
    std::vector<names::File> files;
    std::unordered_map<std::string, std::shared_ptr<const DocumentState>> open;
    std::unordered_set<std::string> have;
    std::shared_ptr<const ProjectParseInputs> inputs;
    const auto extra = extra_index_snapshot_ptr();
    {
        std::vector<std::shared_ptr<const DocumentState>> states{state};
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            for (const auto& [open_uri, each] : docs_)
                if (each && each->tree && open_uri != uri)
                    states.push_back(each);
            inputs = parse_inputs_;
        }
        std::ranges::sort(states, {}, [](const auto& each) { return each->uri; });
        std::vector<names::File> included;
        for (const auto& each : states) {
            const auto own = uri_from_path(each->normalized_path);
            if (!open.emplace(own, each).second)
                continue;
            for (const auto& file : *document_names(*each))
                (file.uri == own ? files : included).push_back(file);
            have.insert(own);
        }
        files.reserve(files.size() + extra->size());
        for (const auto& each : *extra) {
            if (!each.index || !each.index->names || !have.insert(each.uri).second)
                continue;
            files.push_back({each.uri, each.path, each.index->names,
                             std::shared_ptr<const std::vector<std::string>>(
                                 each.index, &each.index->source_files)});
        }
        // A header nothing has indexed yet.
        for (auto& file : included)
            if (have.insert(file.uri).second)
                files.push_back(std::move(file));
    }

    // What the parse of a file did not look at is read again, another way.
    struct Unread {
        std::string uri;
        std::vector<names::File> again;
        std::vector<names::UnreadName> left;
        std::shared_ptr<const DocumentState> open;
        std::shared_ptr<const names::Graph> graph;
    };
    std::vector<Unread> unread;
    const auto own_uri = uri_from_path(state->normalized_path);
    bool too_many = false;
    std::unordered_map<std::string_view, const SyntaxIndex*> indexes;
    for (const auto& each : *extra)
        indexes.emplace(each.uri, each.index.get());
    {
        for (const auto& file : files) {
            if (this_file_only && file.uri != own_uri)
                continue;
            Unread each{file.uri, {}, {}, nullptr, file.graph};
            if (const auto it = open.find(file.uri); it != open.end()) {
                each.open = it->second;
                if (it->second->text.find(name) == std::string::npos)
                    continue;
            } else if (const auto it = indexes.find(file.uri);
                       it == indexes.end() || !it->second ||
                       !std::ranges::binary_search(it->second->unlisted_names, name)) {
                continue;
            }
            unread.push_back(std::move(each));
        }
        if (unread.size() > kMaxFilesReadAgain) {
            unread.resize(kMaxFilesReadAgain);
            too_many = true;
        }
    }
    in_parallel(unread.size(), [&](size_t i) {
        auto& each = unread[i];
        std::string disk;
        if (!each.open) {
            auto text = read_file_text_optional(path_from_file_uri(each.uri));
            if (!text)
                return;
            disk = std::move(*text);
        }
        const std::string& text = each.open ? each.open->text : disk;
        each.left = names::unread_names(text, *each.graph, name);
        if (each.left.empty())
            return;
        for (const auto& reading : names::readings(text, each.left)) {
            const auto parsed = make_state(each.open ? each.open->uri : each.uri, reading.text);
            if (!parsed || !parsed->tree)
                continue;
            for (auto file : *document_names(*parsed)) {
                if (file.uri != each.uri)
                    continue;
                auto graph = std::make_shared<names::Graph>(*file.graph);
                const auto move_back = [&](auto& at) {
                    int shift = 0;
                    for (const auto& put : reading.inserted)
                        if (put.line == at.line && put.col < at.col)
                            shift += put.size;
                    at.col -= shift;
                };
                std::ranges::for_each(graph->uses, move_back);
                std::ranges::for_each(graph->decls, move_back);
                std::erase_if(each.left, [&, still = names::unread_names(text, *graph, name)](
                                             const auto& at) {
                    return std::ranges::none_of(
                        still, [&](const auto& other) { return other.offset == at.offset; });
                });
                file.graph = std::move(graph);
                file.again = true;
                each.again.push_back(std::move(file));
            }
            if (each.left.empty())
                break;
        }
        for (auto& at : each.left)
            at.name = at.macro = {}; // of a text that goes
    });
    for (auto& each : unread)
        std::ranges::move(each.again, std::back_inserter(files));

    const names::Project project(std::move(files));
    names::Resolver resolver(project);
    const auto opened_as = [&](std::string_view file) {
        const auto it = open.find(std::string(file));
        return it == open.end() ? std::string(file) : it->second->uri;
    };
    const auto place = [&](std::string_view file, int at) {
        return path_from_file_uri(opened_as(file)) + ":" + std::to_string(at);
    };
    const auto cannot_tell = [&](std::string_view file, int at) {
        if (rename_refusal && rename_refusal->empty())
            *rename_refusal = "cannot tell whose `" + name + "` is used at " + place(file, at) +
                              "; not renaming it, because that use may have to change too";
    };

    // What the name under the cursor means.
    std::vector<names::DeclRef> meant;
    bool written = false;
    const auto at_cursor = [&](const auto& each) {
        return each.line == target->line + 1 && each.col == target->col;
    };
    for (const bool again : {false, true}) {
        if (written)
            break;
        for (const auto shard : project.shards_of(own_uri)) {
            const auto& file = project.file(shard);
            if (file.again != again)
                continue;
            const auto& graph = *file.graph;
            const auto id = graph.find(name);
            const auto [first, last] = graph.declared(id);
            for (const auto* decl = first; decl != last; ++decl)
                if (at_cursor(*decl) && (*file.files)[decl->file] == own_uri) {
                    meant.push_back({shard, uint32_t(decl - graph.decls.data())});
                    written = true;
                }
        }
        if (written)
            break;
        // Of `.clk,` the signal here, which is what the cursor's own file declares.
        for (const auto form : {names::Form::Plain, names::Form::ImplicitPortValue,
                                names::Form::ImplicitPortName}) {
            for (const auto shard : project.shards_of(own_uri)) {
                const auto& file = project.file(shard);
                if (file.again != again)
                    continue;
                const auto [first, last] = file.graph->used(file.graph->find(name));
                for (const auto* use = first; use != last; ++use) {
                    if (!at_cursor(*use) || use->form != form)
                        continue;
                    written = true;
                    const auto answer = resolver.resolve(shard, *use);
                    if (answer.kind == names::Meaning::Unknown || answer.undeclared)
                        cannot_tell(own_uri, use->line);
                    meant.insert(meant.end(), answer.decls.begin(), answer.decls.end());
                }
            }
            if (!meant.empty())
                break;
        }
    }
    if (meant.empty())
        return {};

    ProjectFilter filter(inputs);
    const auto path_of = [&](names::DeclRef decl) {
        return path_from_file_uri(std::string(project.uri(decl)));
    };
    // A design unit the project declares twice is one name: which of the two a
    // use means is a matter of what is compiled.
    for (size_t i = 0, count = meant.size(); i < count; ++i)
        if (project.decl(meant[i]).scope == 0 && project.whole({meant[i].shard, 0}).scope == 0)
            for (const auto& twin : project.unit(name))
                if (project.decl(twin).kind == project.decl(meant[i]).kind &&
                    filter.project_of(path_of(twin)) == filter.project_of(path_of(meant[i])))
                    meant.push_back(twin);

    const auto found = resolver.references(meant, this_file_only ? own_uri : std::string_view{});

    std::unordered_set<std::string> projects{filter.project_of(state->normalized_path)};
    for (const auto& decl : meant)
        projects.insert(filter.project_of(path_of(decl)));
    std::vector<Location> result;
    const auto refuse = [&](const std::string& why) {
        if (rename_refusal && rename_refusal->empty())
            *rename_refusal = why + "; not renaming it";
    };
    // An override chain goes on in a library, or in another project.
    const auto asking = filter.project_of(state->normalized_path);
    std::set<std::string> owners; // the classes and design units `name` is of
    for (const auto& ref : found.family) {
        const auto& decl = project.decl(ref);
        const auto scope = project.whole({ref.shard, decl.scope});
        const auto owner = project.graph(scope.shard).text(project.scope(scope).name);
        if (!owner.empty())
            owners.emplace(owner);
        if (project.scope(scope).kind == names::ScopeKind::Class && !asking.empty() &&
            (decl.kind == names::DeclKind::Subroutine ||
             decl.kind == names::DeclKind::Prototype) &&
            filter.project_of(path_of(ref)) != asking)
            refuse("`" + name + "` is one link of an override chain that includes `" +
                   std::string(owner) + "::" + name + "`, declared outside this project at " +
                   place(project.uri(ref), decl.line));
    }
    for (const auto& each : found.places) {
        const auto& file = project.file(each.shard);
        const std::string at(each.use ? file.uri : (*file.files)[each.decl->file]);
        const int at_line = each.use ? each.use->line : each.decl->line;
        const int at_col = each.use ? each.use->col : each.decl->col;
        const auto macro = each.use ? each.use->macro : each.decl->macro;
        if (!filter.admits(path_from_file_uri(at), projects)) {
            refuse("`" + name + "` is also " + (each.use ? "used" : "declared") +
                   " in another project, at " + place(at, at_line));
            continue;
        }
        if (macro != names::kNone)
            refuse("the macro `" + std::string(file.graph->text(macro)) + "`, used at " +
                   place(at, at_line) + ", writes `" + name +
                   "` itself, which a rename cannot change");
        if (each.decl && !include_declaration)
            continue;
        result.push_back({opened_as(at), at_line - 1, at_col, at_line - 1,
                          at_col + lsp_column_width(name),
                          each.use ? ref_form(each.use->form) : RefForm::Plain});
    }
    if (rename_refusal && rename_refusal->empty()) {
        // `x.name` where nothing declares `x`: a macro that was not expanded can
        // have, and one that is given the class has declared one of it.
        for (const auto& each : found.undeclared) {
            const auto& file = project.file(each.shard);
            const auto names_owner = [&](const std::string& owner) {
                if (const auto it = open.find(file.uri); it != open.end())
                    return !names::unread_names(it->second->text, *file.graph, owner).empty();
                const auto it = indexes.find(file.uri);
                return it != indexes.end() && it->second &&
                       std::ranges::binary_search(it->second->unlisted_names, owner);
            };
            if (filter.admits(file.path, projects) && std::ranges::any_of(owners, names_owner))
                cannot_tell(file.uri, each.use->line);
        }
        for (const auto& each : found.doubts) {
            const auto& file = project.file(each.shard);
            if (!filter.admits(file.path, projects))
                continue;
            if (each.stated)
                refuse(each.why);
            else if (each.use->role == names::Role::Wildcard)
                refuse("`.*` at " + place(file.uri, each.use->line) + " connects `" + name +
                       "` by its name");
            else
                cannot_tell(file.uri, each.use->line);
            break;
        }
        for (const auto& each : unread)
            if (!each.left.empty() && filter.admits(path_from_file_uri(each.uri), projects)) {
                cannot_tell(each.uri, each.left.front().line);
                break;
            }
        if (too_many)
            refuse("too many files write the name `" + name + "` where it is not read");
    }
    sort_places(result);
    return result;
}
