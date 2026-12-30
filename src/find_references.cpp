// Find-references, rename and document highlight: what a name at a position
// means, and where else that is written.  See docs/dev/name-resolution.md.

#include "analyzer.hpp"
#include "cpu_budget.hpp"
#include "dynamic_file_index.hpp"
#include "include_search.hpp"
#include "index_cache.hpp"
#include "project_names.hpp"
#include "string_utils.hpp"
#include "unread_names.hpp"

#include <algorithm>
#include <atomic>
#include <functional>
#include <iostream>
#include <map>
#include <new>
#include <numeric>
#include <ranges>
#include <set>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace {

/// Files read again for the names their parse did not look at, at most.
constexpr size_t kMaxFilesReadAgain = 256;
/// Bytes of a file no index holds that is parsed for a rename, at most: a
/// netlist takes longer than anyone waits.
constexpr size_t kMaxParsedForRename = 8u << 20;
/// Such files, at most.
constexpr size_t kMaxNotIndexedForRename = 10000;

/// The name graphs of @p state's text and of the files it `include`s, its own
/// under its canonical uri.
std::vector<names::File> read_names(const DocumentState& state,
                                    const std::vector<names::CallText>* calls = nullptr,
                                    std::span<const names::KeptOut> kept_out = {}) {
    std::vector<names::File> files;
    const auto own = uri_from_path(state.normalized_path);
    for (auto& each : names::build(*state.tree, {}, calls, kept_out)) {
        const auto uri = each.uri == state.uri ? own : each.uri;
        if (own != state.uri) { // it is open under a symlinked path
            auto graph = std::make_shared<names::Graph>(*each.graph);
            std::ranges::replace(graph->files, state.uri, own);
            each.graph = std::move(graph);
        }
        files.push_back({uri, std::move(each.graph)});
    }
    return files;
}

} // namespace

std::shared_ptr<const std::vector<names::File>> document_names(const DocumentState& state) {
    std::call_once(state.names_once_, [&] {
        state.names_cache_ = std::make_shared<const std::vector<names::File>>(read_names(state));
    });
    return state.names_cache_;
}

std::optional<IdentifierAtPosition> name_in_state(const DocumentState& state,
                                                  const std::string& uri, int line, int col) {
    if (auto found = identifier_in_state(state, uri, line, col); found || !state.tree)
        return found;
    static const names::Graph nothing;
    const auto own = uri_from_path(state.normalized_path);
    const auto files = document_names(state);
    const auto it = std::ranges::find(*files, own, &names::File::uri);
    const auto& graph = it == files->end() ? nothing : *it->graph;
    const auto covers = [&](int at_line, int at_col, std::string_view name) {
        return at_line == line + 1 && at_col <= col && col <= at_col + lsp_column_width(name);
    };
    const auto answer = [&](int at_col, std::string_view name) {
        return IdentifierAtPosition{std::string(name), line, at_col,
                                    at_col + lsp_column_width(name)};
    };
    for (const auto& use : graph.uses) // next to a syntax error
        if (covers(use.line, use.col, graph.text(use.name)) && use.macro == names::kNone)
            return answer(use.col, graph.text(use.name));
    for (const auto& each : names::unread_names(state.text, graph))
        if (!each.wildcard && covers(each.line, each.col, each.name))
            return answer(each.col, each.name);
    return std::nullopt;
}

namespace {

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
    using Roots = std::set<std::string>;

    ProjectFilter(std::shared_ptr<const ProjectParseInputs> inputs, const names::Project& project)
        : inputs_(std::move(inputs)), project_(project) {}

    /// The project whose directory @p path is in, or nothing.
    std::string home(const std::string& path) {
        const auto slash = path.find_last_of("/\\");
        const auto dir = slash == std::string::npos ? std::string{} : path.substr(0, slash);
        const auto [it, added] = by_dir_.try_emplace(dir);
        if (added && inputs_)
            it->second = inputs_->project_root_for(std::filesystem::path(path)).string();
        return it->second;
    }
    /// The projects that have the file: the one around it, and those whose
    /// filelist names it or a file that `include`s it.
    const Roots& projects_of(std::string_view uri) {
        const auto [it, added] = by_uri_.try_emplace(std::string(uri));
        auto& roots = it->second;
        if (!added)
            return roots;
        for (const auto shard : project_.shards_of(uri))
            for (const auto project : project_.file(shard).projects)
                roots.emplace(project);
        const auto path = path_from_file_uri(it->first);
        if (auto root = home(path); !root.empty())
            roots.insert(std::move(root));
        return roots;
    }
    /// Says that @p uri, which the index does not have, is of @p projects too.
    void add(std::string_view uri, const Roots& projects) {
        projects_of(uri);
        by_uri_[std::string(uri)].insert(projects.begin(), projects.end());
    }
    /// Whether the file is of one of @p projects, or of none.
    bool admits(std::string_view uri, const Roots& projects) {
        const auto& own = projects_of(uri);
        return own.empty() || projects.empty() ||
               std::ranges::any_of(own, [&](const auto& root) { return projects.contains(root); });
    }

  private:
    std::shared_ptr<const ProjectParseInputs> inputs_;
    const names::Project& project_;
    std::unordered_map<std::string, std::string> by_dir_;
    std::unordered_map<std::string, Roots> by_uri_;
};

/// The macros of a project whose text writes a name, itself or by the macros it calls,
/// whatever branch of a conditional defines them.
class NameWriters {
  public:
    /// A file nobody indexed, and the hashes of its words, sorted.
    struct Outside {
        std::string uri;
        const std::vector<size_t>* words;
    };
    /// Of @p project, which has to outlive it, as have @p states, @p extra and the
    /// words of @p outside.
    NameWriters(const std::string& name, const names::Project& project,
                const std::vector<std::shared_ptr<const DocumentState>>& states,
                const std::vector<ExtraIndexInfo>& extra, const std::vector<Outside>& outside = {})
        : name_(name), project_(project) {
        std::unordered_set<std::string> open;
        for (const auto& state : states)
            if (auto uri = uri_from_path(state->normalized_path); open.insert(uri).second)
                sources_.push_back({std::move(uri), state.get(), nullptr, nullptr, {}, {}});
        for (const auto& each : extra)
            if (!open.contains(each.uri) && each.index)
                sources_.push_back({each.uri, nullptr, each.index.get(), nullptr, {}, {}});
        for (const auto& each : outside)
            sources_.push_back({each.uri, nullptr, nullptr, each.words, {}, {}});
        for (size_t i = 0; i < sources_.size(); ++i) {
            by_uri_.emplace(sources_[i].uri, i);
            by_name_[file_name(sources_[i].uri)].push_back(i);
        }
        // By name alone, what can write it; writes() tells which of them a file has.
        std::vector<std::string> todo{name};
        for (bool calls = false; !todo.empty(); calls = true) {
            std::vector<std::string> next;
            for (auto& source : sources_)
                for (const auto& word : todo) {
                    if (!source.has(word))
                        continue;
                    for (const auto& define : source.defines())
                        if (std::ranges::any_of(define.text.words, [&](const auto& each) {
                                return each.word == word && (each.call || !calls);
                            }) &&
                            defined_.try_emplace(define.name).second)
                            next.push_back(define.name);
                }
            todo = std::move(next);
        }
        if (defined_.empty())
            return;
        for (auto& source : sources_) {
            if (source.outside) {
                for (auto& [macro, uris] : defined_)
                    if (source.has(macro) &&
                        std::ranges::count(source.defines(), macro, &Define::name))
                        uris.insert(source.uri);
                continue;
            }
            const auto& index = source.open ? get_dynamic_index(*source.open) : *source.index;
            for (const auto& each : index.macro_references) {
                const auto it = defined_.find(each.name);
                if (it == defined_.end())
                    continue;
                const auto at = index.source_uri(each.file_id);
                if (each.defines)
                    it->second.insert(at.empty() ? source.uri : at);
                else if (at.empty() || at == source.uri)
                    calls_[source.uri].push_back({&it->first, each.line, each.col - 1});
            }
        }
    }

    /// Those that @p file calls where its graph has no such name of them; @p outside:
    /// that it can have from a file nobody indexed.
    names::Writers called_in(const names::File& file, bool outside = false) {
        names::Writers found;
        const auto it = calls_.find(file.uri);
        if (it == calls_.end())
            return found;
        const auto& graph = *file.graph;
        std::set<std::pair<int, int>> written;
        const bool wildcard = name_ == names::kWildcard;
        const auto id = graph.find(name_);
        for (const auto& use : graph.uses)
            if (use.macro != names::kNone &&
                (wildcard ? use.role == names::Role::Wildcard : use.name == id))
                written.emplace(use.line, use.col);
        for (const auto& decl : graph.decls)
            if (decl.macro != names::kNone && decl.name == id)
                written.insert(decl.call());
        std::optional<Reading> reading;
        std::set<const std::string*> asked;
        for (const auto& call : it->second) {
            if (written.contains({call.line, call.col}) || !asked.insert(call.macro).second)
                continue;
            if (!reading)
                reading.emplace(Reading{file, visible_from(file), {}, {}});
            if (outside && std::ranges::none_of(defined_.at(*call.macro), [&](const auto& uri) {
                    const auto at = by_uri_.find(uri);
                    return reading->visible.contains(uri) && at != by_uri_.end() &&
                           sources_[at->second].outside;
                }))
                continue;
            if (const auto& how = writes(*reading, *call.macro); !how.empty())
                for (auto& each : found.emplace(*call.macro, how).first->second)
                    each.wildcard = wildcard;
        }
        return found;
    }

    /// @p files and what they `include`, in any branch of a conditional.
    std::unordered_set<std::string> included_by(const std::set<std::string_view>& files) {
        std::unordered_set<std::string> found;
        for (const auto file : files)
            found.merge(visible_from({std::string(file), {}}));
        return found;
    }

  private:
    struct Define {
        std::string name;
        names::WrittenBy text;
    };
    static std::string file_name(std::string_view path) {
        return std::string(path.substr(path.rfind('/') + 1)); // npos + 1 is 0
    }
    struct Source {
        std::string uri;
        const DocumentState* open;
        const SyntaxIndex* index;           ///< of a closed file
        const std::vector<size_t>* outside; ///< the words of one nobody indexed
        std::optional<std::vector<Define>> read;
        std::vector<std::string> included; ///< by one nobody indexed, once it is read

        bool has(const std::string& word) const {
            if (outside)
                return std::ranges::binary_search(*outside,
                                                  std::hash<std::string_view>{}(word));
            return open ? open->text.find(word) != std::string::npos
                        : std::ranges::binary_search(index->macro_words, word);
        }
        std::vector<std::string> includes() {
            if (outside)
                defines();
            auto found = outside ? included
                         : open  ? names::includes_in(open->text)
                                 : index->includes_named;
            for (auto& each : found)
                each = names::included_path(each);
            return found;
        }
        std::span<const std::string> dependencies() const {
            if (outside)
                return {};
            return open ? open->include_dependencies : index->include_dependencies;
        }
        const std::vector<Define>& defines() {
            if (read)
                return *read;
            read.emplace();
            const auto disk = open ? std::nullopt : read_file_text_optional(path_from_file_uri(uri));
            if (outside && disk)
                included = names::includes_in(*disk);
            if (open || disk)
                names::each_define(names::without_comments(open ? open->text : *disk),
                                   [&](const names::DefineText& define) {
                                       read->push_back({std::string(define.name),
                                                        names::written_by(define)});
                                   });
            return *read;
        }
    };
    /// What the macros mean in one file.
    struct Reading {
        const names::File& file;
        std::unordered_set<std::string> visible;
        std::unordered_map<std::string, std::vector<names::Writes>> writes;
        /// By macro and parameter.
        std::map<std::pair<std::string, size_t>, names::Before> used;
    };

    names::File file_at(const std::string& uri) const {
        names::File at{uri, {}};
        if (const auto shards = project_.shards_of(uri); !shards.empty())
            at.projects = project_.file(shards.front()).projects;
        return at;
    }
    /// Of @p uris the one that @p file is read with when nothing else tells, as in
    /// MacroDefinitions; the first of equals.
    template <typename Uris> const std::string* nearest(const names::File& file, const Uris& uris) {
        const std::string* found = nullptr;
        std::optional<decltype(file.nearness(file))> best;
        for (const std::string& uri : uris)
            if (const auto now = file.nearness(file_at(uri));
                !best || now > *best || (now == *best && uri < *found)) {
                found = &uri;
                best = now;
            }
        return found;
    }
    /// @p file and what it `include`s, in any branch of a conditional.
    std::unordered_set<std::string> visible_from(const names::File& file) {
        std::unordered_set<std::string> seen{file.uri};
        std::vector<std::string> todo{file.uri};
        const auto add = [&](const std::string& uri) {
            if (seen.insert(uri).second)
                todo.push_back(uri);
        };
        std::vector<std::string> read; // by a parse, or found for an `include`
        while (!todo.empty()) {
            const auto it = by_uri_.find(todo.back());
            todo.pop_back();
            if (it == by_uri_.end())
                continue;
            auto& source = sources_[it->second];
            for (const auto& uri : source.dependencies()) {
                read.push_back(uri);
                add(uri);
            }
            for (const auto& path : source.includes()) {
                const auto is = [&](const std::string& uri) { return names::is_included_as(uri, path); };
                // One that a parse found under this name, and not a longer one.
                const auto is_read = [&](const std::string& uri) {
                    return is(uri) && std::ranges::none_of(source.includes(), [&](const auto& other) {
                               return other.size() > path.size() && names::is_included_as(uri, other);
                           });
                };
                const auto all = by_name_.find(file_name(path));
                if (all == by_name_.end() || std::ranges::any_of(read, is_read))
                    continue;
                std::vector<std::string> uris;
                for (const auto i : all->second)
                    if (is(sources_[i].uri))
                        uris.push_back(sources_[i].uri);
                if (const auto* uri = nearest(file, uris)) {
                    read.push_back(*uri);
                    add(*uri);
                }
            }
        }
        return seen;
    }
    /// The files that define @p macro.
    const std::set<std::string>& definers(const std::string& macro) {
        if (const auto it = defined_.find(macro); it != defined_.end())
            return it->second;
        const auto [it, added] = others_.try_emplace(macro);
        if (!added)
            return it->second;
        for (auto& source : sources_) {
            if (source.outside) {
                if (source.has(macro) && std::ranges::count(source.defines(), macro, &Define::name))
                    it->second.insert(source.uri);
                continue;
            }
            const auto& index = source.open ? get_dynamic_index(*source.open) : *source.index;
            for (const auto& each : index.macro_references)
                if (each.defines && each.name == macro) {
                    const auto at = index.source_uri(each.file_id);
                    it->second.insert(at.empty() ? source.uri : at);
                }
        }
        return it->second;
    }
    /// The definitions of @p macro that a file can see, or if there are none, those of
    /// the file it is read with.
    std::vector<const Define*> definitions(const Reading& in, const std::string& macro) {
        std::vector<const Define*> found;
        const auto look = [&](const std::string& uri) {
            if (const auto at = by_uri_.find(uri); at != by_uri_.end())
                for (const auto& define : sources_[at->second].defines())
                    if (define.name == macro)
                        found.push_back(&define);
        };
        const auto& uris = definers(macro);
        for (const auto& uri : uris)
            if (in.visible.contains(uri))
                look(uri);
        if (found.empty())
            if (const auto* uri = nearest(in.file, uris))
                look(*uri);
        return found;
    }
    names::Before before(Reading& in, const names::Stands& at) {
        if (at.macro.empty())
            return at.before;
        const auto now = used(in, at.macro, at.argument);
        return now == names::Before::Nothing ? at.before : now;
    }
    /// What stands before the parameter @p param where the text of @p macro uses it.
    names::Before used(Reading& in, const std::string& macro, size_t param) {
        // Of one that ends up in itself nothing is known.
        const auto [it, added] = in.used.try_emplace({macro, param}, names::Before::Dot);
        if (!added)
            return it->second;
        const auto all = definitions(in, macro);
        if (all.empty())
            return it->second;
        auto most = names::Before::Other;
        for (const auto* define : all)
            if (param < define->text.params.size())
                for (const auto& at : define->text.params[param])
                    most = std::max(most, before(in, at));
        return it->second = most;
    }
    /// How @p macro can write the name.
    const std::vector<names::Writes>& writes(Reading& in, const std::string& macro) {
        if (const auto it = in.writes.find(macro); it != in.writes.end())
            return it->second;
        // Of it and all it calls at once: the text of each is looked at until none
        // has more to say.
        struct Text {
            const std::string* macro;
            const names::Written* word;
            names::Before before;
        };
        std::vector<Text> texts;
        std::vector<std::string> todo{macro};
        std::unordered_set<std::string> now{macro};
        while (!todo.empty()) {
            const auto next = std::move(todo.back());
            todo.pop_back();
            const auto& name = *now.find(next);
            for (const auto* define : definitions(in, next))
                for (const auto& word : define->text.words) {
                    if (word.call ? !defined_.contains(word.word) : word.word != name_)
                        continue;
                    auto how = before(in, word.at);
                    if (how == names::Before::Nothing && word.param >= 0)
                        how = used(in, next, size_t(word.param));
                    texts.push_back({&name, &word, how});
                    if (word.call && !in.writes.contains(word.word) && now.insert(word.word).second)
                        todo.push_back(word.word);
                }
        }
        for (const auto& each : now)
            in.writes.try_emplace(each);
        for (bool again = true; again;) {
            again = false;
            for (const auto& [name, word, before] : texts) {
                auto& all = in.writes.at(*name);
                const auto add = [&](names::Before how) {
                    const names::Writes each{how, word->param};
                    if (std::ranges::find(all, each) == all.end()) {
                        all.push_back(each);
                        again = true;
                    }
                };
                if (!word->call) {
                    add(before);
                    continue;
                }
                const auto called = in.writes.at(word->word); // `all` can be of the same
                for (const auto& how : called) {
                    const auto param = size_t(how.param);
                    if (how.param < 0 || param >= word->given.size() || !word->given[param])
                        add(how.before == names::Before::Nothing ? before : how.before);
                }
            }
        }
        return in.writes.at(macro);
    }

    struct Call {
        const std::string* macro;
        int line, col; ///< of its backtick
    };
    const std::string& name_;
    const names::Project& project_;
    std::vector<Source> sources_;
    std::unordered_map<std::string, size_t> by_uri_;
    std::unordered_map<std::string, std::vector<size_t>> by_name_; ///< without directory
    /// The macros that can write it, and the files that define each.
    std::unordered_map<std::string, std::set<std::string>> defined_;
    std::unordered_map<std::string, std::set<std::string>> others_; ///< see definers()
    std::unordered_map<std::string, std::vector<Call>> calls_;
};

/// Those that write a name and those that write a `.*`, which can use it.
class UseWriters {
  public:
    UseWriters(const std::string& name, const names::Project& project,
               const std::vector<std::shared_ptr<const DocumentState>>& states,
               const std::vector<ExtraIndexInfo>& extra,
               const std::vector<NameWriters::Outside>& outside = {})
        : name_(name, project, states, extra, outside),
          wildcard_(names::kWildcard, project, states, extra, outside) {}
    /// As NameWriters::called_in().
    names::Writers called_in(const names::File& file, bool outside = false) {
        auto found = name_.called_in(file, outside);
        for (auto& [macro, how] : wildcard_.called_in(file, outside))
            std::ranges::move(how, std::back_inserter(found[macro]));
        return found;
    }
    std::unordered_set<std::string> included_by(const std::set<std::string_view>& files) {
        return name_.included_by(files);
    }

  private:
    NameWriters name_, wildcard_;
};

/// A file that writes a name where its parse did not look.
struct Unread {
    std::string uri;
    std::vector<names::File> again;
    std::vector<names::UnreadName> left;
    bool failed{true}; ///< until it is read
    std::shared_ptr<const DocumentState> open;
    std::shared_ptr<const names::Graph> graph;
    std::vector<std::string_view> projects;
    names::Writers writers{}; ///< that it calls
    names::Includes includes{}; ///< see NotFollowed
    bool outside{false};        ///< nobody read it before: `graph` is empty
    bool renaming{true};        ///< what uses the name without writing it counts
    std::shared_ptr<const names::Words> with_port{}; ///< see names::unread_uses()
};

/// What is unread in @p text of @p each when its parse is @p graph.
std::vector<names::UnreadName> unread_in(const Unread& each, std::string_view text,
                                         const names::Graph& graph, const std::string& name) {
    return each.renaming ? names::unread_uses(text, graph, name, each.writers, each.with_port.get())
                         : names::unread_names(text, graph, name);
}

/// The design units that can have a port called @p name, for names::unread_uses(): those
/// that a graph has one of, and of the files of which @p is_hidden, where one can be that
/// no graph has, each unit and each of the names that @p unread_of gives.
/// None if one is of no unit that is known.
std::shared_ptr<const names::Words>
with_port(const names::Project& project, const std::string& name,
          const std::function<bool(const names::File&)>& is_hidden,
          const std::function<std::vector<std::string>(const names::File&)>& unread_of) {
    auto found = std::make_shared<names::Words>();
    bool known = true;
    const auto unit = [&](uint32_t shard, names::Id scope) {
        for (;;) {
            const auto at = project.whole({shard, scope});
            const auto& each = project.scope(at);
            if (each.kind == names::ScopeKind::Module || each.kind == names::ScopeKind::Interface)
                found->insert(
                    std::hash<std::string_view>{}(project.graph(at.shard).text(each.name)));
            known &= each.kind != names::ScopeKind::Elsewhere;
            if (each.parent == names::kNone)
                return;
            shard = at.shard;
            scope = each.parent;
        }
    };
    std::vector<bool> hidden(project.files().size());
    for (size_t i = 0; i < hidden.size(); ++i)
        if (const auto& file = project.files()[i]; is_hidden(file)) {
            hidden[i] = true;
            for (const auto& each : unread_of(file))
                found->insert(std::hash<std::string_view>{}(each));
        }
    for (uint32_t i = 0; i < project.shards().size(); ++i) {
        const auto& graph = project.graph(i);
        const auto [first, last] = graph.declared(graph.find(name));
        for (const auto* decl = first; decl != last; ++decl)
            if (decl->kind == names::DeclKind::Port)
                unit(i, decl->scope);
        if (hidden[project.shards()[i].file])
            for (names::Id scope = 0; scope < graph.scopes.size(); ++scope)
                if (const auto kind = graph.scopes[scope].kind; scope == 0 ||
                                                                kind == names::ScopeKind::Module ||
                                                                kind == names::ScopeKind::Interface)
                    unit(i, scope);
    }
    return known ? std::move(found) : nullptr;
}

/// Whether @p use can mean a name that no scope around it declares.
bool stands_dotted(const names::Use& use) {
    using names::Role;
    return use.role != Role::Plain && use.role != Role::Path && use.role != Role::Type &&
           use.role != Role::PatternKey && use.role != Role::Given && use.role != Role::Skipped;
}

/// The `include`s of one file that its parse did not follow and that lead to a file
/// with a name in it: what the name means in that place is not known.
struct NotFollowed {
    std::string uri;
    std::vector<std::string_view> projects;
    size_t file{npos}; ///< of the project's, or npos: nobody indexed it
    names::Includes includes{};
    bool writes{false}; ///< nobody indexed it, and it has the name itself
    static constexpr size_t npos = size_t(-1);
};
struct AllNotFollowed {
    std::vector<NotFollowed> files;
    /// By file, those it `include`s, followed or not, that lead to one with the name.
    std::unordered_map<std::string, std::vector<std::string>> next;
    /// Files nobody indexed, with the name or not, and the projects of what leads there.
    std::map<std::string, std::set<std::string>> outside;

    /// Whether @p is is true of @p from, or of a file it leads to.
    template <typename Is> bool leads_to(const std::string& from, const Is& is) const {
        std::set<std::string> seen{from};
        std::vector<std::string> todo{from};
        while (!todo.empty()) {
            const auto uri = std::move(todo.back());
            todo.pop_back();
            if (is(uri))
                return true;
            if (const auto it = next.find(uri); it != next.end())
                for (const auto& each : it->second)
                    if (seen.insert(each).second)
                        todo.push_back(each);
        }
        return false;
    }
};
/// Whether a use of @p name in @p scope of @p graph can mean what is around the `include`
/// of the file: nothing is around a package, but a module is nested in the one that has
/// the `include` and sees the names there.
bool sees_outside(const names::Graph& graph, names::Id scope, names::Id name) {
    for (; scope != names::kNone && scope != 0; scope = graph.scopes[scope].parent) {
        if (graph.scopes[scope].kind == names::ScopeKind::Package)
            return false;
        if (const auto [first, last] = graph.declared(scope, name); first != last)
            return false;
    }
    return true;
}
/// Whether what @p scope of @p graph declares is of the scope that has the `include`.
bool declares_outside(const names::Graph& graph, names::Id scope) {
    using names::ScopeKind;
    for (; scope != names::kNone && scope != 0; scope = graph.scopes[scope].parent)
        if (const auto kind = graph.scopes[scope].kind; kind == ScopeKind::Package ||
                                                        kind == ScopeKind::Module ||
                                                        kind == ScopeKind::Interface)
            return false;
    return true;
}
/// Those of the files of @p project, and of what only they lead to.  @p includes_of
/// gives names::includes_in() of a file, @p text_of its text, and @p writes_unread
/// whether it has the name where its parse did not look.  @p renaming: a `.*` counts
/// like the name.
AllNotFollowed
not_followed(const names::Project& project, const std::string& name, IncludeSearch& search,
             const std::function<const std::vector<std::string>&(const names::File&)>& includes_of,
             const std::function<bool(const names::File&)>& writes_unread, bool renaming,
             const std::function<std::string(const std::string& uri)>& text_of) {
    const auto& files = project.files();
    const auto unread_in = [&](std::string_view text, const names::Graph& graph) {
        return renaming ? names::unread_uses(text, graph, name)
                        : names::unread_names(text, graph, name);
    };
    const auto base = [](std::string_view path) {
        size_t at = path.size();
        while (at > 0 && path[at - 1] != '/' && path[at - 1] != '\\' && path[at - 1] != '"' &&
               path[at - 1] != '<')
            --at;
        return path.substr(at);
    };
    std::vector<NotFollowed> all;
    std::unordered_map<std::string_view, size_t> by_uri;
    for (size_t i = 0; i < files.size(); ++i) {
        all.push_back({files[i].uri, files[i].projects, i});
        by_uri.emplace(files[i].uri, i);
    }
    struct Edge {
        size_t by;
        std::string spelling; ///< empty for one that is followed
    };
    std::unordered_map<size_t, std::vector<Edge>> edges; // by what is `include`d
    std::unordered_map<std::string, size_t> outside;
    const auto look = [&](size_t by, const std::vector<std::string>& spellings,
                          const std::vector<std::string_view>& followed) {
        // By the file name first: a search asks the disk.
        std::map<std::string, std::vector<std::string_view>> found;
        const auto bases = [&](const auto& paths) {
            std::vector<std::string_view> of;
            for (const auto& each : paths)
                of.push_back(base(each));
            return of;
        };
        // What a macro names is one of those that are followed, and not known.
        const bool by_macro = std::ranges::any_of(
            spellings, [](const auto& each) { return each.starts_with('`'); });
        const auto read = bases(followed), written = bases(spellings);
        for (size_t i = 0; i < spellings.size(); ++i) {
            const auto& each = spellings[i];
            if (each.starts_with('`') ||
                (!by_macro && std::ranges::count(read, written[i]) >=
                                  std::ranges::count(written, written[i])))
                continue;
            if (auto uri = search.find({all[by].uri, each.substr(1), each.front() == '<', {}});
                !uri.empty() && uri != all[by].uri)
                found[std::move(uri)].push_back(each);
        }
        for (const auto& [uri, as] : found) {
            if (!by_macro && size_t(std::ranges::count(followed, uri)) >= as.size())
                continue;
            size_t to = 0;
            if (const auto it = by_uri.find(uri); it != by_uri.end()) {
                to = it->second;
            } else {
                const auto [at, added] = outside.try_emplace(uri, all.size());
                if (added)
                    all.push_back({uri, all[by].projects});
                to = at->second;
            }
            for (const auto each : as)
                edges[to].push_back({by, std::string(each)});
        }
    };
    std::vector<bool> leads(files.size(), false), dotted(files.size(), false);
    std::vector<size_t> todo, unread;
    std::vector<std::string_view> followed;
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& graph = *files[i].graph;
        const auto id = graph.find(name);
        followed.clear();
        for (const auto& each : graph.includes) {
            const auto& uri = graph.files[each.file];
            followed.push_back(uri);
            if (const auto it = by_uri.find(uri);
                it != by_uri.end() && it->second != i && sees_outside(graph, each.scope, id))
                edges[it->second].push_back({i, {}});
        }
        if (const auto& spellings = includes_of(files[i]); !spellings.empty())
            look(i, spellings, followed);
        const auto [use, last_use] = graph.used(id);
        const auto [decl, last_decl] = graph.declared(id);
        const auto open = [&](const names::Use& at) {
            return sees_outside(graph, at.scope, stands_dotted(at) ? names::kNone : id);
        };
        const auto declares = [&](const auto& at) { return declares_outside(graph, at.scope); };
        const auto [nameless, last_nameless] = graph.used(graph.find(""));
        const bool connects =
            renaming && std::any_of(nameless, last_nameless, [&](const names::Use& at) {
                return at.role == names::Role::Wildcard && at.qualifier != names::kNone && open(at);
            });
        if (writes_unread(files[i]))
            unread.push_back(i);
        if (!connects && std::none_of(use, last_use, open) &&
            std::none_of(decl, last_decl, declares))
            continue;
        leads[i] = true;
        dotted[i] = connects ||
                    std::any_of(decl, last_decl, [](const auto& at) { return at.scope == 0; }) ||
                    std::any_of(use, last_use,
                                [&](const auto& at) { return open(at) && stands_dotted(at); });
        todo.push_back(i);
    }
    for (size_t i = files.size(); i < all.size(); ++i) { // grows
        const auto text = text_of(all[i].uri);
        look(i, names::includes_in(text), {});
        all[i].writes = !unread_in(text, {}).empty();
    }
    leads.resize(all.size());
    dotted.resize(all.size());
    for (const auto i : unread) {
        if (!edges.contains(i))
            continue;
        const auto text = text_of(all[i].uri);
        if (std::ranges::all_of(unread_in(text, *files[i].graph),
                                [&](const auto& at) { return names::in_package(text, at.offset); }))
            continue;
        leads[i] = dotted[i] = true;
        todo.push_back(i);
    }
    for (bool again = true; again;) {
        again = false;
        for (const auto& [to, all_by] : edges)
            if (all[to].file == NotFollowed::npos)
                for (const auto& edge : all_by)
                    for (const auto project : all[edge.by].projects)
                        if (std::ranges::find(all[to].projects, project) == all[to].projects.end()) {
                            all[to].projects.push_back(project);
                            again = true;
                        }
    }
    for (size_t i = files.size(); i < all.size(); ++i)
        if (all[i].writes) {
            leads[i] = dotted[i] = true;
            todo.push_back(i);
        }
    std::unordered_map<std::string, std::vector<std::string>> next;
    std::set<std::pair<size_t, std::string>> in_package;
    while (!todo.empty()) {
        const auto to = todo.back();
        todo.pop_back();
        const auto it = edges.find(to);
        if (it == edges.end())
            continue;
        for (const auto& [by, spelling] : it->second) {
            bool settled = false; // what a file around `by` means by it
            if (!spelling.empty()) {
                const auto [known, added] = all[by].includes.try_emplace(spelling);
                known->second = {all[to].uri, known->second.dotted || dotted[to]};
                if (added && edges.contains(by)) {
                    const auto text = text_of(all[by].uri);
                    settled = true;
                    names::each_include(text, [&](size_t at, std::string_view as) {
                        settled = settled && (as != spelling || names::in_package(text, at));
                    });
                    if (settled)
                        in_package.emplace(by, spelling);
                }
                settled = in_package.contains({by, spelling});
            }
            next[all[by].uri].push_back(all[to].uri);
            if (settled)
                continue;
            if (!leads[by] || (dotted[to] && !dotted[by])) {
                leads[by] = true;
                dotted[by] = dotted[by] || dotted[to];
                todo.push_back(by);
            }
        }
    }
    AllNotFollowed result;
    result.next = std::move(next);
    // What nobody indexed is read as a part of the files that are.  In a package of its
    // own it is no part of one, and is left_behind()'s; but nobody knows what one that
    // is indexed is in there.
    std::unordered_set<std::string> reached;
    for (size_t i = 0; i < files.size(); ++i)
        if (!all[i].includes.empty())
            result.leads_to(all[i].uri, [&](const auto& uri) {
                reached.insert(uri);
                return false;
            });
    for (size_t i = files.size(); i < all.size(); ++i) {
        result.outside[all[i].uri].insert(all[i].projects.begin(), all[i].projects.end());
        if (reached.contains(all[i].uri))
            continue;
        all[i].writes = false;
        std::erase_if(all[i].includes, [&](const auto& each) {
            return !result.leads_to(each.second.file,
                                    [&](const auto& uri) { return by_uri.contains(uri); });
        });
    }
    std::erase_if(all, [](const auto& each) { return each.includes.empty() && !each.writes; });
    result.files = std::move(all);
    return result;
}

/// What a name in doubt or read by nobody can mean, from where it stands.
struct Seen {
    std::set<std::string_view> own_files;
    names::Project::Reach reach{names::Project::Reach::Never};
    std::set<names::Project::Reach> each_reach;
    bool port{false}; ///< which a `.*` anywhere can connect
    /// What the files of its own `include`, in any branch, for from(UnreadName).
    std::unordered_set<std::string> included;

    Seen(const names::Project& project, const std::set<names::DeclRef>& family) {
        for (const auto& ref : family) {
            const auto scope = project.whole({ref.shard, project.decl(ref).scope});
            port |= project.decl(ref).kind == names::DeclKind::Port;
            each_reach.insert(project.reach(ref));
            reach = *each_reach.rbegin();
            own_files.insert(project.uri(ref));
            for (const auto& part : project.parts(scope))
                own_files.insert(project.file(part.shard).uri);
        }
        // It can be the scope that goes on where nobody knows which one does.
        for (uint32_t i = 0; i < project.shards().size(); ++i) {
            const auto& graph = project.graph(i);
            for (const auto& each : graph.goes_on)
                if (own_files.contains(graph.files[each.file]))
                    for (const auto& part : project.parts({i, each.scope}))
                        own_files.insert(project.file(part.shard).uri);
        }
    }
    bool from(std::string_view file, bool dotted) const {
        return own_files.contains(file) || reach >= names::Project::Reach::Member ||
               (reach == names::Project::Reach::Dotted && dotted);
    }
    /// What nobody read, @p at of @p file.
    bool from(std::string_view file, const names::UnreadName& at) const {
        using Reach = names::Project::Reach;
        if (at.wildcard) // it connects a port, or what is seen where it stands
            return port || own_files.contains(file) || included.contains(std::string(file)) ||
                   each_reach.contains(Reach::Anywhere);
        if ((at.writer.empty() && !at.includes) || at.dotted)
            return from(file, at.dotted);
        return own_files.contains(file) || included.contains(std::string(file)) ||
               each_reach.contains(Reach::Anywhere) ||
               (at.key && each_reach.contains(Reach::Member)) ||
               (at.binds && each_reach.contains(Reach::Bound)) ||
               (at.inherits && each_reach.contains(Reach::Inherited));
    }
    bool from(std::string_view file, const names::Use& use) const {
        return from(file, stands_dotted(use));
    }
};

/// Whether the parser gave up on @p file and it can hold a use of @p name that
/// nobody saw: a macro it calls writes that, or a macro can have declared what
/// stands before the name in its own text.
bool can_write(const names::File& file, const Seen& seen, const std::string& name,
               const names::Project& project, names::Resolver& resolver) {
    if (!file.gave_up_with || seen.reach == names::Project::Reach::Never)
        return false;
    bool written = false;
    names::each_word(*file.gave_up_with, [&](std::string_view word) { written |= word == name; });
    if (written)
        return true;
    for (const auto shard : project.shards_of(file.uri)) {
        const auto& graph = project.graph(shard);
        const auto id = graph.find(name);
        if (id == names::kNone) // uses without a name have that one
            continue;
        const auto [first, last] = graph.used(id);
        for (const auto* use = first; use != last; ++use)
            if (resolver.resolve(shard, *use).kind != names::Meaning::Found)
                return true;
    }
    return false;
}

/// Adds to @p meant what its project declares a second time.
void add_twins(std::vector<names::DeclRef>& meant, const std::string& name,
               const names::Project& project, ProjectFilter& filter) {
    const auto together = [&](names::DeclRef a, names::DeclRef b) {
        return filter.admits(project.uri(a), filter.projects_of(project.uri(b)));
    };
    // Once for all that a file, which can be in many texts, has of a unit.
    std::set<std::tuple<std::string_view, std::string_view, int>> done;
    const auto is_new = [&](names::DeclRef ref, std::string_view unit, auto kind) {
        return done.emplace(project.uri(ref), unit, int(kind)).second;
    };
    std::set<names::DeclRef> have(meant.begin(), meant.end());
    // A design unit the project declares twice is one name: which of the two a
    // use means is a matter of what is compiled.
    for (size_t i = 0, count = meant.size(); i < count; ++i)
        if (project.whole({meant[i].shard, project.decl(meant[i]).scope}).scope == 0 &&
            is_new(meant[i], "", project.decl(meant[i]).kind))
            for (const auto& twin : project.unit(name))
                if (project.decl(twin).kind == project.decl(meant[i]).kind &&
                    together(twin, meant[i]) && have.insert(twin).second)
                    meant.push_back(twin);
    // So is what others see of it: a port, a name of a package.
    for (size_t i = 0, count = meant.size(); i < count; ++i) {
        const auto& decl = project.decl(meant[i]);
        const auto scope = project.whole({meant[i].shard, decl.scope});
        const auto kind = project.scope(scope).kind;
        const auto unit = project.graph(scope.shard).text(project.scope(scope).name);
        if (kind != names::ScopeKind::Package && kind != names::ScopeKind::Interface &&
            !(kind == names::ScopeKind::Module &&
              (decl.kind == names::DeclKind::Port || decl.kind == names::DeclKind::Parameter ||
               decl.kind == names::DeclKind::TypeParameter)))
            continue;
        if (!is_new(meant[i], unit, kind))
            continue;
        for (const auto& twin : project.unit(unit)) {
            const auto inner = project.decl(twin).inner;
            if (inner == names::kNone || project.scope({twin.shard, inner}).kind != kind ||
                !together(twin, meant[i]))
                continue;
            for (const auto& part : project.parts(project.whole({twin.shard, inner}))) {
                const auto& graph = project.graph(part.shard);
                const auto [first, last] = graph.declared(part.scope, graph.find(name));
                for (const auto* each = first; each != last; ++each)
                    if (const names::DeclRef ref{part.shard, uint32_t(each - graph.decls.data())};
                        have.insert(ref).second)
                        meant.push_back(ref);
            }
        }
    }
}

/// Where in @p extra each file is.  A listed file that another `include`s is there
/// twice when it does not read the same on its own: last as it is read there.
std::unordered_map<std::string, size_t> places_of(const std::vector<ExtraIndexInfo>& extra) {
    std::unordered_map<std::string, size_t> places;
    for (size_t i = 0; i < extra.size(); ++i)
        if (const auto& index = extra[i].index; index && index->names)
            places.insert_or_assign(extra[i].uri, i);
    return places;
}

std::vector<names::File>
project_files(const std::vector<std::shared_ptr<const DocumentState>>& states,
              const std::vector<ExtraIndexInfo>& extra,
              const std::unordered_map<std::string, size_t>& places) {
    std::vector<names::File> files, included;
    std::unordered_set<std::string> have;
    for (const auto& each : states) {
        const auto own = uri_from_path(each->normalized_path);
        if (!have.insert(own).second)
            continue;
        // As it is read where it is `include`d, open or not: by itself a buffer cannot say
        // what a text means that goes on in a scope of another file, or ends one.
        std::shared_ptr<const names::Graph> indexed;
        if (const auto it = places.find(own); it != places.end()) {
            const auto digest = IndexCache::digest_source_buffer(each->text);
            if (const auto& index = *extra[it->second].index;
                index.text_digest == std::pair{digest.lo, digest.hi})
                indexed = index.names;
        }
        for (const auto& file : *document_names(*each))
            if (file.uri != own)
                included.push_back(file);
            else
                files.push_back(indexed ? names::File{own, indexed} : file);
    }
    files.reserve(files.size() + extra.size());
    for (size_t i = 0; i < extra.size(); ++i)
        if (const auto it = places.find(extra[i].uri);
            it != places.end() && it->second == i && have.insert(extra[i].uri).second)
            files.push_back({extra[i].uri, extra[i].index->names});
    // A header nothing has indexed yet.
    for (auto& file : included)
        if (have.insert(file.uri).second)
            files.push_back(std::move(file));
    return files;
}

/// The macros a project defines that some files of it call without having read
/// the definition: a tool gives a file what the files before it have defined.
class MacroDefinitions {
  public:
    /// Of a project, whose parts it is given have to outlive it.
    MacroDefinitions(const std::vector<names::File>& files,
                     const std::vector<std::shared_ptr<const DocumentState>>& states,
                     const std::vector<ExtraIndexInfo>& extra)
        : states_(states), extra_(extra) {
        for (const auto& file : files)
            projects_.emplace(file.uri, file.projects);
        for (const auto& state : states)
            open_.emplace(state->uri, state);
    }
    /// Finds the macros @p lacking lack, and what those call.
    void find(const std::vector<names::File*>& lacking) {
        std::vector<std::string> todo;
        const auto want = [&](const std::string& macro) {
            if (by_name_.try_emplace(macro).second)
                todo.push_back(macro);
        };
        for (const auto* file : lacking)
            std::ranges::for_each(file->graph->unexpanded, want);
        if (todo.empty())
            return;
        const auto text_of = [&](const std::string& uri) -> const std::string& {
            if (const auto it = open_.find(uri); it != open_.end())
                return it->second->text;
            const auto [it, added] = texts_.try_emplace(uri);
            if (added)
                it->second = read_file_text_optional(path_from_file_uri(uri)).value_or("");
            return it->second;
        };
        while (!todo.empty()) { // and what those call
            const std::unordered_set<std::string> now(todo.begin(), todo.end());
            todo.clear();
            const auto look = [&](const SyntaxIndex& index, const std::string& file) {
                for (const auto& macro : index.macros) {
                    if (!now.contains(macro.name))
                        continue;
                    auto uri = index.source_uri(macro.file_id);
                    if (uri.empty())
                        uri = file;
                    auto& all = by_name_[macro.name];
                    if (std::ranges::any_of(all, [&](const Definition& each) {
                            return each.file.uri == uri && each.line == macro.line;
                        }))
                        continue;
                    auto text = names::define_on(text_of(uri), macro.line);
                    if (text.empty())
                        continue;
                    auto calls = names::macros_called(text);
                    names::File at{uri, {}};
                    if (const auto it = projects_.find(uri); it != projects_.end())
                        at.projects = it->second;
                    all.push_back({std::move(at), macro.line, std::move(text), calls});
                    std::ranges::for_each(calls, want);
                }
            };
            for (const auto& state : states_)
                look(get_dynamic_index(*state), state->uri);
            for (const auto& each : extra_)
                if (!open_.contains(each.uri))
                    look(each.index_ref(), each.uri);
        }
    }

    struct Text {
        std::string text;
        int lines{0};
        /// Where each definition in `text` is from.
        struct Part {
            int first{0}, line{0};
            std::string uri;
            bool operator==(const Part&) const = default;
        };
        std::vector<Part> parts;
        /// The text, and where it is from.
        std::string key() const {
            auto result = text;
            for (const auto& part : parts)
                result += '\n' + std::to_string(part.line) + ' ' + part.uri;
            return result;
        }
    };
    /// The definitions @p file lacks: of several of one name, the nearest.
    Text of(const names::File& file) const {
        Text result;
        std::set<std::string> have;
        std::vector<std::string> todo = file.graph->unexpanded;
        while (!todo.empty()) {
            const auto name = std::move(todo.back());
            todo.pop_back();
            const auto it = by_name_.find(name);
            if (it == by_name_.end() || it->second.empty() || !have.insert(name).second)
                continue;
            const auto best =
                std::ranges::min_element(it->second, [&](const Definition& a, const Definition& b) {
                    // A tie goes by path: which file is open must not decide it.
                    const auto near_a = file.nearness(a.file);
                    const auto near_b = file.nearness(b.file);
                    return near_a == near_b
                               ? std::tie(a.file.uri, a.line) < std::tie(b.file.uri, b.line)
                               : near_a > near_b;
                });
            result.parts.push_back({result.lines + 1, best->line, best->file.uri});
            result.text += best->text;
            result.lines += int(std::ranges::count(best->text, '\n'));
            todo.insert(todo.end(), best->calls.begin(), best->calls.end());
        }
        return result;
    }

  private:
    struct Definition {
        names::File file; ///< without its graph
        int line{0};
        std::string text;
        std::vector<std::string> calls;
    };
    const std::vector<std::shared_ptr<const DocumentState>>& states_;
    const std::vector<ExtraIndexInfo>& extra_;
    std::unordered_map<std::string, std::vector<std::string_view>> projects_;
    std::unordered_map<std::string, std::shared_ptr<const DocumentState>> open_;
    std::unordered_map<std::string, std::string> texts_;
    std::unordered_map<std::string, std::vector<Definition>> by_name_;
};

/// @p graph, of a text that stands after @p before, as of that text alone.
void take_off(names::Graph& graph, const std::string& own, const MacroDefinitions::Text& before) {
    for (auto& use : graph.uses)
        use.line -= before.lines;
    for (auto& import : graph.imports)
        import.line -= before.lines;
    for (auto& place : graph.pasted) {
        place.line -= before.lines;
        place.call_line -= before.lines;
    }
    for (auto& decl : graph.decls) {
        if (decl.call_line != 0)
            decl.call_line -= before.lines;
        if (graph.files[decl.file] != own)
            continue; // in what a macro of that file says
        if (decl.macro == names::kNone || decl.line > before.lines) {
            decl.line -= before.lines;
            continue;
        }
        const auto part = std::prev(std::ranges::upper_bound(before.parts, decl.line, {},
                                                             &MacroDefinitions::Text::Part::first));
        decl.line += part->line - part->first;
        const auto it = std::ranges::find(graph.files, part->uri);
        decl.file = uint32_t(it - graph.files.begin());
        if (it == graph.files.end())
            graph.files.push_back(part->uri);
    }
}

/// Reads @p each with other branches of its conditionals, and with what else is
/// skipped put where it is read, until every @p name in it is.
using Parse = std::function<std::shared_ptr<const DocumentState>(const std::string& uri,
                                                                 const std::string& text)>;
/// @p define: the macros a graph lacks that the project has.
using Define = std::function<MacroDefinitions::Text(const names::File& file)>;
/// The places of `each.includes` in @p text that its parse did not come to.
std::vector<names::UnreadName> switched_off(const Unread& each, const std::string& text) {
    auto found = names::unread_includes(text, each.includes);
    if (!each.outside)
        names::only_not_taken(text, *each.graph, found);
    return found;
}
/// Finds what is unread in @p each, whose text it returns if it is not open.
std::string look_for_unread(Unread& each, const std::string& name) {
    std::string disk;
    if (!each.open) {
        auto text = read_file_text_optional(path_from_file_uri(each.uri));
        if (!text)
            return {};
        disk = std::move(*text);
    }
    each.left = unread_in(each, each.open ? each.open->text : disk, *each.graph, name);
    std::ranges::move(switched_off(each, each.open ? each.open->text : disk),
                      std::back_inserter(each.left));
    each.failed = false;
    for (auto& at : each.left) {
        at.dotted |= !at.macro.empty(); // the macro can write `pkg::` before it
        at.name = at.macro = {};        // of a text that goes
    }
    return disk;
}

void read_again(Unread& each, const std::string& name, const Parse& parse, const Define& define) {
    std::string disk;
    if (!each.open) {
        auto text = read_file_text_optional(path_from_file_uri(each.uri));
        if (!text)
            return;
        disk = std::move(*text);
    }
    const std::string& text = each.open ? each.open->text : disk;
    each.left = unread_in(each, text, *each.graph, name);
    each.failed = false;
    auto includes = switched_off(each, text);
    if (each.left.empty() && includes.empty())
        return;
    auto wanted = each.left;
    wanted.insert(wanted.end(), includes.begin(), includes.end());
    const auto& uri = each.open ? each.open->uri : each.uri;
    const auto places = names::unread_includes(text, each.includes);
    const std::optional<names::Branches> branches =
        places.empty() ? std::nullopt : std::optional<names::Branches>(text);
    // Takes off `includes` what @p tree, of @p before bytes and `text`, has read, and gives
    // what it would have, had it not more branches than one configuration.
    const auto take_followed = [&](slang::syntax::SyntaxTree& tree, size_t before,
                                   bool every_branch) {
        std::vector<names::KeptOut> kept_out;
        if (!branches)
            return kept_out;
        // By which `include`s of its own the text comes to each file, and to each buffer.
        std::unordered_map<std::string, names::Branches::Places> by;
        std::unordered_map<uint32_t, size_t> led_by;
        std::unordered_set<size_t> came_to;
        for (const auto& include : tree.getIncludeDirectives()) {
            if (!include.syntax)
                continue;
            const auto at = include.syntax->directive.location();
            const auto outer = led_by.find(at.buffer().getId());
            const bool own = outer == led_by.end();
            if (own && at.offset() < before)
                continue;
            const auto offset = own ? at.offset() - before : outer->second;
            const bool followed = include.buffer.id.valid();
            if (followed) {
                led_by.emplace(include.buffer.id.getId(), offset);
                branches->add(offset, by[uri_from_path(normalize_filesystem_path(
                                          tree.sourceManager().getFullPath(include.buffer.id)))]);
            }
            const auto place =
                own ? std::ranges::lower_bound(places, offset, {}, &names::UnreadName::offset)
                    : places.end();
            if (place == places.end() || place->offset != offset)
                continue;
            if (!followed) {
                auto& others = by[place->file];
                if (others.empty())
                    continue; // nobody knows why it was not read
                if (!branches->taken_with(others, offset)) {
                    if (!every_branch)
                        continue; // one that is not here can have it before
                    kept_out.push_back({at, place->file});
                    branches->add(offset, others);
                }
            }
            came_to.insert(offset);
        }
        std::erase_if(includes, [&](const auto& each) { return came_to.contains(each.offset); });
        return kept_out;
    };
    // Of @p what, which is @p before bytes and a way to write `text`.
    const auto read = [&](const std::string& what, const std::vector<names::CallText>& calls,
                          size_t before, bool every_branch) {
        std::shared_ptr<names::Graph> graph;
        if (const auto parsed = parse(uri, what); parsed && parsed->tree) {
            std::vector<names::KeptOut> kept_out;
            if (what.size() == before + text.size()) // else places are not those of `text`
                kept_out = take_followed(*parsed->tree, before, every_branch);
            for (const auto& file : read_names(*parsed, &calls, kept_out))
                if (file.uri == each.uri)
                    graph = std::make_shared<names::Graph>(*file.graph);
        }
        return graph;
    };
    // What the macros that are expanded make a part of other names.
    std::set<std::pair<int, int>> joined;
    const auto join = [&](const names::Graph& graph) {
        for (const auto& at : graph.pasted)
            joined.insert(at.at());
    };
    join(*each.graph);
    auto readings = names::readings(text, *each.graph, wanted);
    if (each.outside)
        readings.insert(readings.begin(), names::Rewritten{text, readings.empty(), {}, {}});
    const auto take = [&](const names::Rewritten& reading) {
        auto graph = read(reading.text, reading.calls, 0, reading.every_branch);
        if (graph && reading.calls.empty() && !graph->unexpanded.empty())
            if (const auto before = define({each.uri, graph, false, each.projects});
                !before.text.empty()) {
                graph =
                    read(before.text + reading.text, {}, before.text.size(), reading.every_branch);
                if (graph)
                    take_off(*graph, each.uri, before);
            }
        if (graph) {
            const auto move_back = [&](int line, int& col) {
                int shift = 0;
                for (const auto& put : std::ranges::equal_range(reading.inserted, line, {},
                                                                &names::Rewritten::Inserted::line))
                    if (put.col < col)
                        shift += put.size;
                col -= shift;
            };
            for (auto& use : graph->uses)
                move_back(use.line, use.col);
            for (auto& at : graph->pasted) {
                move_back(at.line, at.col);
                move_back(at.call_line, at.call_col);
            }
            // Another argument of the call is why it is read as one of a task.
            if (reading.calls.empty())
                join(*graph);
            else
                std::erase_if(graph->uses, [&](const names::Use& use) {
                    return joined.contains({use.line, use.col});
                });
            for (auto& decl : graph->decls) {
                move_back(decl.line, decl.col);
                move_back(decl.call_line, decl.call_col);
            }
            std::erase_if(each.left,
                          [&, still = unread_in(each, text, *graph, name)](const auto& at) {
                              return !std::ranges::binary_search(still, at.offset, {},
                                                                 &names::UnreadName::offset);
                          });
            each.again.push_back({each.uri, std::move(graph), true, each.projects});
        }
    };
    for (const auto& reading : readings) {
        take(reading);
        if (each.left.empty() && includes.empty())
            break;
    }
    std::ranges::move(includes, std::back_inserter(each.left));
    for (auto& at : each.left) {
        at.dotted |= !at.macro.empty(); // the macro can write `pkg::` before it
        at.name = at.macro = {};        // of a text that goes
    }
}

} // namespace

bool Analyzer::expand_macros(std::vector<names::File>& files,
                             const std::vector<std::shared_ptr<const DocumentState>>& states,
                             const std::vector<ExtraIndexInfo>& extra, Expand expand, bool current,
                             ExpandedByUri& known) const {
    std::unordered_map<std::string, std::shared_ptr<const DocumentState>> open;
    for (const auto& state : states)
        open.emplace(uri_from_path(state->normalized_path), state);
    const auto known_of = [&](const names::File& file) -> const ExpandedNames* {
        const auto it = known.find(file.uri);
        return it != known.end() && it->second->of.lock() == file.graph ? it->second.get()
                                                                        : nullptr;
    };
    bool left = false;
    std::vector<names::File*> lacking;
    for (auto& file : files) {
        if (file.graph->unexpanded.empty())
            continue;
        const auto* before = expand == Expand::Known ? known_of(file) : nullptr;
        if (before) {
            if (before->graph)
                file.graph = before->graph;
            file.gave_up_with = before->gave_up_with;
            left |= !current;
        } else if (expand == Expand::Known && !open.contains(file.uri)) {
            left = true;
        } else {
            lacking.push_back(&file);
        }
    }
    if (lacking.empty())
        return left;

    MacroDefinitions definitions(files, states, extra);
    definitions.find(lacking);
    std::vector<std::shared_ptr<const ExpandedNames>> now(lacking.size());
    in_parallel(lacking.size(), [&](size_t i) {
        if (indexer_.stopping())
            return;
        auto& file = *lacking[i];
        const auto before = definitions.of(file);
        auto key = before.key();
        if (const auto* same = known_of(file); same && same->definitions == key) {
            now[i] = known.at(file.uri);
            if (same->graph)
                file.graph = same->graph;
            file.gave_up_with = same->gave_up_with;
            return;
        }
        ExpandedNames read{file.graph, std::move(key), nullptr};
        if (!before.text.empty()) {
            const auto state = open.find(file.uri);
            const auto text = state != open.end()
                                  ? std::optional(state->second->text)
                                  : read_file_text_optional(path_from_file_uri(file.uri));
            std::vector<names::File> graphs;
            // That it cannot be read with these definitions is a result as well,
            // kept below like any other: it is not tried again until they change.
            try {
                const auto parsed =
                    text ? make_state(state != open.end() ? state->second->uri : file.uri,
                                      before.text + *text)
                         : nullptr;
                if (parsed && parsed->tree)
                    graphs = read_names(*parsed);
            } catch (const std::bad_alloc&) {
                throw; // says nothing about the file
            } catch (const std::exception& e) {
                // The parser's own, for a text nested too deeply, has no message.
                std::cerr << "[lazyverilog] " << file.uri << " cannot be read with its macros"
                          << (*e.what() ? ": " : "") << e.what() << "\n";
                file.gave_up_with = read.gave_up_with =
                    std::make_shared<const std::string>(before.text);
            }
            for (const auto& each : graphs)
                if (each.uri == file.uri) {
                    auto graph = std::make_shared<names::Graph>(*each.graph);
                    take_off(*graph, file.uri, before);
                    read.graph = std::move(graph);
                    file.graph = read.graph;
                    break;
                }
        }
        now[i] = std::make_shared<const ExpandedNames>(std::move(read));
    });
    if (expand == Expand::All)
        known.clear();
    for (size_t i = 0; i < lacking.size(); ++i)
        if (now[i])
            known.insert_or_assign(lacking[i]->uri, std::move(now[i]));
    return left;
}

Analyzer::ProjectNames::ProjectNames(
    std::vector<names::File> files, const std::vector<std::shared_ptr<const DocumentState>>& states,
    const std::shared_ptr<const std::vector<ExtraIndexInfo>>& extra,
    std::shared_ptr<const ProjectParseInputs> inputs)
    : open(states.begin(), states.end()), extra(extra),
      place(std::make_shared<const std::unordered_map<std::string, size_t>>(places_of(*extra))),
      inputs(std::move(inputs)), project(std::move(files)) {
    for (const auto& state : states)
        written.push_back(document_names(*state));
}

bool Analyzer::ProjectNames::is_of(
    const std::vector<std::shared_ptr<const DocumentState>>& states,
    const std::shared_ptr<const std::vector<ExtraIndexInfo>>& snapshot,
    const std::shared_ptr<const ProjectParseInputs>& now) const {
    return extra.lock() == snapshot && inputs == now &&
           std::ranges::equal(open, states,
                              [](const auto& was, const auto& is) { return was.lock() == is; });
}

bool Analyzer::MacroSources::operator==(const MacroSources& other) const {
    return open == other.open && inputs == other.inputs &&
           std::ranges::equal(closed, other.closed, [](const auto& a, const auto& b) {
               const auto index = a.lock();
               return index && index == b.lock();
           });
}

Analyzer::MacroSources
Analyzer::macro_sources(const std::vector<std::shared_ptr<const DocumentState>>& states,
                        const std::vector<ExtraIndexInfo>& extra,
                        const std::shared_ptr<const ProjectParseInputs>& inputs) {
    MacroSources sources;
    sources.inputs = inputs;
    std::unordered_set<std::string_view> open;
    for (const auto& state : states) {
        open.insert(state->uri);
        const auto& index = get_dynamic_index(*state);
        if (index.macros.empty())
            continue;
        size_t hash = 0;
        const auto add = [&](std::string_view text) {
            hash = hash * 1099511628211u + std::hash<std::string_view>{}(text);
        };
        // Of this buffer the lines that define, as they are what is expanded.
        const std::string_view text = state->text;
        size_t start = 0;
        int line = 1;
        for (const auto& macro : index.macros) {
            const auto uri = index.source_uri(macro.file_id);
            add(macro.name);
            add(uri);
            add(macro.body);
            for (const auto& param : macro.params)
                add(param);
            hash += size_t(macro.line) * 2 + macro.is_function_like;
            if (!uri.empty() && uri != state->uri)
                continue;
            if (macro.line < line) {
                start = 0;
                line = 1;
            }
            for (; line < macro.line; ++line) {
                const auto end = text.find('\n', start);
                if (end == std::string_view::npos)
                    break;
                start = end + 1;
            }
            add(names::define_on(text.substr(start), macro.line - line + 1));
        }
        sources.open.emplace_back(state->uri, hash);
    }
    for (const auto& each : extra)
        if (each.index && !each.index->macros.empty() && !open.contains(each.uri))
            sources.closed.push_back(each.index);
    return sources;
}

std::shared_ptr<Analyzer::ProjectNames>
Analyzer::project_names(std::vector<std::shared_ptr<const DocumentState>>& states,
                        const std::shared_ptr<const std::vector<ExtraIndexInfo>>& extra,
                        const std::shared_ptr<const ProjectParseInputs>& inputs,
                        Expand expand) const {
    std::ranges::sort(states, {}, [](const auto& each) { return each->uri; });
    std::unique_lock<std::mutex> expanding(expanding_mutex_, std::defer_lock);
    if (expand == Expand::All)
        expanding.lock();
    ExpandedByUri expanded;
    auto sources = macro_sources(states, *extra, inputs);
    bool current = false;
    {
        std::lock_guard<std::mutex> lock(project_names_mutex_);
        if (project_names_ && project_names_->is_of(states, extra, inputs) &&
            (expand == Expand::Known || !project_names_->lacks_macros))
            return project_names_;
        expanded = expanded_names_;
        current = expanded_from_ == sources;
    }
    auto files = project_files(states, *extra, places_of(*extra));
    for (auto& file : files)
        std::ranges::copy(inputs->projects_listing(file.uri), std::back_inserter(file.projects));
    names::hand_down_projects(files);
    const bool left = expand_macros(files, states, *extra, expand, current, expanded);
    auto names = std::make_shared<ProjectNames>(std::move(files), states, extra, inputs);
    names->lacks_macros = left;
    {
        std::lock_guard<std::mutex> lock(project_names_mutex_);
        project_names_ = names;
        if (expand == Expand::All) {
            expanded_names_ = std::move(expanded);
            expanded_from_ = std::move(sources);
        } else { // the rest may be newer by now
            for (const auto& state : states)
                if (const auto it = expanded.find(uri_from_path(state->normalized_path));
                    it != expanded.end())
                    expanded_names_.insert_or_assign(it->first, it->second);
            if (!(expanded_from_ == sources))
                expanded_from_ = {}; // some of it is read with these now
        }
    }
    if (left) {
        std::lock_guard<std::mutex> lock(map_mutex_);
        indexer_.request_expansion();
    }
    return names;
}

void Analyzer::refresh_project_names() const {
    std::lock_guard<std::mutex> refreshing(refreshing_names_mutex_);
    {
        std::lock_guard<std::mutex> lock(project_names_mutex_);
        if (!project_names_) // nobody asks
            return;
    }
    std::vector<std::shared_ptr<const DocumentState>> states;
    std::shared_ptr<const ProjectParseInputs> inputs;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        states = parsed_buffers_locked();
        inputs = parse_inputs_;
    }
    project_names(states, extra_index_snapshot_ptr(), inputs, Expand::Known);
}

std::vector<std::shared_ptr<const DocumentState>> Analyzer::parsed_buffers_locked() const {
    std::vector<std::shared_ptr<const DocumentState>> states;
    for (const auto& [uri, state] : docs_)
        if (state && state->tree)
            states.push_back(state);
    return states;
}

struct Analyzer::RenameTarget {
    /// What `found` points into.
    std::shared_ptr<ProjectNames> names;
    names::Resolver::References found;
    /// What macros make of the name, and where in that it stands.
    struct Made {
        std::string name;
        std::vector<uint32_t> offsets;
        names::Resolver::References found;
    };
    std::vector<Made> made;
    std::set<std::string> projects; ///< it is of, see ProjectFilter; empty: of any
    std::map<std::string, std::set<std::string>> outside{}; ///< see AllNotFollowed
};

std::vector<Location> Analyzer::find_macro_references(const std::string& uri,
                                                      const std::string& name,
                                                      bool include_declaration,
                                                      bool this_file_only,
                                                      std::string* rename_refusal) const {
    std::vector<Location> result;
    bool defined = false;
    std::unordered_set<std::string> open;
    const auto add = [&](const SyntaxIndex& index, const std::string& file, const auto& wanted) {
        for (const auto& ref : index.macro_references) {
            if (ref.name != name)
                continue;
            auto at = index.source_uri(ref.file_id);
            if (at.empty())
                at = file;
            defined |= ref.defines;
            if (wanted(at) && (include_declaration || !ref.defines))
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
    if (!this_file_only) {
        const auto extras = extra_index_snapshot_ptr(); // held: an edit drops the cached one
        for (const auto& extra : *extras)
            if (!open.contains(extra.uri))
                add(extra.index_ref(), extra.uri,
                    [&](const std::string& at) { return !open.contains(at); });
    }
    if (rename_refusal && !defined)
        *rename_refusal = "nothing in the project defines the macro `" + name + "`; not renaming it";
    sort_places(result);
    return result;
}

std::vector<Location> Analyzer::find_references(const std::string& uri, int line, int col,
                                                bool include_declaration, bool this_file_only,
                                                std::string* rename_refusal,
                                                std::shared_ptr<RenameTarget>* renamed) const {
    const auto state = get_state(uri);
    const auto target = state ? name_in_state(*state, uri, line, col) : std::nullopt;
    if (!target)
        return {};
    const auto& name = target->name;
    for (const auto& ref : get_dynamic_index(*state).macro_references)
        if (ref.name == name && ref.line == target->line + 1 && ref.col == target->col)
            return find_macro_references(uri, name, include_declaration, this_file_only,
                                         rename_refusal);

    // A buffer being parsed again has no tree yet.  Without the name in it, it
    // still can tell what the others mean: what it `include`s, imports, inherits.
    if (rename_refusal) {
        std::vector<std::shared_ptr<const DocumentState>> pending;
        {
            std::lock_guard<std::mutex> lock(map_mutex_);
            for (const auto& [open_uri, open] : docs_)
                if (open && !open->tree)
                    pending.push_back(open);
        }
        for (const auto& open : pending) {
            get_parsed_state(open->uri, read_wait_limit_.load());
            const auto now = get_state(open->uri);
            if (!now || now->tree ||
                (parse_failed(open->uri) && now->text.find(name) == std::string::npos))
                continue;
            *rename_refusal = path_from_file_uri(open->uri) +
                              " is still being read; not renaming `" + name +
                              "`, try again in a moment";
            return {};
        }
    }

    std::shared_ptr<const ProjectParseInputs> inputs;
    std::vector<std::shared_ptr<const DocumentState>> states{state};
    const auto extra = extra_index_snapshot_ptr();
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [open_uri, each] : docs_)
            if (each && each->tree && open_uri != uri)
                states.push_back(each);
        inputs = parse_inputs_;
    }
    std::unordered_map<std::string, std::shared_ptr<const DocumentState>> open;
    for (const auto& each : states)
        open.emplace(uri_from_path(each->normalized_path), each);

    auto names_of_all = project_names(states, extra, inputs, Expand::All);
    const auto places = names_of_all->place;
    const auto lists_unread = [&](const std::string& file, const std::string& wanted) {
        const auto it = places->find(file);
        // Of a file that only the parse of an open one has read, nobody has listed it.
        return it == places->end() || !(*extra)[it->second].index ||
               std::ranges::binary_search((*extra)[it->second].index->unlisted_names, wanted);
    };

    const auto writes_unread = [&](const names::File& file, const std::string& wanted) {
        if (const auto it = open.find(file.uri); it != open.end())
            return it->second->text.find(wanted) != std::string::npos &&
                   !names::unread_names(it->second->text, *file.graph, wanted).empty();
        return lists_unread(file.uri, wanted);
    };

    // What the parse of a file did not look at is read again, another way.
    std::vector<Unread> unread, too_many;
    AllNotFollowed lead_to_it;
    const auto names_at_first = names_of_all; // which `writers` is of
    std::optional<UseWriters> writers;
    std::shared_ptr<const names::Words> connected; // see with_port()
    const auto own_uri = uri_from_path(state->normalized_path);
    {
        if (rename_refusal && !this_file_only)
            writers.emplace(name, names_of_all->project, states, *extra);
        std::unordered_map<const names::File*, names::Includes> includes;
        std::unordered_map<const names::File*, names::Writers> called;
        const auto add = [&](const names::File& file) {
            Unread each{file.uri, {}, {}, true, nullptr, file.graph, file.projects};
            each.renaming = rename_refusal != nullptr;
            each.with_port = connected;
            const auto lists = [&](const auto& has) {
                return has(name) || (each.renaming && has(names::kWildcard));
            };
            if (const auto it = includes.find(&file); it != includes.end())
                each.includes = std::move(it->second);
            if (const auto it = called.find(&file); it != called.end())
                each.writers = std::move(it->second);
            if (const auto it = open.find(file.uri); it != open.end()) {
                each.open = it->second;
                if (each.writers.empty() && each.includes.empty() &&
                    !lists([&](const auto& wanted) {
                        return it->second->text.find(wanted) != std::string::npos;
                    }))
                    return;
            } else if (each.writers.empty() && each.includes.empty() &&
                       !lists([&](const auto& wanted) { return lists_unread(file.uri, wanted); })) {
                return;
            }
            unread.push_back(std::move(each));
        };
        const auto& project = names_of_all->project;
        if (this_file_only) {
            if (const auto own = project.shards_of(own_uri); !own.empty())
                add(project.file(own.front()));
        } else {
            IncludeSearch search(inputs);
            lead_to_it = not_followed(
                project, name, search,
                [&, of_open = std::vector<std::string>{}](
                    const names::File& file) mutable -> const std::vector<std::string>& {
                    static const std::vector<std::string> none;
                    if (const auto it = open.find(file.uri); it != open.end())
                        return of_open = names::includes_in(it->second->text);
                    const auto it = places->find(file.uri);
                    const auto* index =
                        it == places->end() ? nullptr : (*extra)[it->second].index.get();
                    return index ? index->includes_named : none;
                },
                [&](const names::File& file) {
                    return writes_unread(file, name) ||
                           (rename_refusal && writes_unread(file, names::kWildcard));
                },
                rename_refusal != nullptr,
                [&](const std::string& file) {
                    if (const auto it = open.find(file); it != open.end())
                        return it->second->text;
                    return read_file_text_optional(path_from_file_uri(file)).value_or("");
                });
            static const auto nothing =
                std::make_shared<const names::Graph>(names::Graph{.scopes = {{}}});
            for (auto& each : lead_to_it.files)
                if (each.file != NotFollowed::npos)
                    includes.emplace(&project.files()[each.file], std::move(each.includes));
                else
                    unread.push_back({.uri = each.uri,
                                      .graph = nothing,
                                      .projects = each.projects,
                                      .includes = std::move(each.includes),
                                      .outside = true});
            for (const auto& file : project.files())
                if (writers)
                    if (auto calls = writers->called_in(file); !calls.empty())
                        called.emplace(&file, std::move(calls));
            const auto unread_of = [&](const names::File& file) {
                std::vector<std::string> found;
                if (const auto it = open.find(file.uri); it != open.end())
                    for (const auto& at : names::unread_names(it->second->text, *file.graph))
                        found.emplace_back(at.name);
                else if (const auto closed = places->find(file.uri);
                         closed != places->end() && (*extra)[closed->second].index)
                    found = (*extra)[closed->second].index->unlisted_names;
                return found;
            };
            if (rename_refusal &&
                std::ranges::none_of(lead_to_it.files, [](const NotFollowed& each) {
                    return each.file == NotFollowed::npos && each.writes;
                }))
                connected = with_port(
                    project, name,
                    [&](const names::File& file) {
                        return includes.contains(&file) || called.contains(&file) ||
                               writes_unread(file, name);
                    },
                    unread_of);
            std::ranges::for_each(project.files(), add);
        }
        // A call can give what is a default else: only the text tells.
        in_parallel(unread.size(), [&](size_t i) {
            if (unread[i].renaming)
                look_for_unread(unread[i], name);
        });
        std::erase_if(unread,
                      [](const Unread& each) { return !each.failed && each.left.empty(); });
        // What a macro writes without a dot is of few files: those go last.
        std::ranges::stable_partition(unread, [](const Unread& each) {
            return each.failed ||
                   std::ranges::any_of(each.left, [](const auto& at) {
                       return at.writer.empty() || at.dotted;
                   });
        });
        if (unread.size() > kMaxFilesReadAgain) {
            too_many.assign(std::move_iterator(unread.begin() + kMaxFilesReadAgain),
                            std::move_iterator(unread.end()));
            unread.resize(kMaxFilesReadAgain);
        }
    }
    std::mutex defining;
    std::optional<MacroDefinitions> definitions;
    in_parallel(unread.size(), [&](size_t i) {
        read_again(
            unread[i], name,
            [&](const std::string& of, const std::string& text) { return make_state(of, text); },
            [&](names::File file) {
                const std::lock_guard<std::mutex> one_at_a_time(defining);
                if (!definitions)
                    definitions.emplace(names_of_all->project.files(), states, *extra);
                definitions->find({&file});
                return definitions->of(file);
            });
    });
    if (std::ranges::any_of(unread, [](const Unread& each) { return !each.again.empty(); })) {
        auto files = names_of_all->project.files();
        for (auto& each : unread)
            std::ranges::move(each.again, std::back_inserter(files));
        names_of_all = std::make_shared<ProjectNames>(std::move(files), *names_of_all);
    }
    const std::lock_guard<std::mutex> one_at_a_time(names_of_all->mutex);
    const auto& project = names_of_all->project;
    auto& resolver = names_of_all->resolver;
    const auto opened_as = [&](std::string_view file) {
        const auto it = open.find(std::string(file));
        return it == open.end() ? std::string(file) : it->second->uri;
    };
    const auto place = [&](std::string_view file, int at) {
        return path_from_file_uri(opened_as(file)) + ":" + std::to_string(at);
    };
    const auto cannot_tell = [&](const std::string& called, std::string_view file, int at,
                                 const std::string& why) {
        if (rename_refusal && rename_refusal->empty())
            *rename_refusal = "cannot tell whose `" + called + "` is used at " + place(file, at) +
                              " (" + why +
                              "); not renaming it, because that use may have to change too";
    };

    const std::string undeclared = "no file declares what stands before it";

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
                if (at_cursor(*decl) && graph.files[decl->file] == own_uri) {
                    meant.push_back({shard, uint32_t(decl - graph.decls.data())});
                    written = true;
                }
        }
        if (written)
            break;
        // Of `.clk,` the signal here, which is what the cursor's own file declares.
        for (const auto form :
             {names::Form::Plain, names::Form::ImplicitPortValue, names::Form::ImplicitPortName}) {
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
                        cannot_tell(name, own_uri, use->line,
                                    answer.undeclared ? undeclared : answer.why);
                    meant.insert(meant.end(), answer.decls.begin(), answer.decls.end());
                }
            }
            if (!meant.empty())
                break;
        }
    }
    if (meant.empty())
        return {};

    ProjectFilter filter(inputs, project);
    for (const auto& [file, of] : lead_to_it.outside)
        filter.add(file, of);
    const auto path_of = [&](names::DeclRef decl) {
        return path_from_file_uri(std::string(project.uri(decl)));
    };
    add_twins(meant, name, project, filter);
    const auto found = resolver.references(meant, this_file_only ? own_uri : std::string_view{});
    if (renamed)
        *renamed = std::make_shared<RenameTarget>(RenameTarget{names_of_all, found, {}, {}, lead_to_it.outside});

    auto projects = filter.projects_of(own_uri);
    for (const auto& decl : meant) {
        const auto& theirs = filter.projects_of(project.uri(decl));
        if (projects.empty() || theirs.empty()) // of no project: nothing is ruled out
            projects.clear();
        else
            projects.insert(theirs.begin(), theirs.end());
        if (projects.empty())
            break;
    }
    if (renamed)
        (*renamed)->projects = projects;
    std::vector<Location> result;
    const auto refuse = [&](const std::string& why) {
        if (rename_refusal && rename_refusal->empty())
            *rename_refusal = why + "; not renaming it";
    };
    // An override chain goes on in a library, or in another project.
    std::set<names::ScopeRef> classes;
    for (const auto& ref : found.family)
        classes.insert(project.whole({ref.shard, project.decl(ref).scope}));
    const auto asking = filter.home(state->normalized_path);
    for (const auto& ref : found.family) {
        const auto& decl = project.decl(ref);
        const auto scope = project.whole({ref.shard, decl.scope});
        const auto owner = project.graph(scope.shard).text(project.scope(scope).name);
        if (project.scope(scope).kind == names::ScopeKind::Class && !asking.empty() &&
            classes.size() > 1 &&
            (decl.kind == names::DeclKind::Subroutine || decl.kind == names::DeclKind::Prototype) &&
            filter.home(path_of(ref)) != asking)
            refuse("`" + name + "` is one link of an override chain that includes `" +
                   std::string(owner) + "::" + name + "`, declared outside this project at " +
                   place(project.uri(ref), decl.line));
    }
    // `M(a)` of `define M(E) int E, get_``E: get_a changes with a.  Of each name
    // that is made, by call, where in it the argument stands.
    using Call = std::pair<std::string, std::pair<int, int>>;
    std::map<std::string, std::map<Call, std::set<uint32_t>>> made;
    std::string made_at;
    for (const auto& each : found.places) {
        const auto& file = project.file(each.shard);
        const std::string at(each.use ? file.uri : file.graph->files[each.decl->file]);
        const int at_line = each.use ? each.use->line : each.decl->line;
        const int at_col = each.use ? each.use->col : each.decl->col;
        const auto macro = each.use ? each.use->macro : each.decl->macro;
        if (!filter.admits(at, projects)) {
            refuse("`" + name + "` is also " + (each.use ? "used" : "declared") +
                   " in another project, at " + place(at, at_line));
            continue;
        }
        const bool implied = each.decl && macro == each.decl->name;
        if (implied) // `item` of `q.find with (item)`, a covergroup's `sample`
            refuse("the language gives `" + name + "` its name");
        if (implied && each.decl->kind != names::DeclKind::EnumMember &&
            file.graph->scopes[each.decl->scope].kind != names::ScopeKind::Covergroup)
            continue; // not written there
        if (macro != names::kNone)
            refuse("the macro `" + std::string(file.graph->text(macro)) + "`, used at " +
                   place(at, at_line) + ", writes `" + name +
                   "` itself, which a rename cannot change");
        if (macro == names::kNone && at == file.uri)
            for (const auto& each_made : std::ranges::equal_range(
                     file.graph->pasted, std::pair{at_line, at_col}, {}, &names::Pasted::at)) {
                made[std::string(file.graph->text(each_made.name))][{at, each_made.call()}].insert(
                    each_made.offset);
                if (made_at.empty())
                    made_at = place(at, at_line);
            }
        if (each.decl && !include_declaration)
            continue;
        result.push_back({opened_as(at), at_line - 1, at_col, at_line - 1,
                          at_col + lsp_column_width(name),
                          each.use ? ref_form(each.use->form) : RefForm::Plain});
    }
    /// Refuses for what can be one of @p of, of the name @p called, and is not known.
    const auto rule_out = [&](const names::Resolver::References& of, const std::string& called) {
        Seen seen(project, of.family);
        std::set<std::string> owners; // the classes and design units it is of
        for (const auto& ref : of.family) {
            const auto scope = project.whole({ref.shard, project.decl(ref).scope});
            if (const auto owner = project.graph(scope.shard).text(project.scope(scope).name);
                !owner.empty())
                owners.emplace(owner);
        }
        // `x.name` where nothing declares `x`: a macro that was not expanded can
        // have, and one that is given the class has declared one of it.
        for (const auto& each : of.undeclared) {
            const auto& file = project.file(each.shard);
            const auto names_owner = [&](const std::string& owner) {
                return writes_unread(file, owner);
            };
            if (filter.admits(file.uri, projects) && std::ranges::any_of(owners, names_owner))
                cannot_tell(called, file.uri, each.use->line, undeclared);
        }
        for (const auto& each : of.doubts) {
            const auto& file = project.file(each.shard);
            if (!filter.admits(file.uri, projects))
                continue;
            if (each.use && !seen.from(file.uri, *each.use))
                continue;
            if (each.stated)
                refuse(each.why);
            else if (each.use->role == names::Role::Wildcard)
                refuse("`.*` at " + place(file.uri, each.use->line) + " connects `" + called +
                       "` by its name");
            else
                cannot_tell(called, file.uri, each.use->line, each.why);
            break;
        }
        return seen;
    };
    if (rename_refusal && rename_refusal->empty()) {
        auto seen = rule_out(found, name);
        const auto unwritten = [](const Unread& each) {
            return std::ranges::any_of(
                each.left, [](const auto& at) { return at.wildcard || !at.writer.empty(); });
        };
        if (writers &&
            (std::ranges::any_of(unread, unwritten) || std::ranges::any_of(too_many, unwritten)))
            seen.included = writers->included_by(seen.own_files);
        for (const auto& each : unread) {
            if (!filter.admits(each.uri, projects))
                continue;
            if (each.failed && seen.from(each.uri, true))
                refuse("`" + name + "` is also written in " + path_from_file_uri(each.uri) +
                       ", which cannot be read");
            const auto left = std::ranges::find_if(
                each.left, [&](const auto& at) { return seen.from(each.uri, at); });
            if (left != each.left.end()) {
                if (!left->writer.empty())
                    refuse("the macro `" + left->writer + "`, used at " +
                           place(each.uri, left->line) + ", can write `" +
                           (left->wildcard
                                ? names::kWildcard + "`, which connects `" + name + "` by its name"
                                : name + "` itself, which a rename cannot change"));
                cannot_tell(name, each.uri, left->line,
                            left->includes ? "what it `include`s there cannot be read with it"
                                           : "this part of the file cannot be read");
                break;
            }
        }
        for (const auto& file : project.files())
            if (filter.admits(file.uri, projects) && can_write(file, seen, name, project, resolver))
                refuse("`" + name + "` can be used in " + path_from_file_uri(opened_as(file.uri)) +
                       ", which cannot be read with its macros");
        // The text of a file that changes is that of whoever `include`s it.
        std::set<std::string> changed;
        if (!too_many.empty())
            for (const auto& each : result)
                changed.insert(uri_from_path(path_from_file_uri(each.uri)));
        if (std::ranges::any_of(too_many, [&](const Unread& each) {
                return filter.admits(each.uri, projects) &&
                       ((seen.reach != names::Project::Reach::Never &&
                         (each.failed || std::ranges::any_of(each.left, [&](const auto& at) {
                              return seen.from(each.uri, at);
                          }))) ||
                        std::ranges::any_of(each.left, [&](const auto& at) {
                            return at.includes && lead_to_it.leads_to(
                                                      at.file, [&](const auto& uri) {
                                                          return changed.contains(uri);
                                                      });
                        }));
            }))
            refuse("too many files write the name `" + name + "` where it is not read");
    }
    for (const auto& [whole, calls] : made) {
        if (!rename_refusal || !rename_refusal->empty())
            break;
        const auto what = "a macro makes " +
                          (whole.empty() ? "a part of something else" : "`" + whole + "`") +
                          " of the `" + name + "` at " + made_at;
        if (whole.empty()) {
            refuse(what);
            break;
        }
        const auto& offsets = calls.begin()->second;
        if (std::ranges::any_of(offsets, [&](auto at) {
                return !whole.substr(std::min<size_t>(at, whole.size())).starts_with(name);
            })) {
            refuse(what); // written `\\like this `
            break;
        }
        if (std::ranges::any_of(calls, [&](const auto& each) { return each.second != offsets; })) {
            refuse(what + ", and in another way elsewhere");
            break;
        }
        const auto of = resolver.made(whole, [&](std::string_view file, std::pair<int, int> call) {
            return calls.contains({std::string(file), call});
        });
        if (of.left)
            refuse(what + ", which is " + (of.left->use ? "used" : "declared") + " at " +
                   (of.left->use ? place(project.file(of.left->shard).uri, of.left->use->line)
                                 : place(project.graph(of.left->shard).files[of.left->decl->file],
                                         of.left->decl->line)));
        const auto seen = rule_out(of.found, whole);
        for (const auto& file : project.files())
            if (!file.again && seen.from(file.uri, true) && filter.admits(file.uri, projects) &&
                writes_unread(file, whole)) {
                refuse(what + ", which " + path_from_file_uri(opened_as(file.uri)) +
                       " also writes where it is not read");
                break;
            }
        if (renamed)
            (*renamed)->made.push_back({whole, {offsets.begin(), offsets.end()}, of.found});
    }
    sort_places(result);
    return result;
}

bool Analyzer::read_again_what_changed() {
    std::unordered_set<std::string> open;
    {
        const std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [uri, state] : docs_)
            if (state)
                open.insert(uri_from_path(state->normalized_path));
    }
    struct Closed {
        std::string uri;
        const SyntaxIndex* index;
        std::optional<FileStamp> known{}, now{};
        bool looked{false}, same{false};
    };
    const auto extra = extra_index_snapshot_ptr();
    std::vector<Closed> files;
    {
        const std::lock_guard<std::mutex> lock(on_disk_mutex_);
        for (const auto& each : *extra)
            if (each.index && each.index->lists_unlisted_names && !open.contains(each.uri)) {
                files.push_back({each.uri, each.index.get()});
                if (const auto it = on_disk_.find(each.uri); it != on_disk_.end()) {
                    files.back().known = it->second;
                    files.back().looked = true;
                }
            }
        // No shard is left of one that was gone, and it can be back.
        std::unordered_set<std::string_view> found;
        for (const auto& each : *extra)
            found.insert(each.uri);
        for (const auto& [uri, stamp] : on_disk_)
            if (!open.contains(uri) && !found.contains(uri))
                files.push_back({uri, nullptr, stamp, std::nullopt, true, false});
    }
    in_parallel(files.size(), [&](size_t i) {
        auto& file = files[i];
        const auto path = path_from_file_uri(file.uri);
        // The time before the text: what is written in between has another one.
        file.now = file_stamp(path);
        file.same = file.looked && file.now == file.known;
        if (file.same || !file.now)
            return;
        const auto digest = IndexCache::digest_file(path);
        file.same = digest && file.index && file.index->text_digest == std::pair{digest->lo, digest->hi};
    });
    std::vector<std::string> changed, deleted;
    {
        const std::lock_guard<std::mutex> lock(on_disk_mutex_);
        for (auto& file : files) {
            if (!file.same)
                (file.now ? changed : deleted).push_back(file.uri);
            // One that cannot be read as it is now is not asked for again.
            on_disk_[file.uri] = file.now;
        }
    }
    if (changed.empty() && deleted.empty())
        return false;
    std::cerr << "[lazyverilog] " << changed.size() + deleted.size()
              << " files changed on the disk unreported\n";
    refresh_changed_extra_files(changed, deleted);
    return true;
}

std::vector<Location> Analyzer::rename_locations(const std::string& uri, int line, int col,
                                                 const std::string& new_name, std::string& refusal,
                                                 const NotIndexed* not_indexed) const {
    // An answer from before a file was parsed again, by the indexing of what
    // `include`s it, is asked for again.
    for (int attempt = 0; attempt < 5; ++attempt) {
        bool changed = false;
        auto locations = rename_locations_now(uri, line, col, new_name, refusal, not_indexed, changed);
        if (!changed)
            return locations;
        refusal.clear();
        if (!wait_until_read())
            break;
    }
    refusal = kStillReading;
    return {};
}

std::vector<Location> Analyzer::rename_locations_now(const std::string& uri, int line, int col,
                                                     const std::string& new_name,
                                                     std::string& refusal,
                                                     const NotIndexed* not_indexed,
                                                     bool& changed) const {
    const auto open_now = [&] {
        std::map<std::string, std::shared_ptr<const DocumentState>> open;
        std::lock_guard<std::mutex> lock(map_mutex_);
        for (const auto& [open_uri, open_state] : docs_)
            open.emplace(open_uri, open_state);
        return open;
    };
    // The file asked from is of the same moment as what is compared with at the
    // end: read apart, a parse that began in between looked like no change.
    const auto extra = extra_index_snapshot_ptr();
    const auto open = open_now();
    const auto asked = open.find(uri);
    const auto state = asked != open.end() ? asked->second : nullptr;
    changed = parse_pending(uri, state.get());
    const auto name = state ? name_in_state(*state, uri, line, col) : std::nullopt;
    if (!name)
        return {};
    const auto same_open = [&](const auto& states) {
        return states.size() == open.size() &&
               std::all_of(states.begin(), states.end(), [&](const auto& entry) {
                   const auto it = open.find(entry.first);
                   return it != open.end() && it->second && it->second == entry.second.lock();
               });
    };
    // Of an answer, kept or new: what depends on more than the project.
    const auto rule_out = [&](const std::vector<Location>& locations, const RenameTarget* target) {
        if (refusal.empty())
            refusal = clash(target, name->name, new_name);
        if (!refusal.empty() || locations.empty())
            return;
        std::vector<std::shared_ptr<const DocumentState>> states;
        for (const auto& [open_uri, open_state] : open)
            if (open_state && open_state->tree)
                states.push_back(open_state);
        if (!target && new_name != name->name)
            refusal = macro_clash(name->name, new_name, states, *extra);
        if (refusal.empty() && not_indexed)
            refusal = left_behind(name->name, *state, target, states, *extra, *not_indexed);
    };
    std::vector<Location> locations;
    std::shared_ptr<RenameTarget> target;
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(last_rename_mutex_);
        known = last_rename_.uri == uri && last_rename_.line == name->line &&
                last_rename_.col == name->col && last_rename_.extra.lock() == extra &&
                std::chrono::steady_clock::now() - last_rename_.at < std::chrono::seconds(30) &&
                same_open(last_rename_.open);
        if (known) {
            refusal = last_rename_.refusal;
            locations = last_rename_.locations;
            target = last_rename_.target;
        }
    }
    if (known) {
        rule_out(locations, target.get());
        return locations;
    }
    locations = find_references(uri, line, col, true, false, &refusal, &target);
    if (open_now() != open || extra_index_snapshot_ptr() != extra) {
        changed = true;
        return {};
    }
    LastRename last{.uri = uri,
                    .line = name->line,
                    .col = name->col,
                    .open = {},
                    .extra = extra,
                    .at = std::chrono::steady_clock::now(),
                    .locations = locations,
                    .refusal = refusal,
                    .target = target};
    for (const auto& [open_uri, open_state] : open)
        last.open.emplace(open_uri, open_state);
    // "Still being read" is no answer to keep.
    if (std::ranges::all_of(open,
                            [](const auto& each) { return each.second && each.second->tree; })) {
        std::lock_guard<std::mutex> lock(last_rename_mutex_);
        last_rename_ = std::move(last);
    }
    rule_out(locations, target.get());
    return locations;
}

/// The files a rename has to know of that no index holds.
class Analyzer::LeftOut {
  public:
    struct Define {
        std::string name;
        std::vector<size_t> words; ///< of its text, as File::words
        bool joins{false};         ///< see joins_words()
        bool joins_a_call{false};
    };
    struct File {
        std::string path, uri;
        std::vector<size_t> words;                 ///< hashes of its identifiers, sorted
        std::vector<size_t> declares;              ///< and of what it can declare, see may_declare()
        bool failed{true};                         ///< until it is read
        std::vector<Define> defines;
        bool joins{false}; ///< words, in what it calls a macro with
        std::vector<size_t> given; ///< of the words it calls macros with, as `words`
        std::shared_ptr<const names::Graph> graph; ///< once it is parsed
        std::shared_ptr<const SyntaxIndex> macros; ///< that it defines
        std::vector<std::pair<std::string, int>> made; ///< see MacroPlace, and the line
        void read(std::string_view text) {
            words = words_of(text);
            if (text.find(names::kWildcard) != text.npos) {
                words.push_back(hash(names::kWildcard));
                std::ranges::sort(words);
            }
            int line = 1;
            size_t counted = 0;
            names::each_macro(text, [&](const names::MacroPlace& at) -> size_t {
                line += int(std::ranges::count(text.substr(counted, at.offset - counted), '\n'));
                counted = at.offset;
                if (at.made)
                    made.emplace_back(at.name, line);
                return 0;
            });
            defines = defines_in(text);
            names::each_call_text(text, [&](std::string_view call) {
                std::ranges::move(words_of(call), std::back_inserter(given));
                joins |= names::joins_words(call);
            });
            sort(given);
        }
        bool writes(size_t word) const { return std::ranges::binary_search(words, word); }
    };
    static size_t hash(std::string_view word) { return std::hash<std::string_view>{}(word); }

    /// Words of a text that are no macro's call, and the macros it calls.
    struct Said {
        std::vector<std::string> words, called;
        void add(std::string_view text) {
            names::each_word(text, [&](std::string_view word) {
                const auto at = size_t(word.data() - text.data());
                const bool call = at > 0 && text[at - 1] == '`' && (at < 2 || text[at - 2] != '`');
                (call ? called : words).emplace_back(word);
            });
        }
    };
    /// What a file gives macros, in the parentheses of its calls, and what its own say.
    struct Given : Said {
        std::multimap<std::string, Said> bodies;
    };
    static Given given_in(std::string_view text) {
        Given given;
        std::set<const char*> params; // the first of each `define's, whose list is no call
        names::each_define(text, [&](const names::DefineText& define) {
            given.bodies.emplace(define.name, Said{})->second.add(define.body);
            if (!define.params.empty())
                params.insert(define.params.front().data());
            for (const auto& each : define.defaults)
                given.add(each);
        });
        names::each_call_text(text, [&](std::string_view call) {
            const auto it = params.lower_bound(call.data());
            if (it == params.end() || *it >= call.data() + call.size())
                given.add(call);
        });
        return given;
    }

    /// Of @p where the files that neither @p states nor @p extra have read.
    LeftOut(const NotIndexed& where, const std::unordered_set<std::string>& listed,
            const std::vector<std::shared_ptr<const DocumentState>>& states,
            const std::vector<ExtraIndexInfo>& extra) {
        std::unordered_map<std::string, std::string> left; // by key(), the path
        for (const auto& path : where.files)
            left.emplace(key(uri_from_path(path)), path);
        // What a shard or a buffer read, by key().  Either can be of one of these
        // files as well: a buffer of one, and what that includes.
        std::unordered_map<std::string, std::vector<const std::vector<std::string>*>> reads;
        std::vector<std::string> todo;
        const auto add = [&](const std::string& uri, auto... lists) {
            auto& all = reads[key(uri)];
            (all.push_back(lists), ...);
        };
        for (const auto& each : extra)
            add(each.uri, &each.index_ref().source_files, &each.index_ref().include_dependencies);
        for (const auto& state : states)
            add(uri_from_path(state->normalized_path), &state->include_dependencies);
        // Only what a listed file reads, at any depth, is of the project.  A path is
        // spelled in the system's way, a uri is not: only uris are compared.
        for (const auto& path : listed)
            if (auto at = key(uri_from_path(path)); reads.contains(at))
                todo.push_back(std::move(at));
        std::unordered_set<std::string> seen(todo.begin(), todo.end());
        while (!todo.empty()) {
            const auto at = std::move(todo.back());
            todo.pop_back();
            left.erase(at);
            if (const auto it = reads.find(at); it != reads.end())
                for (const auto* list : it->second)
                    for (const auto& each : *list)
                        if (auto next = key(each); seen.insert(next).second)
                            todo.push_back(std::move(next));
        }
        std::set<std::string> graphs;
        for (const auto& [at, lists] : reads)
            if (left.contains(at)) {
                graphs.insert(at);
                for (const auto* list : lists)
                    for (const auto& each : *list)
                        graphs.insert(key(each));
            }
        for (const auto& at : graphs)
            if (const auto it = left.find(at); it != left.end()) {
                read.push_back(uri_from_path(it->second));
                left.erase(it);
            }
        for (const auto& [uri, path] : left)
            files.push_back({path, uri_from_path(path)});
        std::ranges::sort(files, {}, &File::path);
        in_parallel(files.size(), [&](size_t i) {
            const auto text = read_file_text_optional(files[i].path);
            std::error_code ec;
            if (!text) {
                files[i].failed = std::filesystem::exists(files[i].path, ec);
                return;
            }
            files[i].read(*text);
            names::may_declare(*text, [&](std::string_view word) {
                files[i].declares.push_back(hash(word));
            });
            files[i].failed = false;
        });
    }

    static void sort(std::vector<size_t>& words) {
        std::ranges::sort(words);
        words.erase(std::ranges::unique(words).begin(), words.end());
    }
    static std::vector<size_t> words_of(std::string_view text) {
        std::vector<size_t> words;
        names::each_word(text, [&](std::string_view word) { words.push_back(hash(word)); });
        sort(words);
        return words;
    }
    static Define define(std::string_view name, std::string_view body, const auto& params) {
        Define result{std::string(name), words_of(body), names::joins_words(body),
                      names::joins_a_call(body)};
        for (const auto& param : params)
            std::erase(result.words, hash(param));
        return result;
    }
    static std::vector<Define> defines_in(std::string_view text) {
        std::vector<Define> result;
        names::each_define(text, [&](const names::DefineText& each) {
            result.push_back(define(each.name, each.body, each.params));
            for (const auto& value : each.defaults)
                std::ranges::move(words_of(value), std::back_inserter(result.back().words));
            sort(result.back().words);
        });
        return result;
    }

    std::vector<File> files;
    /// Uris of such files whose graph is there: a buffer, or what one includes.
    std::vector<std::string> read;

    /// @p family of @p known, a second reading or not, in @p project, where a shard
    /// has another number and a file can have another graph.
    static std::vector<names::DeclRef> same_in(const names::Project& project,
                                               const names::Project& known,
                                               const std::set<names::DeclRef>& family) {
        std::vector<names::DeclRef> same;
        for (const auto& ref : family) {
            const auto& decl = known.decl(ref);
            for (const auto shard : project.shards_of(known.file(ref.shard).uri)) {
                const auto& graph = project.graph(shard);
                if (&graph == &known.graph(ref.shard)) {
                    same.push_back({shard, ref.decl});
                    continue;
                }
                const auto [first, last] = graph.declared(graph.find(known.name(ref)));
                for (const auto* each = first; each != last; ++each)
                    if (each->line == decl.line && each->col == decl.col)
                        same.push_back({shard, uint32_t(each - graph.decls.data())});
            }
        }
        return same;
    }

    /// A use, by file and line, of the name of @p found in one of @p uris that
    /// could mean it if that file were `include`d where @p found is declared.
    /// Nothing `include`s them, so nothing says where they go.
    static std::optional<std::pair<std::string, int>>
    if_included(ProjectNames& standing, const names::Resolver::References& found,
                const std::unordered_set<std::string_view>& uris,
                const std::function<bool(const names::File&, const names::Use&)>& asks);

  private:
    /// Of a header that is `include`d in another case, where that finds it, the same.
    static std::string key(std::string uri) {
#if defined(_WIN32) || defined(__APPLE__)
        std::ranges::transform(uri, uri.begin(),
                               [](char c) { return char(std::tolower(static_cast<unsigned char>(c))); });
#endif
        return uri;
    }
};

std::optional<std::pair<std::string, int>>
Analyzer::LeftOut::if_included(
    ProjectNames& standing, const names::Resolver::References& found,
    const std::unordered_set<std::string_view>& uris,
    const std::function<bool(const names::File&, const names::Use&)>& asks) {
    using names::ScopeKind;
    const auto& project = standing.project;
    const std::string name(project.name(*found.family.begin()));
    const auto is_in = [](const names::Graph& graph, names::Id scope, auto... kinds) {
        for (; scope != names::kNone; scope = graph.scopes[scope].parent)
            if (((graph.scopes[scope].kind == kinds) || ...))
                return true;
        return false;
    };
    // A module is not written inside of another file's: what it does not see where
    // it stands it does not see at all.
    const auto can_ask = [&](const names::File& file, const names::Use& use) {
        return !is_in(*file.graph, use.scope, ScopeKind::Module, ScopeKind::Interface,
                      ScopeKind::Package) &&
               asks(file, use);
    };
    const auto top = [&](uint32_t shard) {
        while (project.shards()[shard].scope != names::kNone)
            shard = project.shards()[shard].by;
        return shard;
    };
    // The places whose use does not mean what the file itself or what `include`s it
    // declares.  What it imports or finds at the top of another file does not count:
    // the scope that takes the file comes before that.
    using Place = std::tuple<std::string_view, int, int>;
    // `import q::*;` gives a name only where the scope the text goes to has none.
    const bool goes_there = std::ranges::any_of(found.family, [&](const auto& ref) {
        const auto kind = project.scope(project.whole({ref.shard, project.decl(ref).scope})).kind;
        return kind == ScopeKind::Module || kind == ScopeKind::Interface ||
               kind == ScopeKind::Package || kind == ScopeKind::Generate || kind == ScopeKind::Unit;
    });
    std::set<Place> open;
    std::set<std::string_view> asked, outside_class, included;
    for (const auto& file : project.files())
        for (const auto& each : file.graph->includes)
            included.insert(file.graph->files[each.file]);
    for (uint32_t shard = 0; shard < project.shards().size(); ++shard) {
        const auto& file = project.file(shard);
        const auto id = uris.contains(file.uri) ? file.graph->find(name) : names::kNone;
        if (id == names::kNone)
            continue;
        const auto [first, last] = file.graph->used(id);
        for (const auto* use = first; use != last; ++use) {
            if (!can_ask(file, *use))
                continue;
            const auto answer = standing.resolver.resolve(shard, *use);
            if (answer.kind == names::Meaning::Found &&
                std::ranges::all_of(answer.decls, [&](const auto& decl) {
                    return top(decl.shard) == top(shard);
                }))
                continue;
            if (goes_there && (use->role == names::Role::Plain || use->role == names::Role::Path ||
                               use->role == names::Role::Type) &&
                answer.kind == names::Meaning::Found &&
                std::ranges::none_of(file.graph->imports, [&](const names::Import& import) {
                    for (auto scope = use->scope; import.item == id && scope != names::kNone;
                         scope = file.graph->scopes[scope].parent)
                        if (scope == import.scope)
                            return true;
                    return false;
                }) &&
                std::ranges::all_of(answer.decls, [&](const auto& decl) {
                    return project.scope(project.whole({decl.shard, project.decl(decl).scope})).kind ==
                           ScopeKind::Package;
                }))
                return std::pair(file.uri, use->line);
            open.emplace(file.uri, use->line, use->col);
            asked.insert(file.uri);
            if (!is_in(*file.graph, use->scope, ScopeKind::Class))
                outside_class.insert(file.uri);
        }
    }
    if (open.empty())
        return std::nullopt;

    // Each of them a second time, by itself in a scope of its own where the name is
    // declared; and those that nothing includes also together in one, as they can
    // need each other.  What one declares must not hide the name from another.
    constexpr std::string_view kInClass = "#in-class", kAlone = "#alone", kThere = "#included";
    const auto& files = project.files();
    auto all = files;
    std::vector<std::string> in_class, alone, there;
    const auto copy = [&](const names::File& file, std::string_view suffix, auto& list) {
        list.push_back(file.uri + std::string(suffix));
        all.push_back(file);
        all.back().uri = list.back();
        if (suffix != kThere && !file.graph->includes.empty()) {
            auto graph = std::make_shared<names::Graph>(*file.graph);
            graph->includes.clear();
            all.back().graph = std::move(graph);
        }
    };
    for (const auto& file : files) {
        if (asked.contains(file.uri)) {
            if (outside_class.contains(file.uri)) // no class is written inside of another
                copy(file, kInClass, in_class);
            copy(file, kAlone, alone);
        }
        if (uris.contains(file.uri) && !included.contains(file.uri))
            copy(file, kThere, there);
    }
    std::map<uint32_t, std::map<names::Id, bool>> scopes; // by file; whether it is a class
    // Where the scope takes the text of a file; whether to go on around it, where
    // the type that has the name is seen.
    const auto add = [&](names::ScopeRef scope) {
        switch (const auto kind = project.scope(scope).kind) {
        case ScopeKind::Struct:
        case ScopeKind::Covergroup:
        case ScopeKind::Coverpoint:
        case ScopeKind::Clocking:
        case ScopeKind::Modport:
            return true;
        case ScopeKind::Unit: // where they stand
        case ScopeKind::Subroutine:
        case ScopeKind::Block:
            return false;
        default:
            scopes[project.shards()[scope.shard].file].emplace(scope.scope,
                                                               kind == ScopeKind::Class);
            return kind == ScopeKind::Class;
        }
    };
    for (const auto& ref : found.family)
        for (auto scope = project.whole({ref.shard, project.decl(ref).scope}); add(scope);)
            scope = project.whole({scope.shard, project.scope(scope).parent});
    if (scopes.empty())
        return std::nullopt;
    for (const auto& [file, of] : scopes) {
        auto graph = std::make_shared<names::Graph>(*files[file].graph);
        const auto open_scope = [&](names::Id in) {
            graph->scopes.push_back({.kind = ScopeKind::Generate, .parent = in});
            return names::Id(graph->scopes.size() - 1);
        };
        const auto include = [&](const std::string& uri, names::Id in) {
            graph->includes.push_back({uint32_t(graph->files.size()), in});
            graph->files.push_back(uri);
        };
        for (const auto& [scope, is_class] : of) {
            for (const auto& uri : is_class ? in_class : alone)
                include(uri, open_scope(scope));
            if (is_class) // a class is not written inside of another
                continue;
            const auto shared = open_scope(scope);
            for (const auto& uri : there)
                include(uri, shared);
        }
        all[file].graph = std::move(graph);
    }
    ProjectNames names(std::move(all), standing);
    const auto answer =
        names.resolver.references(same_in(names.project, project, found.family));
    const auto use_at = [&](uint32_t shard,
                            const names::Use* use) -> std::optional<std::pair<std::string, int>> {
        if (!use)
            return std::nullopt;
        const auto& file = names.project.file(shard);
        auto uri = file.uri;
        for (const auto suffix : {kInClass, kAlone, kThere})
            if (uri.ends_with(suffix)) {
                uri.resize(uri.size() - suffix.size());
                break;
            }
        if (!open.contains({uri, use->line, use->col}))
            return std::nullopt;
        if (file.uri.ends_with(kInClass) && is_in(*file.graph, use->scope, ScopeKind::Class))
            return std::nullopt;
        return std::pair(uri, use->line);
    };
    for (const auto& each : answer.places)
        if (auto at = use_at(each.shard, each.use))
            return at;
    for (const auto& each : answer.doubts)
        if (auto at = use_at(each.shard, each.use))
            return at;
    return std::nullopt;
}

std::string Analyzer::macro_clash(const std::string& name, const std::string& new_name,
                                  const std::vector<std::shared_ptr<const DocumentState>>& states,
                                  const std::vector<ExtraIndexInfo>& extra) {
    if (names::is_directive(new_name))
        return "`" + new_name + "` is a directive; not renaming a macro to it";
    std::string found;
    const auto look = [&](const SyntaxIndex& index, const std::string& file) {
        const auto place = [&](SourceFileID id, int line) {
            const auto uri = index.source_uri(id);
            return path_from_file_uri(uri.empty() ? file : uri) + ":" + std::to_string(line);
        };
        for (const auto& each : index.macro_references)
            if (found.empty() && each.name == new_name)
                found = "`" + new_name + "` already names a macro at " + place(each.file_id, each.line);
        for (const auto& each : index.macros)
            if (found.empty() && std::ranges::count(each.params, new_name) &&
                std::ranges::count(names::macros_called(each.body), name))
                found = "`" + new_name + "` names a parameter at " + place(each.file_id, each.line) +
                        ", where the macro `" + name + "` is called";
    };
    for (const auto& state : states)
        look(get_dynamic_index(*state), state->uri);
    for (const auto& each : extra)
        look(each.index_ref(), each.uri);
    return found;
}

std::string Analyzer::made_call(const std::string& name,
                                const std::vector<std::shared_ptr<const DocumentState>>& states,
                                const std::vector<ExtraIndexInfo>& extra, const LeftOut& left) {
    std::map<std::string, const std::string*> texts; // by uri; of a closed file, none
    for (const auto& state : states)
        texts.emplace(uri_from_path(state->normalized_path), &state->text);
    struct Call {
        std::string made, uri;
        int line;
    };
    std::vector<Call> calls;
    const auto any = [](std::string_view) { return true; };
    const auto add = [&](std::string_view made, std::string_view uri, int line) {
        if (made.find_first_of("`*") != made.npos &&
            (names::makes_macro(made, name, any) || made.starts_with(name + "``")))
            calls.push_back({std::string(made), std::string(uri), line});
    };
    const auto add_index = [&](const SyntaxIndex& index, const std::string& file) {
        for (const auto& each : index.macro_references) {
            const auto uri = index.source_uri(each.file_id);
            add(each.name, uri.empty() ? std::string_view(file) : uri, each.line);
        }
    };
    for (const auto& state : states)
        add_index(get_dynamic_index(*state), uri_from_path(state->normalized_path));
    for (const auto& each : extra)
        if (texts.try_emplace(each.uri, nullptr).second)
            add_index(each.index_ref(), each.uri);
    for (const auto& file : left.files) {
        texts.try_emplace(file.uri, nullptr);
        for (const auto& [made, line] : file.made)
            add(made, file.uri, line);
    }
    if (calls.empty())
        return {};

    // What a use can give: the words in the parentheses of any call, and those of the
    // macros that are called there.
    const std::vector<std::pair<std::string, const std::string*>> files(texts.begin(), texts.end());
    std::vector<LeftOut::Given> given(files.size());
    in_parallel(files.size(), [&](size_t i) {
        if (files[i].second)
            given[i] = LeftOut::given_in(*files[i].second);
        else if (const auto text = read_file_text_optional(path_from_file_uri(files[i].first)))
            given[i] = LeftOut::given_in(*text);
    });
    std::unordered_set<std::string> words, called;
    for (const auto& each : given) {
        words.insert(each.words.begin(), each.words.end());
        called.insert(each.called.begin(), each.called.end());
    }
    for (std::vector<std::string> todo(called.begin(), called.end()); !todo.empty();) {
        const auto macro = std::move(todo.back());
        todo.pop_back();
        for (const auto& each : given)
            for (auto [it, end] = each.bodies.equal_range(macro); it != end; ++it) {
                words.insert(it->second.words.begin(), it->second.words.end());
                for (const auto& next : it->second.called)
                    if (called.insert(next).second)
                        todo.push_back(next);
            }
    }
    const auto can_be = [&](std::string_view text) {
        return names::made_of(text, [&](std::string_view word) {
            return words.contains(std::string(word));
        });
    };
    for (const auto& call : calls)
        if (names::makes_macro(call.made, name, can_be) || call.made.starts_with(name + "``"))
            return "a macro puts the call of a macro together at " + path_from_file_uri(call.uri) +
                   ":" + std::to_string(call.line) + " that can be `" + name + "`; not renaming it";
    return {};
}

std::string
Analyzer::left_behind(const std::string& name, const DocumentState& asking,
                      const RenameTarget* target,
                      const std::vector<std::shared_ptr<const DocumentState>>& states,
                      const std::vector<ExtraIndexInfo>& extra, const NotIndexed& where) const {
    // What changes: the name, and what macros make of it.
    std::vector<std::pair<std::string, const names::Resolver::References*>> changed;
    std::set<std::string> projects;
    if (target) {
        const auto& project = target->names->project;
        const auto add = [&](const std::string& each, const names::Resolver::References& found) {
            if (Seen(project, found.family).reach != names::Project::Reach::Never)
                changed.emplace_back(each, &found);
        };
        add(name, target->found);
        for (const auto& each : target->made)
            add(each.name, each.found);
        if (changed.empty()) // no other file can name it
            return {};
        projects = target->projects;
    }
    std::shared_ptr<const ProjectParseInputs> inputs;
    std::unordered_set<std::string> listed;
    {
        std::lock_guard<std::mutex> lock(map_mutex_);
        inputs = parse_inputs_;
        listed = extra_file_set_;
    }
    const names::Project no_files{std::vector<names::File>{}};
    ProjectFilter homes(inputs, target ? target->names->project : no_files);
    if (!target)
        if (auto home = homes.home(asking.normalized_path); !home.empty())
            projects.insert(std::move(home));
    for (const auto& [root, why] : where.unlisted)
        if (projects.empty() || root.empty() || projects.contains(root))
            return why + "; not renaming `" + name +
                   "`, because uses in files nobody read would be left behind";

    if (!target && inputs) {
        const auto configured = [&](const std::string& path) {
            return std::ranges::any_of(inputs->for_path(path).defines, [&](const std::string& each) {
                return std::string_view(each).substr(0, each.find_first_of("=(")) == name;
            });
        };
        std::string at;
        const auto look = [&](const SyntaxIndex& index, const std::string& path) {
            if (at.empty() &&
                std::ranges::count(index.macro_references, name, &MacroReference::name) &&
                configured(path))
                at = path;
        };
        for (const auto& state : states)
            look(get_dynamic_index(*state), state->normalized_path);
        for (const auto& each : extra)
            look(each.index_ref(), path_from_file_uri(each.uri));
        if (!at.empty())
            return "the configuration of " + at + " defines the macro `" + name +
                   "`; not renaming it";
    }

    auto all = where;
    if (target)
        for (const auto& [uri, of] : target->outside) {
            homes.add(uri, of);
            all.files.push_back(path_from_file_uri(uri));
        }
    LeftOut left(all, listed, states, extra);
    std::erase_if(left.files, [&](const auto& file) { return !homes.admits(file.uri, projects); });
    std::erase_if(left.read, [&](const auto& uri) { return !homes.admits(uri, projects); });
    if (target && left.files.empty() && left.read.empty())
        return {};
    const std::string add_it = ", which is not indexed; not renaming it.  Add the file to the "
                               "project, or `include` it";
    const auto place = [](std::string_view uri, int line) {
        return path_from_file_uri(std::string(uri)) + ":" + std::to_string(line);
    };
    for (const auto& file : left.files)
        if (file.failed)
            return "`" + name + "` can also be used in " + file.path +
                   ", which cannot be read; not renaming it";
    std::map<std::string, const std::string*> buffers;
    for (const auto& state : states)
        buffers.emplace(uri_from_path(state->normalized_path), &state->text);
    if (!target) {
        const auto written = [&](const std::string& uri) -> std::string {
            const auto buffer = buffers.find(uri);
            const auto text = buffer != buffers.end()
                                  ? std::optional(*buffer->second)
                                  : read_file_text_optional(path_from_file_uri(uri));
            const auto line = text ? names::macro_written_on(*text, name) : 0;
            return line ? "the macro `" + name + "` is also written at " + place(uri, line) + add_it
                        : "";
        };
        for (const auto& uri : left.read)
            if (auto why = written(uri); !why.empty())
                return why;
        for (const auto& file : left.files)
            if (file.writes(LeftOut::hash(name)))
                if (auto why = written(file.uri); !why.empty())
                    return why;
        return made_call(name, states, extra, left);
    }

    const auto& known = target->names->project;
    // A file that is indexed can have a macro from one that is not, in a branch that is
    // switched off.
    std::vector<NameWriters::Outside> outside_files;
    for (const auto& file : left.files)
        outside_files.push_back({file.uri, &file.words});
    if (std::ranges::any_of(left.files, [](const auto& file) { return !file.defines.empty(); }))
        for (const auto& [each, found] : changed) {
            UseWriters writers(each, known, states, extra, outside_files);
            Seen seen(known, found->family);
            seen.included = writers.included_by(seen.own_files);
            for (const auto& file : known.files()) {
                if (file.again || !homes.admits(file.uri, projects))
                    continue;
                Unread at{file.uri, {}, {}, true, nullptr, file.graph, {}};
                at.writers = writers.called_in(file, true);
                if (at.writers.empty())
                    continue;
                for (const auto& state : states)
                    if (uri_from_path(state->normalized_path) == file.uri)
                        at.open = state;
                look_for_unread(at, each);
                for (const auto& call : at.left)
                    if (!call.writer.empty() && seen.from(file.uri, call))
                        return "the macro `" + call.writer + "`, used at " +
                               place(file.uri, call.line) + ", can write `" +
                               (call.wildcard ? names::kWildcard : each) +
                               "` itself, in a file that is not indexed; not renaming it";
            }
        }

    // Which of them can hold a use: what writes the name, or a macro that does.
    std::vector<LeftOut::Define> bodies;
    std::set<std::string> with_params; // the files whose text tells the defaults of these
    const auto add_bodies = [&](const SyntaxIndex& index, const std::string& file) {
        for (const auto& each : index.macros) {
            auto uri = index.source_uri(each.file_id);
            if (uri.empty())
                uri = file;
            if (!each.params.empty())
                with_params.insert(uri_from_path(path_from_file_uri(uri))); // as in `buffers`
            bodies.push_back(LeftOut::define(each.name, each.body, each.params));
        }
    };
    for (const auto& each : extra)
        add_bodies(each.index_ref(), each.uri);
    for (const auto& state : states)
        add_bodies(get_dynamic_index(*state), state->uri);
    {
        const std::vector<std::string> uris(with_params.begin(), with_params.end());
        std::vector<std::vector<LeftOut::Define>> found(uris.size());
        in_parallel(uris.size(), [&](size_t i) {
            if (const auto it = buffers.find(uris[i]); it != buffers.end())
                found[i] = LeftOut::defines_in(*it->second);
            else if (const auto text = read_file_text_optional(path_from_file_uri(uris[i])))
                found[i] = LeftOut::defines_in(*text);
        });
        for (auto& each : found)
            std::ranges::move(each, std::back_inserter(bodies));
    }
    // By hash of the macro's name, who defines it.
    std::unordered_map<size_t, std::vector<std::pair<LeftOut::File*, const LeftOut::Define*>>>
        defines;
    for (auto& file : left.files)
        for (const auto& each : file.defines) {
            bodies.push_back(each);
            defines[LeftOut::hash(each.name)].emplace_back(&file, &each);
        }
    std::set<size_t> wanted; // hashes of the names, and of the macros that write them
    for (const auto& each : changed)
        wanted.insert(LeftOut::hash(each.first));
    std::set<std::string> macros; // of those, by name
    // What an indexed file calls and nobody it includes defines, when that takes a
    // definition from one of these files to make or to write a name.
    std::set<std::string> joined;
    std::set<size_t> joining;     // macros that make a name of words
    std::set<std::string> makers; // files that can so make one of these
    const auto hit = [](const std::vector<size_t>& words, const std::set<size_t>& of) {
        return std::ranges::any_of(words, [&](size_t word) { return of.contains(word); });
    };
    size_t parsed = 0;
    // Parses @p now; why that is not possible, or nothing.
    const auto parse = [&](const std::vector<LeftOut::File*>& now) -> std::string {
        parsed += now.size();
        if (parsed > kMaxNotIndexedForRename)
            return "more than " + std::to_string(kMaxNotIndexedForRename) +
                   " files that are not indexed can use `" + name + "`, one of them " +
                   now.front()->path + "; not renaming it";
        in_parallel(now.size(), [&](size_t i) {
            auto& file = *now[i];
            const auto text = read_file_text_optional(file.path);
            if (!text || text->size() > kMaxParsedForRename)
                return;
            const auto state = make_state(file.uri, *text);
            if (!state || !state->tree)
                return;
            if (text->find("`define") != std::string::npos) {
                auto macros = std::make_shared<SyntaxIndex>();
                const auto& index = get_dynamic_index(*state);
                macros->source_files = index.source_files;
                macros->macros = index.macros;
                file.macros = std::move(macros);
            }
            // Its tree is not kept: these can be many.
            file.graph = names::build(*state->tree, std::span(&file.uri, 1)).front().graph;
        });
        for (const auto* file : now) {
            if (!file->graph)
                return "`" + name + "` can also be used in " + file->path +
                       ", which is not indexed and cannot be read; not renaming it";
            if (file->macros)
                add_bodies(*file->macros, file->uri);
        }
        return {};
    };
    for (;;) {
        for (bool again = true; again;) {
            again = false;
            for (const auto& macro : bodies)
                if (hit(macro.words, wanted) && wanted.insert(LeftOut::hash(macro.name)).second) {
                    macros.insert(macro.name);
                    again = true;
                }
        }
        // A macro can also make a name of words: those it is called with, and those
        // that any macro has.
        std::unordered_set<size_t> in_bodies;
        for (const auto& macro : bodies) {
            in_bodies.insert(macro.words.begin(), macro.words.end());
            if (macro.joins)
                joining.insert(LeftOut::hash(macro.name));
        }
        for (bool again = !joining.empty(); again;) {
            again = false;
            for (const auto& macro : bodies)
                again |= hit(macro.words, joining) &&
                         joining.insert(LeftOut::hash(macro.name)).second;
        }
        // Of a macro, by the hash of its name: the macros it calls, and its words that
        // can be a part of one of the names.
        struct Called {
            std::vector<size_t> calls, parts;
            bool joins_a_call{false};
        };
        std::unordered_map<size_t, Called> by_name;
        std::unordered_set<size_t> parts;
        const auto add_parts = [&](std::string_view of) {
            for (size_t at = 0; at < of.size(); ++at)
                for (size_t end = at + 1; end <= of.size(); ++end)
                    parts.insert(LeftOut::hash(of.substr(at, end - at)));
        };
        for (const auto& each : changed)
            add_parts(each.first);
        std::ranges::for_each(macros, add_parts);
        for (const auto& macro : bodies)
            by_name[LeftOut::hash(macro.name)].joins_a_call |= macro.joins_a_call;
        for (const auto& macro : bodies) {
            auto& of = by_name[LeftOut::hash(macro.name)];
            for (const auto word : macro.words) {
                if (by_name.contains(word))
                    of.calls.push_back(word);
                if (parts.contains(word))
                    of.parts.push_back(word);
            }
        }
        const auto each_called = [&](const std::vector<size_t>& from, const auto& f) {
            std::unordered_set<size_t> seen;
            for (auto todo = from; !todo.empty();) {
                const auto of = todo.back();
                todo.pop_back();
                const auto it = by_name.find(of);
                if (it == by_name.end() || !seen.insert(of).second)
                    continue;
                f(of, it->second);
                todo.insert(todo.end(), it->second.calls.begin(), it->second.calls.end());
            }
        };
        // Whether words that are there make one of the names, or a macro's.
        const auto can_be_made = [&](const auto& there, bool a_call) {
            const auto made = [&](const std::string& each) {
                return names::made_of(
                    each, [&](std::string_view word) { return there(LeftOut::hash(word)); });
            };
            return std::ranges::any_of(changed, [&](const auto& each) { return made(each.first); }) ||
                   (a_call && std::ranges::any_of(macros, made));
        };
        std::unordered_set<size_t> anywhere = in_bodies;
        for (const auto& file : left.files)
            anywhere.insert(file.given.begin(), file.given.end());
        // Most names cannot be made of all there is.
        const bool some =
            can_be_made([&](size_t word) { return anywhere.contains(word); }, true);
        const auto can_make = [&](const LeftOut::File& file) {
            if (!file.joins && !hit(file.words, joining))
                return false;
            std::unordered_set<size_t> called_words;
            bool any_call = file.joins;
            each_called(file.words, [&](size_t, const Called& macro) {
                any_call |= macro.joins_a_call;
                called_words.insert(macro.parts.begin(), macro.parts.end());
            });
            return can_be_made(
                [&](size_t word) {
                    return std::ranges::binary_search(file.given, word) ||
                           called_words.contains(word) || (any_call && in_bodies.contains(word));
                },
                any_call);
        };
        std::set<LeftOut::File*> now_set;
        std::vector<size_t> called; // by what makes a name so: what defines those is read, too
        for (auto& file : left.files)
            if (!file.graph) {
                if (hit(file.words, wanted))
                    now_set.insert(&file);
                if (some && can_make(file)) {
                    now_set.insert(&file);
                    makers.insert(file.uri);
                    called.insert(called.end(), file.words.begin(), file.words.end());
                }
            }
        std::map<std::string_view, bool> lacks; // whether one of these files defines what it needs
        for (const auto& file : known.files()) {
            std::optional<bool> makes; // what can_make() says of its text
            for (const auto& macro : file.graph->unexpanded) {
                const auto of = LeftOut::hash(macro);
                const auto [it, added] = lacks.try_emplace(macro, false);
                if (added)
                    each_called({of}, [&](size_t each, const Called&) {
                        it->second |= defines.contains(each);
                    });
                if (!it->second)
                    continue;
                if (!wanted.contains(of)) {
                    if (!makes) {
                        const auto buffer = buffers.find(file.uri);
                        const auto text =
                            buffer != buffers.end()
                                ? std::optional(*buffer->second)
                                : read_file_text_optional(path_from_file_uri(file.uri));
                        LeftOut::File as_left;
                        if (text)
                            as_left.read(*text);
                        // What it gives the macro can also write the name.
                        makes = text && (hit(as_left.words, wanted) || can_make(as_left));
                    }
                    if (!*makes)
                        continue;
                    makers.insert(file.uri);
                }
                joined.insert(macro);
                called.push_back(of);
            }
        }
        for (std::unordered_set<size_t> seen; !called.empty();) {
            const auto of = called.back();
            called.pop_back();
            if (!seen.insert(of).second)
                continue;
            if (const auto it = by_name.find(of); it != by_name.end())
                called.insert(called.end(), it->second.calls.begin(), it->second.calls.end());
            if (const auto it = defines.find(of); it != defines.end())
                for (const auto& [file, macro] : it->second)
                    if (!file->graph)
                        now_set.insert(file);
        }
        const std::vector<LeftOut::File*> now(now_set.begin(), now_set.end());
        if (now.empty())
            break;
        if (auto why = parse(now); !why.empty())
            return why;
    }

    // Of `x.name` the type of `x`, what a class extends, or a scope before the name
    // can be declared in one that does not write it.  Those are looked for from the
    // uses that mean nothing so far, down to what they need.
    {
        auto files = known.files();
        for (const auto& file : left.files)
            if (file.graph)
                files.push_back({file.uri, file.graph});
        ProjectNames names(std::move(files), *target->names);
        const auto& project = names.project;
        std::set<const names::Graph*> todo;
        for (uint32_t shard = 0; shard < project.shards().size(); ++shard)
            for (const auto& [each, found] : changed) {
                const auto& graph = project.graph(shard);
                const auto id = graph.find(each);
                if (id == names::kNone) // uses without a name have that one
                    continue;
                const auto [first, last] = graph.used(id);
                if (!todo.contains(&graph) &&
                    std::any_of(first, last, [&](const names::Use& use) {
                        return names.resolver.resolve(shard, use).kind != names::Meaning::Found;
                    }))
                    todo.insert(&graph);
            }
        std::unordered_map<size_t, std::vector<LeftOut::File*>> declaring;
        std::unordered_map<std::string_view, LeftOut::File*> by_uri;
        for (auto& file : left.files) {
            by_uri.emplace(file.uri, &file);
            for (const auto word : file.declares)
                declaring[word].push_back(&file);
        }
        std::unordered_map<const names::Graph*, std::string_view> uris;
        for (const auto& file : project.files())
            uris.emplace(file.graph.get(), file.uri);
        while (!todo.empty()) {
            std::set<LeftOut::File*> now;
            const auto need = [&](size_t word) {
                if (const auto it = declaring.find(word); it != declaring.end())
                    for (auto* file : it->second)
                        if (!file->graph)
                            now.insert(file);
            };
            for (const auto* graph : todo) {
                for (const auto& each : graph->strings)
                    need(LeftOut::hash(each));
                const auto uri = uris.at(graph); // of what `include`s it
                need(LeftOut::hash(path_from_file_uri(std::string(uri.substr(uri.rfind('/') + 1)))));
                for (const auto& each : graph->includes)
                    if (const auto it = by_uri.find(graph->files[each.file]);
                        it != by_uri.end() && !it->second->graph)
                        now.insert(it->second);
            }
            todo.clear();
            const std::vector<LeftOut::File*> files_now(now.begin(), now.end());
            if (files_now.empty())
                break;
            if (auto why = parse(files_now); !why.empty())
                return why;
            for (const auto* file : files_now) {
                uris.emplace(file->graph.get(), file->uri);
                todo.insert(file->graph.get());
            }
        }
    }

    // With the macros of each other.
    auto all_extra = extra;
    std::vector<names::File> outside, reread;
    std::unordered_set<std::string_view> outside_uris;
    for (const auto& file : left.files)
        if (file.graph) {
            outside.push_back({file.uri, file.graph});
            outside_uris.insert(file.uri);
            if (file.macros)
                all_extra.push_back({file.path, file.uri, file.macros});
        }
    if (outside.empty() && left.read.empty())
        return {};
    outside_uris.insert(left.read.begin(), left.read.end());
    std::set<std::string> defined_outside;
    for (const auto& file : left.files)
        if (file.macros)
            for (const auto& macro : file.macros->macros)
                if (macros.contains(macro.name))
                    defined_outside.insert(macro.name);
    auto files = known.files();
    std::vector<size_t> reread_at; // in `files`
    if (!defined_outside.empty() || !joined.empty())
        for (size_t i = 0; i < files.size(); ++i)
            if (!files[i].again &&
                std::ranges::any_of(files[i].graph->unexpanded, [&](const auto& macro) {
                    return defined_outside.contains(macro) || joined.contains(macro);
                })) {
                reread_at.push_back(i);
                reread.push_back(files[i]);
            }
    ExpandedByUri expanded;
    reread.insert(reread.end(), outside.begin(), outside.end());
    std::set<std::string_view> defined;
    for (const auto& macro : bodies)
        defined.insert(macro.name);
    // What a macro makes can be the call of another, and so can what it is given: that
    // is seen once the first is expanded, and the file is read again with both.
    const auto as_read = reread;
    std::vector<std::set<std::string>> calls;
    for (const auto& file : reread)
        calls.emplace_back(file.graph->unexpanded.begin(), file.graph->unexpanded.end());
    std::vector<size_t> now(reread.size());
    std::iota(now.begin(), now.end(), size_t{0});
    constexpr int kMaxRounds = 8;
    for (int round = 0; !now.empty(); ++round) {
        std::vector<names::File> reading;
        for (const auto i : now) {
            reading.push_back(as_read[i]);
            if (round > 0) {
                auto graph = std::make_shared<names::Graph>(*as_read[i].graph);
                graph->unexpanded.assign(calls[i].begin(), calls[i].end());
                reading.back().graph = std::move(graph);
            }
        }
        expand_macros(reading, states, all_extra, Expand::All, true, expanded);
        std::vector<size_t> next;
        for (size_t at = 0; at < now.size(); ++at) {
            const auto i = now[at];
            reread[i] = std::move(reading[at]);
            bool more = false;
            for (const auto& macro : reread[i].graph->unexpanded) {
                const bool counts = macros.contains(macro) ||
                                    joining.contains(LeftOut::hash(macro)) ||
                                    (makers.contains(reread[i].uri) && defined.contains(macro));
                if (!counts || !calls[i].insert(macro).second)
                    continue;
                if (round == kMaxRounds)
                    return "`" + name + "` can also be used in " +
                           path_from_file_uri(reread[i].uri) + ", by way of the macro `" + macro +
                           "`" + (outside_uris.contains(reread[i].uri) ? add_it : "; not renaming it");
                more = true;
            }
            if (more)
                next.push_back(i);
        }
        now = std::move(next);
    }
    for (size_t i = 0; i < reread.size(); ++i)
        (i < reread_at.size() ? files[reread_at[i]] : outside[i - reread_at.size()]) = reread[i];
    files.insert(files.end(), outside.begin(), outside.end());

    for (const auto& [wanted_name, found_before] : changed) {
        const auto word = LeftOut::hash(wanted_name);
        std::vector<Unread> unread;
        for (const auto& file : left.files)
            if (file.graph && file.writes(word))
                unread.push_back({file.uri, {}, {}, true, nullptr,
                                  std::ranges::find(outside, file.uri, &names::File::uri)->graph,
                                  {}});
        std::mutex defining;
        MacroDefinitions definitions(files, states, all_extra);
        in_parallel(unread.size(), [&](size_t i) {
            read_again(
                unread[i], wanted_name,
                [&](const std::string& of, const std::string& text) { return make_state(of, text); },
                [&](names::File file) {
                    const std::lock_guard<std::mutex> one_at_a_time(defining);
                    definitions.find({&file});
                    return definitions.of(file);
                });
        });
        auto all = files;
        for (auto& each : unread)
            std::ranges::move(each.again, std::back_inserter(all));
        ProjectNames names(std::move(all), *target->names);
        const auto& project = names.project;

        auto meant = LeftOut::same_in(project, known, found_before->family);
        ProjectFilter filter(names.inputs, project);
        for (const auto& [uri, of] : target->outside)
            filter.add(uri, of);
        add_twins(meant, wanted_name, project, filter);
        const auto found = names.resolver.references(meant);

        using Place = std::tuple<std::string_view, int, int>;
        const auto place_of = [](const names::Project& in, const auto& each) -> Place {
            const auto& file = in.file(each.shard);
            if (each.use)
                return {file.uri, each.use->line, each.use->col};
            if constexpr (requires { each.decl; })
                return {file.graph->files[each.decl->file], each.decl->line, each.decl->col};
            return {file.uri, 0, 0};
        };
        std::set<Place> before; // of what is indexed, settled
        for (const auto& each : found_before->places)
            before.insert(place_of(known, each));
        for (const auto& each : found_before->doubts)
            before.insert(place_of(known, each));
        const auto through = ", by way of a file that is not indexed; not renaming it.  Add the "
                             "files under the project's folder that it needs to the project";
        for (const bool in_outside : {true, false})
            for (const auto& each : found.places) {
                const auto at = place_of(project, each);
                const auto& [uri, line, col] = at;
                if (outside_uris.contains(uri) == in_outside && !before.contains(at) &&
                    filter.admits(uri, projects))
                    return "`" + wanted_name + "` is also " + (each.use ? "used" : "declared") +
                           " at " + place(uri, line) + (in_outside ? add_it : through);
            }
        const Seen seen(project, found.family);
        const auto cannot_tell = [&](std::string_view uri, int line, const std::string& why) {
            return "cannot tell whose `" + wanted_name + "` is used at " + place(uri, line) +
                   " (" + why + ")" + (outside_uris.contains(uri) ? add_it : through);
        };
        for (const auto& each : found.doubts)
            if (const auto& uri = project.file(each.shard).uri;
                !before.contains(place_of(project, each)) && filter.admits(uri, projects) &&
                (!each.use || seen.from(uri, *each.use)))
                return cannot_tell(uri, each.use ? each.use->line : 1, each.why);
        // `x.name` where nothing declares `x`.  In a class, what it extends has it,
        // and that is of a library; for a macro that is given the class see
        // find_references().  Elsewhere the file goes into another, which can have it.
        std::set<std::string> owners;
        for (const auto& ref : found.family) {
            const auto scope = project.whole({ref.shard, project.decl(ref).scope});
            if (const auto owner = project.graph(scope.shard).text(project.scope(scope).name);
                !owner.empty())
                owners.emplace(owner);
        }
        const auto inherits = [](const names::Graph& graph, names::Id scope) {
            for (; scope != names::kNone; scope = graph.scopes[scope].parent)
                if (graph.scopes[scope].kind == names::ScopeKind::Class &&
                    graph.scopes[scope].base != names::kNone)
                    return true;
            return false;
        };
        for (const auto& each : found.undeclared) {
            const auto& file = project.file(each.shard);
            if (!outside_uris.contains(file.uri) || !filter.admits(file.uri, projects))
                continue;
            const auto text = read_file_text_optional(path_from_file_uri(file.uri));
            if (!inherits(project.graph(each.shard), each.use->scope) || !text ||
                std::ranges::any_of(owners, [&](const auto& owner) {
                    return !names::unread_names(*text, *file.graph, owner).empty();
                }))
                return cannot_tell(file.uri, each.use->line,
                                   "no file declares what stands before it");
        }
        if (const auto at = LeftOut::if_included(
                names, found, outside_uris, [&](const names::File& file, const names::Use& use) {
                    return !before.contains(Place(file.uri, use.line, use.col)) &&
                           filter.admits(file.uri, projects);
                }))
            return cannot_tell(at->first, at->second, "nothing says where this file goes");
        for (const auto& each : unread) {
            if (!filter.admits(each.uri, projects))
                continue;
            const auto at = std::ranges::find_if(
                each.left, [&](const auto& at) { return seen.from(each.uri, at); });
            if (each.failed || at != each.left.end())
                return cannot_tell(each.uri, each.failed ? 1 : at->line,
                                   "this part of the file cannot be read");
        }
        for (const auto& file : outside)
            if (filter.admits(file.uri, projects) &&
                can_write(file, seen, wanted_name, project, names.resolver))
                return cannot_tell(file.uri, 1, "it cannot be read with its macros");
    }
    return {};
}

std::string Analyzer::clash(const RenameTarget* target, const std::string& name,
                            const std::string& new_name) {
    if (!target || name == new_name)
        return {};
    const std::lock_guard<std::mutex> one_at_a_time(target->names->mutex);
    auto found = target->names->resolver.clash(target->found, new_name);
    for (const auto& each : target->made) {
        if (found)
            break;
        if (each.found.family.empty())
            continue;
        auto made = each.name;
        for (const auto offset : each.offsets | std::views::reverse)
            made.replace(offset, name.size(), new_name);
        found = target->names->resolver.clash(each.found, made);
    }
    if (!found)
        return {};
    return found->why + " at " +
           path_from_file_uri(std::string(target->names->project.file(found->shard).uri)) + ":" +
           std::to_string(found->line) + "; not renaming `" + name + "` to it";
}
