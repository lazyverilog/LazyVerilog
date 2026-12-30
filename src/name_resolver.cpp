#include "name_resolver.hpp"

#include "syntax_index.hpp"

#include <algorithm>
#include <array>

namespace names {

// ── the project ─────────────────────────────────────────────────────────────

std::pair<bool, PathProximityScore> File::nearness(const File& other) const {
    const bool together = std::ranges::any_of(
        projects, [&](std::string_view project) { return other.is_of(project); });
    return {together, path_proximity_score(uri, other.uri)};
}

bool File::is_of(std::string_view project) const {
    return std::ranges::binary_search(projects, project);
}

void hand_down_projects(std::vector<File>& files) {
    std::unordered_map<std::string_view, std::vector<size_t>> by_uri;
    std::vector<size_t> todo;
    for (size_t i = 0; i < files.size(); ++i) {
        by_uri[files[i].uri].push_back(i);
        if (!files[i].projects.empty())
            todo.push_back(i);
    }
    while (!todo.empty()) {
        const auto& from = files[todo.back()];
        todo.pop_back();
        for (const auto& include : from.graph->includes)
            if (const auto it = by_uri.find(from.graph->files[include.file]); it != by_uri.end())
                for (const auto to : it->second) {
                    auto& theirs = files[to].projects;
                    if (std::ranges::includes(theirs, from.projects))
                        continue;
                    std::vector<std::string_view> all;
                    std::ranges::set_union(theirs, from.projects, std::back_inserter(all));
                    theirs = std::move(all);
                    todo.push_back(to);
                }
    }
}

Project::Project(std::vector<File> files) : files_(std::move(files)) {
    std::unordered_map<std::string_view, std::vector<uint32_t>> by_uri;
    std::vector<bool> included(files_.size(), false);
    for (uint32_t i = 0; i < files_.size(); ++i)
        by_uri[files_[i].uri].push_back(i);
    for (const auto& file : files_)
        for (const auto& include : file.graph->includes)
            if (const auto& uri = file.graph->files[include.file]; uri != file.uri)
                if (const auto it = by_uri.find(uri); it != by_uri.end())
                    for (const auto i : it->second)
                        included[i] = true;

    // What a file means that opens a scope for another one, or goes on in one, is a
    // matter of the text it is read in, and so of a file that `include`s it.
    std::vector<bool> by_text(files_.size(), false);
    std::unordered_map<std::string_view, std::vector<uint32_t>> includers;
    std::vector<uint32_t> todo;
    const auto add = [&](uint32_t file) {
        if (!by_text[file])
            todo.push_back(file);
        by_text[file] = true;
    };
    for (uint32_t i = 0; i < files_.size(); ++i) {
        const auto& graph = *files_[i].graph;
        for (const auto& include : graph.includes)
            includers[graph.files[include.file]].push_back(i);
        for (const auto& opener : graph.goes_on) {
            add(i);
            if (const auto it = by_uri.find(graph.files[opener.file]); it != by_uri.end())
                std::ranges::for_each(it->second, add);
        }
    }
    while (!todo.empty()) {
        const auto it = includers.find(files_[todo.back()].uri);
        todo.pop_back();
        if (it != includers.end())
            std::ranges::for_each(it->second, add);
    }

    std::map<std::tuple<uint32_t, ScopeRef, uint32_t>, uint32_t> placed;
    std::vector<bool> has_shard(files_.size(), false);
    // @p from: the shards on the way, whose files an `include` cannot name again.
    const auto place = [&](const auto& self, uint32_t file, ScopeRef in, uint32_t top,
                           std::vector<uint32_t>& from) -> void {
        if (std::ranges::count(from, file, [&](uint32_t each) { return shards_[each].file; }) != 0)
            return;
        const auto text = by_text[file] ? top : kNone;
        const auto shard = uint32_t(shards_.size());
        if (const auto [it, added] = placed.try_emplace({file, in, text}, shard); !added) {
            shards_[it->second].repeated = true;
            return;
        }
        has_shard[file] = true;
        shards_.push_back({file, in.shard, in.scope, text, from.empty() ? kNone : from.back()});
        from.push_back(shard);
        const auto& graph = *files_[file].graph;
        for (const auto& include : graph.includes)
            if (const auto it = by_uri.find(graph.files[include.file]); it != by_uri.end())
                for (const auto child : it->second)
                    self(self, child, include.scope == 0 ? in : ScopeRef{shard, include.scope}, top,
                         from);
        from.pop_back();
    };
    std::vector<uint32_t> from;
    for (const bool top : {true, false}) // files that `include` each other last
        for (uint32_t i = 0; i < files_.size(); ++i)
            if (top ? !included[i] : !has_shard[i])
                place(place, i, {}, uint32_t(shards_.size()), from);

    for (uint32_t i = 0; i < shards_.size(); ++i) {
        by_uri_[file(i).uri].push_back(i);
        const auto& graph = this->graph(i);
        const auto& shard = shards_[i];
        if (shard.scope != kNone) {
            auto& parts = parts_[{shard.by, shard.scope}];
            if (parts.empty())
                parts.push_back({shard.by, shard.scope});
            parts.push_back({i, 0});
        }
    }
    link_split_scopes();
    for (uint32_t i = 0; i < shards_.size(); ++i) {
        const auto& graph = this->graph(i);
        std::vector<bool> outside(graph.scopes.size(), false);
        outside[0] = whole({i, 0}).scope == 0;
        for (const auto& each : graph.goes_on)
            outside[each.scope] =
                opened_.contains({i, each.scope}) && whole({i, each.scope}).scope == 0;
        std::vector all{&outside_[kNone]};
        if (const auto text = this->text(i); text != kNone)
            all.push_back(&outside_[text]);
        for (auto* each : all) {
            if (outside[0] && !graph.imports.empty() && graph.imports.front().scope == 0)
                each->imports.push_back(i);
            for (uint32_t d = 0; d < graph.decls.size(); ++d)
                if (outside[graph.decls[d].scope])
                    each->decls[graph.text(graph.decls[d].name)].push_back({i, d});
        }
        for (const auto& decl : graph.decls)
            if (outside[decl.scope] && decl.kind == DeclKind::Interface && decl.inner != kNone)
                interfaces_.push_back({i, decl.inner});
    }
    for (auto& [text, each] : outside_)
        for (auto& [name, decls] : each.decls)
            prefer_first_reading(decls);
}

void Project::prefer_first_reading(std::vector<DeclRef>& decls) const {
    const auto again = [&](DeclRef ref) { return file(ref.shard).again; };
    if (!std::ranges::all_of(decls, again))
        std::erase_if(decls, again);
}

std::span<const uint32_t> Project::shards_of(std::string_view uri) const {
    const auto it = by_uri_.find(uri);
    return it == by_uri_.end() ? std::span<const uint32_t>{} : std::span(it->second);
}

bool Project::read_again(uint32_t shard) const {
    if (const auto text = this->text(shard); text != kNone && file(text).again)
        return true;
    while (!file(shard).again && shards_[shard].scope != kNone)
        shard = shards_[shard].by;
    return file(shard).again;
}

bool Project::behind_a_branch(ScopeRef ref) const {
    if (in_branch_.empty() || !ref)
        return false;
    while (ref.scope == 0 && shards_[ref.shard].scope != kNone)
        ref = {shards_[ref.shard].by, shards_[ref.shard].scope};
    return in_branch_.contains(ref);
}

ScopeRef Project::whole(ScopeRef ref) const {
    for (;;) {
        if (ref.scope == 0 && shards_[ref.shard].scope != kNone) {
            ref = {shards_[ref.shard].by, shards_[ref.shard].scope};
        } else if (!opened_.empty() && ref.scope != 0 && ref &&
                   scope(ref).kind == ScopeKind::Elsewhere) {
            const auto it = opened_.find(ref);
            if (it == opened_.end())
                return ref;
            ref = it->second;
        } else {
            return ref;
        }
    }
}

uint32_t Project::root(uint32_t shard) const {
    while (shards_[shard].scope != kNone)
        shard = shards_[shard].by;
    return shard;
}

bool Project::one_reading(uint32_t opener, uint32_t shard) const {
    while (opener != kNone && !shards_[opener].repeated)
        opener = shards_[opener].includer;
    while (shard != kNone && shard != opener)
        shard = shards_[shard].includer;
    return shard == opener;
}

uint32_t Project::text(uint32_t shard) const { return shards_[root(shard)].text; }

/// Finds for each scope Elsewhere the one that its file opens: the scope of the same name
/// in the same place.
void Project::link_split_scopes() {
    if (std::ranges::all_of(files_, [](const File& file) { return file.graph->goes_on.empty(); }))
        return;
    // What goes on behind a file is not known if it did not leave the same scopes open wherever
    // it was read, because of a macro or of an edit since.  A second reading does not count: it
    // takes other branches.
    std::map<std::string_view, std::string_view> leaves;
    std::set<std::string_view> unsure;
    const auto left = [&](std::string_view uri, std::string_view scopes) {
        if (leaves.try_emplace(uri, scopes).first->second != scopes)
            unsure.insert(uri);
    };
    for (const auto& file : files_) {
        if (file.again)
            continue;
        const auto& graph = *file.graph;
        left(file.uri, graph.text(graph.leaves));
        for (const auto& include : graph.includes)
            left(graph.files[include.file], graph.text(include.leaves));
    }
    std::vector<bool> outdated(files_.size(), false);
    for (uint32_t i = 0; i < files_.size(); ++i)
        outdated[i] = std::ranges::any_of(files_[i].graph->includes, [&](const Included& include) {
            return unsure.contains(files_[i].graph->files[include.file]);
        });
    std::set<ScopeRef> asked;
    const auto name_of = [&](ScopeRef ref) { return graph(ref.shard).text(scope(ref).name); };
    // As whole(), once those on the way are linked.  None: not known.
    const auto find = [&](const auto& self, ScopeRef ref) -> ScopeRef {
        ref = whole(ref);
        if (scope(ref).kind != ScopeKind::Elsewhere)
            return ref;
        if (!asked.insert(ref).second)
            return {};
        const auto& graph = this->graph(ref.shard);
        const auto& here = scope(ref);
        const auto opener = std::ranges::find(graph.goes_on, ref.scope, &Opened::scope);
        if (opener == graph.goes_on.end())
            return {};
        for (auto shard = ref.shard; shard != kNone; shard = shards_[shard].includer)
            if (outdated[shards_[shard].file])
                return {};
        const std::string_view uri = graph.files[opener->file];
        ScopeRef found;
        if (name_of(ref).empty()) { // the unit, whatever is around this file
            found = {root(ref.shard), 0};
        } else if (here.parent == kNone) { // around what is around this file
            for (auto at = self(self, {ref.shard, 0}); at && scope(at).parent != kNone;) {
                at = self(self, {at.shard, scope(at).parent});
                if (at && name_of(at) == name_of(ref) && file(at.shard).uri == uri) {
                    found = at;
                    break;
                }
            }
        } else if (const auto around = self(self, {ref.shard, here.parent}); around) {
            for (const bool again : {false, true}) {
                if (found)
                    break;
                for (const auto shard : shards_of(uri)) {
                    const auto& theirs = this->graph(shard);
                    const auto name = theirs.find(name_of(ref));
                    if (file(shard).again != again || name == kNone ||
                        text(shard) != text(ref.shard))
                        continue;
                    for (Id id = 1; id < theirs.scopes.size(); ++id) {
                        const auto& each = theirs.scopes[id];
                        if (each.name != name || each.kind == ScopeKind::Elsewhere ||
                            each.parent == kNone)
                            continue;
                        const auto in = self(self, {shard, each.parent});
                        if (!in || (in != around && (in.scope != 0 || around.scope != 0)))
                            continue;
                        // More than one: which it is, is not known.
                        if (found || !one_reading(shard, ref.shard))
                            return {};
                        found = {shard, id};
                    }
                }
            }
        }
        if (!found)
            return {};
        opened_.emplace(ref, found);
        if (opener->in_branch)
            in_branch_.insert(ref);
        // What stands in a part stands in the whole.
        auto parts = parts_.contains(ref) ? std::move(parts_[ref]) : std::vector{ref};
        parts_.erase(ref);
        auto& all = parts_[found];
        if (all.empty())
            all.push_back(found);
        all.insert(all.end(), parts.begin(), parts.end());
        return found;
    };
    for (uint32_t i = 0; i < shards_.size(); ++i)
        for (const auto& each : graph(i).goes_on)
            find(find, {i, each.scope});
}

Project::Parts Project::parts(ScopeRef scope) const {
    const auto it = parts_.find(scope);
    return {scope, it == parts_.end() ? std::span<const ScopeRef>{} : std::span(it->second)};
}

Project::Reach Project::reach(DeclRef ref) const {
    const auto at = whole({ref.shard, decl(ref).scope});
    const auto kind = scope(at).kind;
    if (kind == ScopeKind::Block && graph(at.shard).text(scope(at).name).starts_with('#'))
        return Reach::Never;
    if (kind == ScopeKind::Block || kind == ScopeKind::Subroutine)
        return Reach::Dotted;
    switch (kind) {
    case ScopeKind::Struct:
        return Reach::Member;
    case ScopeKind::Module:
    case ScopeKind::Interface:
    case ScopeKind::Generate:
        return Reach::Bound;
    case ScopeKind::Class:
        return Reach::Inherited;
    default:
        return Reach::Anywhere;
    }
}

const Project::Outside* Project::outside(uint32_t text) const {
    const auto it = outside_.find(text);
    return it == outside_.end() ? nullptr : &it->second;
}

std::span<const DeclRef> Project::unit(std::string_view name, uint32_t text) const {
    const auto* all = outside(text);
    if (!all)
        return {};
    const auto it = all->decls.find(name);
    return it == all->decls.end() ? std::span<const DeclRef>{} : std::span(it->second);
}

std::span<const uint32_t> Project::unit_imports(uint32_t text) const {
    const auto* all = outside(text);
    return all ? std::span<const uint32_t>(all->imports) : std::span<const uint32_t>{};
}

// ── lookup ──────────────────────────────────────────────────────────────────

namespace {

constexpr int kMaxDepth = 200;
/// Classes one inherits from: `class a #(type T) extends b #(a #(T))` and
/// `class b #(type T) extends a #(b #(T))` never end.
constexpr size_t kMaxClasses = 500;

bool is_type(DeclKind kind) {
    switch (kind) {
    case DeclKind::Module:
    case DeclKind::Interface:
    case DeclKind::Package:
    case DeclKind::Class:
    case DeclKind::Typedef:
    case DeclKind::ForwardTypedef:
    case DeclKind::TypeParameter:
    case DeclKind::Covergroup:
        return true;
    default:
        return false;
    }
}

/// Methods every array, queue or associative array has, and its iterator.
bool is_array_method(std::string_view name) {
    return name == "index" || std::ranges::find(array_methods(), name) != array_methods().end();
}

/// Methods of a string, an enum, an event.
bool is_value_method(std::string_view name) {
    static constexpr std::array methods{"len",     "putc",     "getc",    "toupper", "tolower",
                                        "compare", "icompare", "substr",  "atoi",    "atohex",
                                        "atooct",  "atobin",   "atoreal", "itoa",    "hextoa",
                                        "octtoa",  "bintoa",   "realtoa", "first",   "last",
                                        "next",    "prev",     "num",     "name",    "triggered"};
    return std::ranges::find(methods, name) != methods.end();
}

/// Methods and members every object, covergroup or coverpoint has.
bool is_object_method(std::string_view name) {
    static constexpr std::array methods{"new",
                                        "randomize",
                                        "pre_randomize",
                                        "post_randomize",
                                        "srandom",
                                        "get_randstate",
                                        "set_randstate",
                                        "rand_mode",
                                        "constraint_mode",
                                        "option",
                                        "type_option",
                                        "sample",
                                        "get_coverage",
                                        "get_inst_coverage",
                                        "set_inst_name",
                                        "start",
                                        "stop",
                                        "triggered",
                                        "matched"};
    return std::ranges::find(methods, name) != methods.end();
}

struct Deeper {
    int& depth;
    explicit Deeper(int& depth) : depth(depth) { ++depth; }
    ~Deeper() { --depth; }
    bool too_deep() const { return depth > kMaxDepth; }
};

} // namespace

std::span<const std::string_view> array_methods() {
    static constexpr std::array<std::string_view, 33> methods{"size", "num", "delete", "exists", "first", "last", "next", "prev", "insert", "pop_front", "pop_back", "push_front", "push_back", "find", "find_index", "find_first", "find_first_index", "find_last", "find_last_index", "min", "max", "unique", "unique_index", "reverse", "sort", "rsort", "shuffle", "sum", "product", "and", "or", "xor", "map"};
    return methods;
}

Resolver::EnvPtr Resolver::env_of(ScopeRef cls, EnvPtr env) {
    while (env && env->cls != cls)
        env = env->outer;
    return env;
}

Resolver::EnvPtr Resolver::around(ScopeRef scope, EnvPtr env) const {
    for (; env && scope; scope = parent(scope))
        if (const auto kind = project_.scope(scope).kind;
            kind == ScopeKind::Class || kind == ScopeKind::Module || kind == ScopeKind::Interface)
            if (const auto own = env_of(scope, env))
                return own;
    return nullptr;
}

Resolver::EnvPtr Resolver::env(ScopeRef cls, EnvPtr outer, Id args, const Context& at) {
    Env env{cls, around(parent(cls), outer), args, {}};
    if (args != kNone)
        env.at = {at.shard, at.scope, around(opening({at.shard, at.scope}), at.env),
                  0,        0,        at.header};
    return &*envs_.insert(env).first;
}

/// @p before: a local variable is seen from its declaration on.
Resolver::Found Resolver::declared(ScopeRef scope, std::string_view name, bool type_only,
                                   const Context* before) const {
    Found found;
    for (const auto& part : project_.parts(scope)) {
        const auto& graph = project_.graph(part.shard);
        const auto id = graph.find(name);
        if (id == kNone)
            continue;
        const auto [first, last] = graph.declared(part.scope, id);
        for (const auto* decl = first; decl != last; ++decl) {
            if (type_only && !is_type(decl->kind))
                continue;
            if (before && before->line > 0 && before->shard == part.shard &&
                decl->kind == DeclKind::Local && decl->macro == kNone &&
                std::pair{before->line, before->col} < std::pair{decl->line, decl->col})
                continue;
            found.decls.push_back({part.shard, uint32_t(decl - graph.decls.data())});
        }
    }
    project_.prefer_first_reading(found.decls);
    if (!found.decls.empty())
        found.kind = Meaning::Found;
    return found;
}

Resolver::Found Resolver::in_package(std::string_view package, std::string_view name,
                                     bool type_only, const Context& at, std::set<ScopeRef>& seen) {
    const auto unit = in_unit(at, package, true);
    // Which of several packages it is depends on the project: so does the answer.
    Found either;
    for (const auto& decl : unit.decls) {
        if (unit.kind == Meaning::Found && either.kind != Meaning::Foreign)
            break;
        const auto take = [&](Found found) {
            if (unit.kind == Meaning::Found)
                either = std::move(found);
            else if (found.kind != Meaning::Foreign) {
                either.kind = Meaning::Unknown;
                either.why = unit.why;
                either.decls.insert(either.decls.end(), found.decls.begin(), found.decls.end());
            }
        };
        if (project_.decl(decl).kind != DeclKind::Package)
            continue;
        const auto scope = opening({decl.shard, project_.decl(decl).inner});
        if (!seen.insert(scope).second)
            continue;
        if (auto found = declared(scope, name, type_only, nullptr); found.kind == Meaning::Found) {
            take(std::move(found));
            continue;
        }
        // `export q::*;`
        const auto exported = [&]() -> Found {
            for (const auto& part : project_.parts(scope)) {
                const auto& graph = project_.graph(part.shard);
                const auto [first, last] = graph.imported(part.scope);
                for (const auto* import = first; import != last; ++import)
                    if (const bool all = import->package == kNone;
                        import->exported &&
                        (all || import->item == kNone || graph.text(import->item) == name))
                        for (const auto* from = all ? first : import;
                             from != (all ? last : import + 1); ++from)
                            if (from->package != kNone &&
                                (from->item == kNone || graph.text(from->item) == name))
                                if (auto found = in_package(graph.text(from->package), name,
                                                            type_only, at, seen);
                                    found.kind != Meaning::Foreign)
                                    return found;
            }
            return {};
        };
        take(exported());
    }
    return either;
}

Resolver::Found Resolver::imported(ScopeRef scope, std::string_view name, bool type_only,
                                   const Context& at) {
    for (const bool wildcard : {false, true}) {
        Found first_found;
        for (const auto& part : project_.parts(scope)) {
            const auto& graph = project_.graph(part.shard);
            const auto [first, last] = graph.imported(part.scope);
            for (const auto* import = first; import != last; ++import) {
                if (import->exported || (import->item == kNone) != wildcard ||
                    (!wildcard && graph.text(import->item) != name))
                    continue;
                if (at.line > 0 && at.shard == part.shard &&
                    std::pair{at.line, at.col} < std::pair{import->line, import->col})
                    continue;
                std::set<ScopeRef> seen;
                auto found = in_package(graph.text(import->package), name, type_only, at, seen);
                if (found.kind == Meaning::Foreign)
                    continue;
                if (!wildcard || found.kind == Meaning::Unknown)
                    return found;
                if (first_found.kind == Meaning::Foreign) {
                    first_found = std::move(found);
                } else if (std::ranges::find_first_of(found.decls, first_found.decls) ==
                           found.decls.end()) { // LRM 26.3: neither is imported
                    std::ranges::copy(found.decls, std::back_inserter(first_found.decls));
                    first_found.kind = Meaning::Unknown;
                    first_found.why =
                        "two packages imported with `*` have a `" + std::string(name) + "` each";
                }
            }
        }
        if (first_found.kind != Meaning::Foreign)
            return first_found;
    }
    return {};
}

Resolver::Found Resolver::unit_imported(std::span<const uint32_t> shards, std::string_view name,
                                        bool type_only) {
    for (const auto shard : shards)
        if (auto found = imported({shard, 0}, name, type_only, {shard, 0});
            found.kind != Meaning::Foreign)
            return found;
    return {};
}

/// What the text at hand has, or the nearest file's, as go-to-definition ranks same-named
/// modules, in each project the file at hand is of: Unknown where they do not agree.
Resolver::Found Resolver::in_unit(const Context& at, std::string_view name, bool type_only) const {
    Found found;
    const auto fits = [&](const DeclRef& decl) {
        return !type_only || is_type(project_.decl(decl).kind);
    };
    auto unit = project_.unit(name, project_.text(at.shard));
    if (std::ranges::none_of(unit, fits))
        unit = project_.unit(name);
    const auto& here = project_.file(project_.whole({at.shard, 0}).shard);
    // The nearest one, or kNone: each text that has it can have its own of it.
    const auto file_of = [&](const DeclRef& decl) { return project_.shards()[decl.shard].file; };
    const auto nearest = [&](std::optional<std::string_view> project) {
        if (unit.size() == 1)
            return fits(unit.front()) ? file_of(unit.front()) : kNone;
        std::optional<std::tuple<bool, bool, PathProximityScore>> best;
        uint32_t from = kNone;
        for (const auto& decl : unit) {
            if (file_of(decl) == from || !fits(decl))
                continue;
            const auto& there = project_.file(decl.shard);
            const std::tuple score{decl.shard == at.shard, project && there.is_of(*project),
                                   path_proximity_score(here.uri, there.uri)};
            if (!best || score > *best) {
                best = score;
                from = file_of(decl);
            }
        }
        return from;
    };
    std::vector<uint32_t> files;
    if (here.projects.size() < 2 || unit.size() < 2)
        files.push_back(
            nearest(here.projects.empty() ? std::nullopt : std::optional(here.projects.front())));
    else
        for (const auto project : here.projects)
            if (const auto file = nearest(project); std::ranges::count(files, file) == 0)
                files.push_back(file);
    for (const auto& decl : unit)
        if (std::ranges::count(files, file_of(decl)) != 0 && fits(decl))
            found.decls.push_back(decl);
    if (files.size() > 1) {
        found.kind = Meaning::Unknown;
        found.why = "the projects that have the file have a `" + std::string(name) + "` each";
        return found;
    }
    // `typedef class c;` here and the class there.
    if (std::ranges::all_of(found.decls, [&](const DeclRef& decl) {
            return project_.decl(decl).kind == DeclKind::ForwardTypedef;
        }))
        for (const auto& decl : project_.unit(name))
            if (project_.decl(decl).kind != DeclKind::ForwardTypedef)
                found.decls.push_back(decl);
    if (!found.decls.empty())
        found.kind = Meaning::Found;
    return found;
}

/// Of what stands behind a head that is in a branch, see Opened::in_branch.
constexpr const char* kOtherHead = "the scope it is in has its head in a branch of a conditional";

Resolver::Found Resolver::lookup(const Context& at, std::string_view name, bool type_only,
                                 bool skip_with) {
    const Deeper deeper(depth_);
    if (deeper.too_deep())
        return {Meaning::Unknown, {}, {}, "it is nested too deeply"};
    // What a type parameter's types have, when not each of them has it.
    std::vector<DeclRef> maybe;
    // An unknown type can have the name; an answer further out is a guess then,
    // but one of these if it is known what the type can have.
    std::string doubt;
    bool any = false;
    // A class outside the project can declare it, and is given these.
    std::vector<Type> given;
    bool in_point = false;
    Found found;
    const auto depends = [&](DeclRef decl) {
        return !project_.behind_a_branch({decl.shard, project_.decl(decl).scope});
    };
    ScopeRef part{at.shard, at.scope};
    for (auto scope = opening(part); scope; part = this->around(scope), scope = opening(part)) {
        const auto& here = project_.scope(scope);
        const Context around{
            scope.shard, here.parent == kNone ? 0 : here.parent, {}, at.line, at.col};
        if (here.kind == ScopeKind::Elsewhere) {
            found = {
                Meaning::Unknown, {}, {}, "which scope of another file goes on there is not known"};
        } else if (here.kind == ScopeKind::With) {
            if (skip_with)
                continue;
            const auto object = value(around, here.base);
            found = member(object, name, type_only);
        } else if (here.kind == ScopeKind::Bind) {
            found = member(value(around, here.base), name, type_only);
        } else if (here.kind == ScopeKind::Class) {
            // Inherited members come before what is around the class.
            if (at.header && scope == opening({at.shard, at.scope})) {
                found = declared(scope, name, type_only, nullptr);
                found.env = env_of(scope, at.env);
            } else
                found =
                    member({Type::Class, scope, 0, env_of(scope, at.env), {}, {}}, name, type_only);
        } else if (scope.scope == 0) {
            found = declared(scope, name, type_only, nullptr);
            if (found.kind == Meaning::Foreign)
                found = imported(scope, name, type_only, at);
            if (found.kind == Meaning::Foreign)
                found = in_unit(at, name, type_only);
            // Files compiled together share what one of them imports.
            if (const auto text = project_.text(at.shard);
                found.kind == Meaning::Foreign && text != kNone)
                found = unit_imported(project_.unit_imports(text), name, type_only);
            if (found.kind == Meaning::Foreign) {
                const auto [it, added] = unit_imported_.try_emplace({std::string(name), type_only});
                if (added)
                    it->second = unit_imported(project_.unit_imports(), name, type_only);
                found = it->second;
            }
        } else {
            if (here.kind == ScopeKind::Covergroup)
                // `sample(int x)` names what the coverpoints see.
                for (const auto& sample : declared(scope, "sample", false, nullptr).decls)
                    if (const auto inner = project_.decl(sample).inner; inner != kNone)
                        found = declared({sample.shard, inner}, name, type_only, nullptr);
            if (found.kind != Meaning::Found)
                found = declared(scope, name, type_only, &at);
            // A point or a bin is no value within a coverpoint.
            in_point |= here.kind == ScopeKind::Coverpoint;
            if (in_point && found.kind == Meaning::Found &&
                project_.decl(found.decls.front()).kind == DeclKind::Coverpoint)
                found = {};
            if (found.kind != Meaning::Found)
                found = imported(scope, name, type_only, at);
            if (found.kind != Meaning::Found && here.kind == ScopeKind::Modport)
                found = {};
            if (found.kind == Meaning::Foreign && here.kind == ScopeKind::Subroutine &&
                here.base != kNone) {
                // The body `C::f` is in the class, wherever it stands.
                const auto cls = type(around, here.base);
                if (cls.kind == Type::Class) {
                    found = lookup({cls.scope.shard, cls.scope.scope, {}, 0, 0}, name, type_only);
                    if (found.kind != Meaning::Foreign)
                        break;
                } else if (cls.kind == Type::Unknown) {
                    found = {Meaning::Unknown, {}, {}, cls.why};
                }
            }
        }
        if (project_.behind_a_branch(part) &&
            (found.kind != Meaning::Found || std::ranges::any_of(found.decls, depends)))
            found = {Meaning::Unknown, {}, {}, kOtherHead};
        given.insert(given.end(), found.given.begin(), found.given.end());
        if (found.kind == Meaning::Unknown) {
            doubt = found.why;
            any |= found.decls.empty();
            maybe.insert(maybe.end(), found.decls.begin(), found.decls.end());
        } else if (found.maybe)
            maybe.insert(maybe.end(), found.decls.begin(), found.decls.end());
        else if (found.kind == Meaning::Found)
            break;
        found = {};
    }
    if (!doubt.empty()) {
        maybe.insert(maybe.end(), found.decls.begin(), found.decls.end());
        return {Meaning::Unknown, any ? std::vector<DeclRef>{} : std::move(maybe), {}, doubt};
    }
    if (!maybe.empty()) {
        found.kind = Meaning::Found;
        found.decls.insert(found.decls.end(), maybe.begin(), maybe.end());
    }
    if (found.kind == Meaning::Foreign)
        if (auto elsewhere = packaged(name); elsewhere.kind == Meaning::Found)
            return elsewhere;
    if (found.kind == Meaning::Foreign)
        found.given = std::move(given);
    return found;
}

Resolver::Found Resolver::packaged(std::string_view name) {
    if (purpose_ != For::Display)
        return {};
    const auto [it, added] = packaged_.try_emplace(std::string(name));
    if (!added)
        return it->second;
    Found found;
    std::set<ScopeRef> packages;
    std::set<std::pair<uint32_t, uint32_t>> written;
    for (uint32_t i = 0; i < project_.shards().size(); ++i) {
        const auto& graph = project_.graph(i);
        const auto [first, last] = graph.declared(graph.find(name));
        for (const auto* decl = first; decl != last; ++decl) {
            const auto scope = project_.whole({i, decl->scope});
            if (!is_type(decl->kind) || project_.scope(scope).kind != ScopeKind::Package)
                continue;
            // A file two packages `include` is one class all the same.
            const auto at = uint32_t(decl - graph.decls.data());
            if (!written.emplace(project_.shards()[i].file, at).second)
                continue;
            packages.insert(scope);
            found.decls.push_back({i, at});
        }
    }
    project_.prefer_first_reading(found.decls);
    if (packages.size() == 1)
        found.kind = Meaning::Found;
    else
        found.decls.clear();
    return it->second = found;
}

// ── types ───────────────────────────────────────────────────────────────────

Resolver::Type Resolver::base_of(const Type& cls) {
    const std::pair key{cls.scope, cls.env};
    if (const auto it = bases_.find(key); it != bases_.end())
        return it->second;
    // `class a extends b::t` and `class b extends a`.
    if (!working_.insert(key).second) {
        asked_again_.insert(key);
        return {Type::Unknown, {}, 0, {}, "a class inherits from itself", {}};
    }
    auto base = find_base(cls);
    working_.erase(key);
    asked_again_.erase(key);
    if (asked_again_.empty())
        bases_[key] = base;
    return base;
}

Resolver::Type Resolver::find_base(const Type& cls) {
    const auto& scope = project_.scope(cls.scope);
    if (scope.base == kNone)
        return {Type::Builtin, {}, 0, {}, {}, {}};
    // Its own parameters come first; what it inherits cannot be asked, or this
    // would not end.
    const auto& graph = project_.graph(cls.scope.shard);
    const Context outside{cls.scope.shard, scope.parent, cls.env, 0, 0};
    const Context inside{cls.scope.shard, cls.scope.scope, cls.env, 0, 0, true};
    auto id = scope.base;
    auto args = kNone;
    if (graph.exprs[id].kind == ExprKind::Specialize) {
        args = graph.exprs[id].args;
        id = graph.exprs[id].base;
    }
    Type base;
    const auto own = graph.exprs[id].kind == ExprKind::TypeName
                         ? declared(cls.scope, graph.text(graph.exprs[id].name), true, nullptr)
                         : Found{};
    base = own.kind == Meaning::Found ? named_type(own.decls.front(), cls.env) : type(outside, id);
    return args == kNone ? base : with_arguments(std::move(base), args, inside);
}

/// @p of `#(args)`.
Resolver::Type Resolver::with_arguments(Type of, Id args, const Context& at) {
    if (of.kind == Type::Class || of.kind == Type::Space)
        of.env = env(of.scope, of.env ? of.env->outer : nullptr, args, at);
    if (of.kind != Type::Outside)
        return of;
    const auto& graph = project_.graph(at.shard);
    for (auto arg = args; arg != kNone; arg = graph.exprs[arg].args) {
        if (graph.exprs[graph.exprs[arg].base].kind == ExprKind::Other)
            continue; // a value
        auto one = type(at, graph.exprs[arg].base);
        if (one.kind == Type::Outside || one.kind == Type::Given)
            of.types.insert(of.types.end(), one.types.begin(), one.types.end());
        else if (one.kind != Type::Builtin)
            of.types.push_back(std::move(one));
    }
    return of;
}

Resolver::Found Resolver::member(const Type& of, std::string_view name, bool type_only) {
    const auto unknown = [&](std::string why) {
        return Found{Meaning::Unknown, {}, {}, std::move(why)};
    };
    if (of.kind == Type::Unknown)
        return unknown(of.why);
    if (of.kind == Type::Any && of.dims > 0)
        return is_array_method(name) ? Found{} : unknown("the number of dimensions is not clear");
    if (of.dims > 0) // of an array or a queue
        return is_array_method(name) || of.foreign()
                   ? Found{}
                   : unknown("the number of dimensions is not clear");
    if (of.kind == Type::Builtin) {
        Found nothing;
        nothing.missing = !is_value_method(name);
        return nothing;
    }
    if (of.kind == Type::Outside) {
        Found theirs;
        theirs.given = of.types;
        return theirs;
    }
    if (of.kind == Type::Given) {
        auto found = member_of_any(of.types, name, type_only);
        if (found.kind != Meaning::Foreign) {
            found.kind = Meaning::Unknown;
            found.why = "it is reached through a class or a module that the project does not have";
        }
        found.missing = false;
        found.given = of.types;
        return found;
    }
    if (of.kind == Type::Any) {
        auto found = member_of_any(of.types, name, type_only);
        if (!of.why.empty() && found.kind != Meaning::Foreign) {
            found.kind = Meaning::Unknown;
            found.why = of.why;
        }
        return found;
    }
    if (of.kind == Type::Open)
        return open_member(of.parameter, name, type_only);
    if (of.kind == Type::Space) {
        auto found = declared(of.scope, name, type_only, nullptr);
        if (found.kind != Meaning::Found && project_.scope(of.scope).kind == ScopeKind::Modport)
            found = declared(parent(of.scope), name, type_only, nullptr);
        // `.low(data[1:0])` of a modport that is chosen where the interface is
        // connected, which can be any of its own.
        if (found.kind != Meaning::Found && project_.scope(of.scope).kind == ScopeKind::Interface)
            for (const auto& part : project_.parts(of.scope)) {
                const auto& graph = project_.graph(part.shard);
                const auto [first, last] = graph.declared(graph.find(name));
                for (const auto* decl = first; decl != last; ++decl)
                    if (decl->kind == DeclKind::ModportPort &&
                        graph.scopes[decl->scope].parent == part.scope) {
                        found.kind = Meaning::Found;
                        found.decls.push_back({part.shard, uint32_t(decl - graph.decls.data())});
                    }
            }
        // `g[0].i` of `for (genvar i = 0; ...) begin : g`.
        if (found.kind != Meaning::Found && project_.scope(of.scope).kind == ScopeKind::Generate)
            if (const auto loop = parent(of.scope);
                loop && project_.scope(loop).kind == ScopeKind::Generate) {
                const auto& graph = project_.graph(loop.shard);
                const auto genvar = project_.scope(loop).base;
                if (genvar != kNone && graph.text(graph.exprs[genvar].name) == name)
                    found = lookup({loop.shard, loop.scope, {}, 0, 0}, name, type_only);
            }
        found.env = of.env;
        found.missing = found.kind != Meaning::Found && !is_object_method(name);
        return found;
    }
    if (const auto it = members_.find(std::tuple{of.scope, of.env, name, type_only});
        it != members_.end())
        return it->second;
    const auto all = lineage(of);
    Found found;
    for (const auto& cls : all.classes) {
        found = declared(cls.scope, name, type_only, nullptr);
        if (found.kind == Meaning::Found) {
            found.env = cls.env;
            break;
        }
    }
    if (found.kind != Meaning::Found) {
        if (all.ends)
            found.missing = !is_object_method(name);
        else
            found = member(all.end, name, type_only);
    }
    if (asked_again_.empty())
        members_[{of.scope, of.env, std::string(name), type_only}] = found;
    return found;
}

Resolver::Found Resolver::member_of_any(const std::vector<Type>& types, std::string_view name,
                                        bool type_only) {
    Found result;
    std::set<DeclRef> decls;
    std::optional<EnvPtr> env;
    std::string doubt;
    result.missing = true;
    for (const auto& each : types) {
        const auto one = member(each, name, type_only);
        if (one.kind == Meaning::Unknown && one.decls.empty())
            return one;
        if (one.kind == Meaning::Unknown) {
            doubt = one.why;
            decls.insert(one.decls.begin(), one.decls.end());
        }
        result.missing &= one.kind == Meaning::Foreign && one.missing;
        result.maybe |= one.kind == Meaning::Foreign || one.maybe;
        if (one.kind == Meaning::Found) {
            decls.insert(one.decls.begin(), one.decls.end());
            env = !env || *env == one.env ? one.env : nullptr;
        }
    }
    if (!decls.empty()) {
        result.kind = Meaning::Found;
        result.decls.assign(decls.begin(), decls.end());
        result.env = env.value_or(nullptr);
    } else {
        result.maybe = false;
    }
    if (!doubt.empty()) {
        result.kind = Meaning::Unknown;
        result.why = doubt;
    }
    return result;
}

Resolver::Found Resolver::open_member(DeclRef parameter, std::string_view name, bool type_only) {
    if (const auto it = open_members_.find(std::tuple{parameter, name, type_only});
        it != open_members_.end())
        return it->second;
    const std::tuple key{parameter, std::string(name), type_only};
    if (!working_.insert(key).second) {
        asked_again_.insert(key);
        return {};
    }
    auto result = member_of_any(possible(parameter), name, type_only);
    // Given no type that has it: nothing in the project uses this code.
    result.missing = false;
    working_.erase(key);
    asked_again_.erase(key);
    if (asked_again_.empty())
        open_members_[key] = result;
    return result;
}

Resolver::Lineage Resolver::lineage(const Type& cls) {
    const std::pair key{cls.scope, cls.env};
    if (const auto it = lineages_.find(key); it != lineages_.end())
        return it->second;
    auto found = find_lineage(cls);
    if (asked_again_.empty())
        lineages_[key] = found;
    return found;
}

Resolver::Lineage Resolver::find_lineage(const Type& of) {
    Lineage result;
    std::set<std::pair<ScopeRef, EnvPtr>> seen;
    const auto add = [&](const Type& cls) {
        if (seen.size() == kMaxClasses || !seen.emplace(cls.scope, cls.env).second)
            return false;
        result.classes.push_back(cls);
        return true;
    };
    // `interface class c extends a, b`.
    const auto add_interfaces = [&](const auto& self, const Type& cls) -> void {
        const auto& scope = project_.scope(cls.scope);
        const auto& graph = project_.graph(cls.scope.shard);
        for (auto arg = scope.is_interface ? scope.implements : kNone; arg != kNone;
             arg = graph.exprs[arg].args)
            if (const auto base =
                    type({cls.scope.shard, scope.parent, cls.env, 0, 0}, graph.exprs[arg].base);
                base.kind == Type::Class && add(base))
                self(self, base);
    };
    for (auto cls = of; cls.kind == Type::Class;) {
        if (!add(cls)) {
            // Nothing more is inherited in a circle, unlike past the limit.
            result.ends = seen.size() < kMaxClasses;
            break;
        }
        add_interfaces(add_interfaces, cls);
        if (project_.scope(cls.scope).base == kNone) {
            result.ends = seen.size() < kMaxClasses;
            break;
        }
        cls = base_of(cls);
        if (cls.kind != Type::Class) {
            result.end = cls;
            return result;
        }
    }
    if (!result.ends)
        result.end = {Type::Unknown, {}, 0, {}, "a class has too many base classes", {}};
    return result;
}

Resolver::Type Resolver::named_type(DeclRef ref, const EnvPtr& env) {
    const Deeper deeper(depth_);
    if (deeper.too_deep())
        return {Type::Unknown, {}, 0, {}, "its type is nested too deeply", {}};
    const auto& decl = project_.decl(ref);
    const auto& graph = project_.graph(ref.shard);
    const auto scope = opening({ref.shard, decl.scope});
    switch (decl.kind) {
    case DeclKind::Class: {
        const auto cls = opening({ref.shard, decl.inner});
        return {Type::Class, cls, 0, this->env(cls, env, kNone, {}), {}, {}};
    }
    case DeclKind::Module:
    case DeclKind::Interface:
    case DeclKind::Package:
        return {Type::Space, opening({ref.shard, decl.inner}), 0, {}, {}, {}};
    case DeclKind::ForwardTypedef: {
        // The class can be in another file of the package.
        for (const auto& each : declared(scope, graph.text(decl.name), true, nullptr).decls)
            if (project_.decl(each).kind != DeclKind::ForwardTypedef)
                return named_type(each, env);
        for (const auto& each : project_.unit(graph.text(decl.name)))
            if (project_.decl(each).kind != DeclKind::ForwardTypedef &&
                is_type(project_.decl(each).kind))
                return named_type(each, env);
        return {Type::Outside, {}, 0, {}, {}, {}};
    }
    case DeclKind::TypeParameter: {
        if (const auto of = env_of(scope, env)) {
            const auto& given = project_.graph(of->at.shard);
            size_t i = 0;
            for (auto arg = of->args; arg != kNone; arg = given.exprs[arg].args, ++i) {
                const auto by_name = given.text(given.exprs[arg].name);
                if (by_name.empty() ? i == decl.place : by_name == graph.text(decl.name))
                    return type(of->at, given.exprs[arg].base);
            }
            if (decl.type != kNone)
                return type({ref.shard, decl.scope, of, 0, 0, true}, decl.type);
        }
        return {Type::Open, {}, 0, {}, {}, ref};
    }
    default:
        break;
    }
    if (decl.type == kNone)
        return {Type::Builtin, {}, decl.dims, {}, {}, {}};
    // What a clocking block's variable stands for is of the scope around the block.
    const auto from = decl.kind == DeclKind::ClockVar ? graph.scopes[decl.scope].parent : kNone;
    const Context at{ref.shard, from == kNone ? decl.scope : from, around(scope, env), 0, 0};
    auto of = type(at, decl.type);
    if (decl.keys != kNone || !of.keys.empty()) {
        std::vector<std::pair<Context, Id>> keys;
        for (auto key = decl.keys; key != kNone; key = graph.exprs[key].args)
            keys.emplace_back(at, graph.exprs[key].base);
        keys.resize(decl.dims, {at, kNone});
        of.keys.resize(of.dims, {at, kNone});
        of.keys.insert(of.keys.begin(), keys.begin(), keys.end());
    }
    of.dims += decl.dims;
    return of;
}

Resolver::Type Resolver::type_of(const Found& found, const Context&) {
    if (found.kind == Meaning::Unknown && found.given.empty()) {
        if (found.decls.empty())
            return {Type::Unknown, {}, 0, {}, found.why, {}};
        Type any{Type::Any, {}, 0, {}, found.why, {}, {}, {}};
        for (const auto& each : found.decls)
            any.types.push_back(named_type(each, found.env));
        return any;
    }
    if (found.kind != Meaning::Found) {
        Type of{found.given.empty() ? Type::Outside : Type::Given, {}, 0, {}, {}, {}, {}, {}};
        of.types = found.given;
        for (const auto& each : found.decls)
            of.types.push_back(named_type(each, found.env));
        return of;
    }
    // `input a; wire a;`: the one that says more.
    std::optional<Type> type;
    std::vector<Type> others;
    for (const auto& each : found.decls) {
        const auto& decl = project_.decl(each);
        if (type && decl.type == kNone && decl.kind != DeclKind::Class &&
            decl.kind != DeclKind::Module && decl.kind != DeclKind::Interface)
            continue;
        auto one = named_type(each, found.env);
        if (!type || (type->foreign() && decl.kind != DeclKind::ForwardTypedef))
            type = std::move(one);
        else if (!one.foreign() && (one.scope != type->scope || one.dims != type->dims))
            others.push_back(std::move(one));
    }
    // Members of a type parameter, one of each type it is given.
    if (!others.empty()) {
        others.push_back(std::move(*type));
        Type any{Type::Any, {}, 0, {}, {}, {}};
        any.types = std::move(others);
        return any;
    }
    return *type;
}

Resolver::Type Resolver::this_type(const Context& at, bool skip_with) {
    ScopeRef part{at.shard, at.scope};
    for (auto scope = opening(part); scope; part = around(scope), scope = opening(part)) {
        const auto& here = project_.scope(scope);
        if (here.kind == ScopeKind::With && !skip_with)
            return value({scope.shard, here.parent, {}, at.line, at.col}, here.base);
        if (here.kind == ScopeKind::Class && project_.behind_a_branch(part))
            return {Type::Unknown, {}, 0, {}, kOtherHead, {}};
        if (here.kind == ScopeKind::Class)
            return {Type::Class, scope, 0, env_of(scope, at.env), {}, {}};
        if (here.kind == ScopeKind::Subroutine && here.base != kNone) {
            auto cls = type({scope.shard, here.parent, {}, 0, 0}, here.base);
            cls.env = {}; // its parameters are open here
            return cls;
        }
    }
    return {Type::Unknown, {}, 0, {}, "`this` is outside a class", {}};
}

/// What `of.name()` gives, of a built-in method.
Resolver::Type Resolver::member_call(const Type& of, std::string_view name) const {
    auto result = of;
    if (of.dims > 0) {
        if (name == "pop_front" || name == "pop_back")
            result.drop_dimension();
        else if (name.starts_with("find") || name == "min" || name == "max" || name == "unique")
            result.dims = name.ends_with("index") ? 0 : of.dims;
        else
            result = {Type::Builtin, {}, 0, {}, {}, {}};
        if (name.ends_with("index"))
            result = {Type::Builtin, {}, 1, {}, {}, {}};
        return result;
    }
    return {Type::Builtin, {}, 0, {}, {}, {}};
}

/// The declarations an expression names.
Resolver::Found Resolver::named(const Context& at, Id id) {
    const Deeper deeper(depth_);
    if (deeper.too_deep())
        return {Meaning::Unknown, {}, {}, "it is nested too deeply"};
    const auto& graph = project_.graph(at.shard);
    const auto& expr = graph.exprs[id];
    switch (expr.kind) {
    case ExprKind::Name: {
        auto found = lookup(at, graph.text(expr.name), false);
        return found.kind == Meaning::Foreign && found.given.empty() ? upward(graph.text(expr.name))
                                                                     : found;
    }
    case ExprKind::TypeName:
        return lookup(at, graph.text(expr.name), true);
    case ExprKind::Member:
        return settled(member_of(at, expr.base, graph.text(expr.name)));
    case ExprKind::Scoped:
        return settled(scoped(at, expr.base, graph.text(expr.name), false));
    case ExprKind::Select:
    case ExprKind::Specialize:
        return named(at, expr.base);
    default:
        return {Meaning::Unknown, {}, {}, "what is called is not a name"};
    }
}

Resolver::Found Resolver::upward(std::string_view name) {
    if (const auto it = upward_.find(name); it != upward_.end())
        return it->second;
    Found found;
    for (uint32_t i = 0; i < project_.shards().size(); ++i) {
        const auto& graph = project_.graph(i);
        const auto [first, last] = graph.declared(graph.find(name));
        for (const auto* decl = first; decl != last; ++decl)
            if (decl->kind == DeclKind::Instance ||
                (decl->kind == DeclKind::Block && decl->inner != kNone &&
                 graph.scopes[decl->inner].kind == ScopeKind::Generate))
                found.decls.push_back({i, uint32_t(decl - graph.decls.data())});
    }
    project_.prefer_first_reading(found.decls);
    if (!found.decls.empty())
        found.kind = Meaning::Found;
    return upward_.emplace(name, std::move(found)).first->second;
}

Resolver::Found Resolver::member_of(const Context& at, Id base, std::string_view name) {
    if (base != kNone && project_.graph(at.shard).exprs[base].kind == ExprKind::Root) {
        auto found = in_unit(at, name, false);
        found.missing = found.kind == Meaning::Foreign;
        return found;
    }
    return member(receiver(at, base), name);
}

Resolver::Type Resolver::receiver(const Context& at, Id id) {
    auto of = value(at, id);
    if (id == kNone)
        return of;
    const auto kind = project_.graph(at.shard).exprs[id].kind;
    if (kind != ExprKind::Name && kind != ExprKind::Member)
        return of;
    // `u.f.x`: `x` of the function, or of what a call without `()` returns.
    Type any{Type::Any, {}, 0, {}, {}, {}, {}, {}};
    for (const auto& each : named(at, id).decls) {
        const auto& decl = project_.decl(each);
        if (decl.kind == DeclKind::Subroutine && decl.inner != kNone &&
            project_.scope(opening({each.shard, decl.scope})).kind != ScopeKind::Class)
            any.types.push_back(
                {Type::Space, opening({each.shard, decl.inner}), 0, {}, {}, {}, {}, {}});
    }
    if (any.types.empty())
        return of;
    any.types.push_back(std::move(of));
    return any;
}

Resolver::Found Resolver::scoped(const Context& at, Id base, std::string_view name,
                                 bool type_only) {
    const auto& expr = project_.graph(at.shard).exprs[base];
    if (expr.kind == ExprKind::Local)
        return lookup(at, name, type_only, true);
    if (expr.kind == ExprKind::Unit) {
        auto found = declared({at.shard, 0}, name, type_only, nullptr);
        return found.kind == Meaning::Found ? found : in_unit(at, name, type_only);
    }
    if (expr.kind == ExprKind::Name || expr.kind == ExprKind::TypeName) {
        // `p::x`: a package or a class; what `p` exports as well.
        const auto text = project_.graph(at.shard).text(expr.name);
        const auto holder = lookup(at, text, true);
        const auto is_package = [&](const Found& found) {
            return !found.decls.empty() &&
                   project_.decl(found.decls.front()).kind == DeclKind::Package;
        };
        // What is around it and not known could have a class called so: the package is what is
        // meant all the same.
        if (is_package(holder) ||
            (holder.kind == Meaning::Unknown && is_package(in_unit(at, text, true)))) {
            std::set<ScopeRef> seen;
            return in_package(text, name, type_only, at, seen);
        }
        return member(type_of(holder, at), name, type_only);
    }
    return member(type(at, base), name, type_only);
}

Resolver::Type Resolver::value(const Context& at, Id id) {
    const std::pair key{at, id};
    if (const auto it = values_.find(key); it != values_.end())
        return it->second;
    auto found = find_value(at, id);
    if (asked_again_.empty())
        values_[key] = found;
    return found;
}

Resolver::Type Resolver::find_value(const Context& at, Id id) {
    const Deeper deeper(depth_);
    if (deeper.too_deep())
        return {Type::Unknown, {}, 0, {}, "it is nested too deeply", {}};
    if (id == kNone)
        return {Type::Unknown, {}, 0, {}, "what it belongs to is not written as a name", {}};
    const auto& graph = project_.graph(at.shard);
    const auto& expr = graph.exprs[id];
    switch (expr.kind) {
    case ExprKind::Name:
    case ExprKind::TypeName:
    case ExprKind::Scoped:
        return type_of(named(at, id), at);
    case ExprKind::Member: {
        const auto of = value(at, expr.base);
        if (graph.text(expr.name) == "new")
            return of;
        const auto name = graph.text(expr.name);
        const auto found = settled(member_of(at, expr.base, name));
        return found.kind == Meaning::Foreign && found.given.empty() && of.kind != Type::Outside
                   ? member_call(of, name)
                   : type_of(found, at);
    }
    case ExprKind::Call:
        return value(at, expr.base);
    case ExprKind::Select: {
        auto of = value(at, expr.base);
        if (of.kind == Type::Any && of.dims == 0)
            for (auto& each : of.types) {
                if (each.dims == 0)
                    return {Type::Unknown, {}, 0, {}, "the number of dimensions is not clear", {}};
                each.drop_dimension();
            }
        else if (of.dims > 0)
            of.drop_dimension();
        else if (of.kind == Type::Class || of.kind == Type::Open)
            return {Type::Unknown, {}, 0, {}, "the number of dimensions is not clear", {}};
        return of;
    }
    case ExprKind::Key: {
        const auto of = value(at, expr.base);
        if (of.kind == Type::Unknown)
            return of;
        return of.keys.empty() ? Type{Type::Builtin, {}, 0, {}, {}, {}, {}}
                               : type(of.keys.front().first, of.keys.front().second);
    }
    case ExprKind::Object:
        return type(at, expr.base);
    case ExprKind::Formal: {
        const auto name = graph.text(expr.name);
        // `q.push_back('{a: 1})` takes what `q` is made of.
        if (const auto& callee = graph.exprs[expr.base]; callee.kind == ExprKind::Member) {
            const auto method = graph.text(callee.name);
            if (auto of = value(at, callee.base); of.dims > 0 && of.kind != Type::Any) {
                if (!(name == "#0" && (method == "push_back" || method == "push_front")) &&
                    !(name == "#1" && method == "insert"))
                    return {Type::Outside, {}, 0, {}, {}, {}};
                of.drop_dimension();
                return of;
            }
        }
        const auto callee = called(at, expr.base);
        if (callee.kind == Meaning::Unknown)
            return {Type::Unknown, {}, 0, {}, callee.why, {}};
        for (const auto& each : callee.decls) {
            const auto inner = project_.decl(each).inner;
            if (inner == kNone)
                continue;
            Found formal;
            const auto& there = project_.graph(each.shard);
            for (uint32_t i = 0; i < there.decls.size(); ++i)
                if (const auto& decl = there.decls[i];
                    decl.scope == inner && decl.kind == DeclKind::Formal &&
                    (name.starts_with('#') ? name.substr(1) == std::to_string(decl.place)
                                           : there.text(decl.name) == name))
                    formal.decls.push_back({each.shard, i});
            if (formal.decls.empty())
                continue;
            formal.kind = Meaning::Found;
            formal.env = callee.env;
            return type_of(formal, at);
        }
        return {Type::Outside, {}, 0, {}, {}, {}};
    }
    case ExprKind::This:
        return this_type(at, expr.base != kNone);
    case ExprKind::Super: {
        const auto cls = this_type(at);
        return cls.kind == Type::Class ? base_of(cls) : cls;
    }
    case ExprKind::Specialize:
    case ExprKind::TypeOf:
    case ExprKind::Scope:
    case ExprKind::Builtin:
        return type(at, id);
    case ExprKind::Root:
        return {Type::Unknown, {}, 0, {}, "`$root` is not followed", {}};
    default:
        return {Type::Unknown, {}, 0, {}, "what it belongs to is not written as a name", {}};
    }
}

Resolver::Type Resolver::type(const Context& at, Id id) {
    const std::pair key{at, id};
    if (const auto it = types_.find(key); it != types_.end())
        return it->second;
    auto found = find_type(at, id);
    if (asked_again_.empty())
        types_[key] = found;
    return found;
}

Resolver::Type Resolver::find_type(const Context& at, Id id) {
    const Deeper deeper(depth_);
    if (deeper.too_deep())
        return {Type::Unknown, {}, 0, {}, "its type is nested too deeply", {}};
    if (id == kNone)
        return {Type::Builtin, {}, 0, {}, {}, {}};
    const auto& graph = project_.graph(at.shard);
    const auto& expr = graph.exprs[id];
    switch (expr.kind) {
    case ExprKind::Name:
    case ExprKind::TypeName:
        return type_of(
            [&] {
                auto found = lookup(at, graph.text(expr.name), true);
                // Declared around this place, unless inherited.
                if (!found.env)
                    found.env = at.env;
                return found;
            }(),
            at);
    case ExprKind::Scoped:
        return type_of(scoped(at, expr.base, graph.text(expr.name), true), at);
    case ExprKind::Specialize:
        return with_arguments(type(at, expr.base), expr.args, at);
    case ExprKind::TypeOf:
    case ExprKind::Key:
        return value(at, expr.kind == ExprKind::Key ? id : expr.base);
    case ExprKind::Scope:
        return {Type::Space, opening({at.shard, expr.base}), 0, at.env, {}, {}};
    case ExprKind::Builtin:
        return {Type::Builtin, {}, 0, {}, {}, {}};
    case ExprKind::AnyInterface: {
        Type any{Type::Any, {}, 0, {}, {}, {}};
        for (const auto& each : project_.interfaces())
            any.types.push_back({Type::Space, each, 0, {}, {}, {}});
        return any;
    }
    case ExprKind::Object:
        return type(at, expr.base);
    default:
        return {Type::Unknown, {}, 0, {}, "its type is not written as a name", {}};
    }
}

// ── one use ─────────────────────────────────────────────────────────────────

Resolver::Found Resolver::settled(Found&& found) {
    if (found.kind == Meaning::Foreign && found.missing)
        return {Meaning::Unknown, {}, {}, "no declaration of it was found where it has to be"};
    return std::move(found);
}

Meaning Resolver::meaning(Found&& found) const {
    return {found.kind, std::move(found.decls), std::move(found.why)};
}

Resolver::Found Resolver::called(const Context& at, Id callee) {
    const auto& graph = project_.graph(at.shard);
    const auto& expr = graph.exprs[callee];
    if (expr.kind != ExprKind::Member || graph.text(expr.name) != "new")
        return named(at, callee);
    const auto of = value(at, expr.base);
    if (of.kind != Type::Space)
        return member(of, "new");
    // `cg = new(.a(1))`: the covergroup's own.
    Found found;
    const auto& decls = project_.graph(of.scope.shard).decls;
    for (uint32_t i = 0; i < decls.size(); ++i)
        if (decls[i].inner == of.scope.scope)
            found.decls.push_back({of.scope.shard, i});
    found.kind = found.decls.empty() ? Meaning::Foreign : Meaning::Found;
    return found;
}

/// `.name(...)` of a call, among the arguments of what is called.
Meaning Resolver::argument(const Context& at, const Use& use, std::string_view name) {
    if (use.qualifier == kNone)
        return {Meaning::Unknown, {}, "what is called is not known"};
    auto called = this->called(at, use.qualifier);
    if (called.kind == Meaning::Foreign || called.decls.empty())
        return meaning(std::move(called));
    Meaning result;
    for (const auto& each : called.decls)
        if (const auto inner = project_.decl(each).inner; inner != kNone)
            for (const auto& formal : declared({each.shard, inner}, name, false, nullptr).decls)
                if (project_.decl(formal).kind == DeclKind::Formal)
                    result.decls.push_back(formal);
    result.kind = result.decls.empty() ? Meaning::Foreign : called.kind;
    result.why = called.why;
    return result;
}

Meaning Resolver::resolve(uint32_t shard, const Use& use) {
    const auto& graph = project_.graph(shard);
    const auto name = graph.text(use.name);
    const Context at{shard, use.scope, {}, use.line, use.col};
    Meaning result;
    switch (use.role) {
    case Role::Plain:
        return meaning(lookup(at, name, false));
    case Role::Path: {
        auto found = lookup(at, name, false);
        return meaning(found.kind == Meaning::Foreign && found.given.empty() ? upward(name)
                                                                             : std::move(found));
    }
    case Role::Type:
        return meaning(lookup(at, name, true));
    case Role::Member:
        result = meaning(settled(member_of(at, use.qualifier, name)));
        break;
    case Role::Scoped:
        return meaning(settled(scoped(at, use.qualifier, name, false)));
    case Role::Argument:
        result = argument(at, use, name);
        break;
    case Role::New: {
        // A class that writes no constructor has one without arguments (LRM 8.7).
        const auto& callee = use.qualifier == kNone ? Expr{} : graph.exprs[use.qualifier];
        if (callee.kind == ExprKind::Member)
            if (const auto of = value(at, callee.base);
                of.kind == Type::Class && of.dims == 0 &&
                declared(of.scope, "new", false, nullptr).decls.empty())
                return {};
        return meaning(called(at, use.qualifier));
    }
    case Role::Port:
    case Role::Parameter: {
        const auto of = type(at, use.qualifier);
        if (of.kind == Type::Outside)
            return {}; // its own
        if (of.kind != Type::Class && of.kind != Type::Space)
            return meaning(member(of, name));
        auto found = declared(of.scope, name, false, nullptr);
        found.missing = found.kind != Meaning::Found;
        return meaning(settled(std::move(found)));
    }
    case Role::EndLabel: {
        const auto scope = opening({shard, use.scope});
        const auto& here = project_.scope(scope);
        if (here.kind == ScopeKind::Subroutine && here.base != kNone)
            return meaning(member(type({scope.shard, here.parent, {}, 0, 0}, here.base), name));
        auto found = declared(parent(scope), name, false, nullptr);
        std::erase_if(found.decls, [&](const DeclRef& each) {
            const auto inner = project_.decl(each).inner;
            return inner == kNone || opening({each.shard, inner}) != scope;
        });
        if (found.decls.empty())
            found.kind = Meaning::Foreign;
        return meaning(std::move(found));
    }
    case Role::PatternKey: {
        const auto of =
            use.qualifier == kNone
                ? Type{Type::Unknown, {}, 0, {}, "what the pattern fills is not known", {}}
                : value(at, use.qualifier);
        if (of.dims == 0 && (of.kind == Type::Space || of.kind == Type::Class))
            return meaning(settled(member(of, name)));
        if (of.kind == Type::Given || of.kind == Type::Any)
            if (auto found = member(of, name); found.kind != Meaning::Foreign)
                return meaning(std::move(found));
        auto index = lookup(at, name, false);
        if (of.kind == Type::Unknown || of.kind == Type::Open) {
            index.kind = Meaning::Unknown;
            index.why = of.why;
        }
        return meaning(std::move(index));
    }
    case Role::Wildcard:
    case Role::Foreign:
    case Role::Unwritten:
        return {};
    case Role::Given: {
        auto here = lookup(at, name, false);
        std::vector<DeclRef> members;
        for (auto arg = use.qualifier; arg != kNone; arg = graph.exprs[arg].args) {
            auto of = value(at, graph.exprs[arg].base);
            if (of.kind == Type::Class && of.dims == 0)
                for (const auto& each : member(of, name).decls)
                    members.push_back(each);
        }
        if (members.empty() || here.kind == Meaning::Unknown)
            return meaning(std::move(here));
        if (here.kind == Meaning::Found &&
            !std::ranges::includes(std::set(here.decls.begin(), here.decls.end()),
                                   std::set(members.begin(), members.end())))
            return {Meaning::Unknown, {}, "it can also be a member of what the macro is given"};
        return {Meaning::Found, std::move(members), {}};
    }
    case Role::Skipped:
        if (auto found = lookup(at, name, false); found.kind == Meaning::Found)
            return meaning(std::move(found));
        [[fallthrough]];
    case Role::Unhandled:
        return {Meaning::Unknown, {}, "this way of writing it is not known"};
    }
    result.undeclared = result.kind == Meaning::Foreign && undeclared(at, use.qualifier);
    return result;
}

// ── what a dot can be followed by ───────────────────────────────────────────

void Resolver::add_scope(Members& result, ScopeRef scope, std::set<ScopeRef>& seen) {
    if (!seen.insert(scope).second)
        return;
    std::vector<DeclRef> decls;
    for (const auto& part : project_.parts(scope)) {
        const auto& graph = project_.graph(part.shard);
        for (uint32_t i = 0; i < graph.decls.size(); ++i)
            if (graph.decls[i].scope == part.scope)
                decls.push_back({part.shard, i});
    }
    result.levels.push_back(std::move(decls));
}

void Resolver::add_package(Members& result, std::string_view package, const Context& at,
                           std::set<ScopeRef>& seen) {
    for (const auto& decl : in_unit(at, package, true).decls) {
        if (project_.decl(decl).kind != DeclKind::Package)
            continue;
        const auto scope = opening({decl.shard, project_.decl(decl).inner});
        if (seen.contains(scope))
            continue;
        add_scope(result, scope, seen);
        std::vector<const Import*> imports;
        bool everything = false; // `export *::*;`
        for (const auto& part : project_.parts(scope)) {
            const auto& graph = project_.graph(part.shard);
            const auto [first, last] = graph.imported(part.scope);
            for (const auto* each = first; each != last; ++each)
                everything |= each->exported && each->package == kNone;
        }
        for (const auto& part : project_.parts(scope)) {
            const auto& graph = project_.graph(part.shard);
            const auto [first, last] = graph.imported(part.scope);
            for (const auto* each = first; each != last; ++each) {
                if (each->package == kNone || !(each->exported || everything))
                    continue;
                if (each->item == kNone)
                    add_package(result, graph.text(each->package), at, seen);
                else {
                    std::set<ScopeRef> none;
                    result.levels.push_back(in_package(graph.text(each->package),
                                                       graph.text(each->item), false, at, none)
                                                .decls);
                }
            }
        }
    }
}

void Resolver::add_members(Members& result, const Type& of, std::set<ScopeRef>& seen) {
    if (of.dims > 0) {
        result.array = true;
        return;
    }
    switch (of.kind) {
    case Type::Unknown:
    case Type::Builtin:
    case Type::Outside:
        return;
    case Type::Any:
    case Type::Given:
        for (const auto& each : of.types)
            add_members(result, each, seen);
        return;
    case Type::Open:
        for (const auto& each : possible(of.parameter))
            add_members(result, each, seen);
        return;
    case Type::Space:
        add_scope(result, of.scope, seen);
        if (project_.scope(of.scope).kind == ScopeKind::Modport) // see member()
            add_scope(result, parent(of.scope), seen);
        return;
    case Type::Class: {
        const auto all = lineage(of);
        for (const auto& each : all.classes)
            add_scope(result, each.scope, seen);
        if (!all.ends)
            add_members(result, all.end, seen);
        return;
    }
    }
}

Resolver::Members Resolver::members_of_this(uint32_t shard, Id scope) {
    Members result;
    std::set<ScopeRef> seen;
    add_members(result, this_type({shard, scope, {}, 0, 0}), seen);
    return result;
}

Resolver::Members Resolver::members(uint32_t shard, const Use& use) {
    Members result;
    const auto& graph = project_.graph(shard);
    if (use.qualifier == kNone)
        return result;
    auto of = use.qualifier;
    bool dot = use.role == Role::Member;
    if (use.role == Role::Unwritten) {
        dot = graph.exprs[of].kind == ExprKind::Member;
        of = graph.exprs[of].base;
    }
    if (of == kNone)
        return result;
    const Context at{shard, use.scope, {}, use.line, use.col};
    std::set<ScopeRef> seen;
    if (dot) {
        add_members(result, receiver(at, of), seen);
        return result;
    }
    const auto& expr = graph.exprs[of];
    if (expr.kind == ExprKind::Name || expr.kind == ExprKind::TypeName) {
        const auto name = graph.text(expr.name);
        const auto holder = lookup(at, name, true);
        if (!holder.decls.empty() && project_.decl(holder.decls.front()).kind == DeclKind::Package)
            add_package(result, name, at, seen);
        else
            add_members(result, type_of(holder, at), seen);
    } else
        add_members(result, type(at, of), seen);
    return result;
}

// ── what changes together ───────────────────────────────────────────────────

namespace {
bool is_method(const Decl& decl) {
    return decl.kind == DeclKind::Subroutine || decl.kind == DeclKind::Prototype;
}
} // namespace

std::vector<ScopeRef> Resolver::virtual_above(ScopeRef cls, std::string_view name) {
    std::vector<ScopeRef> found;
    std::set<std::pair<ScopeRef, EnvPtr>> seen{{cls, nullptr}};
    std::vector<Type> todo{{Type::Class, cls, 0, {}, {}, {}}};
    const auto add = [&](const auto& self, const Type& base) -> void {
        if (base.kind == Type::Class && seen.size() < kMaxClasses &&
            seen.emplace(base.scope, base.env).second)
            todo.push_back(base);
        for (const auto& each : base.kind == Type::Any    ? base.types
                                : base.kind == Type::Open ? possible(base.parameter)
                                                          : std::vector<Type>{})
            if (each.kind != Type::Any && each.kind != Type::Open)
                self(self, each);
    };
    while (!todo.empty()) {
        const auto each = todo.back();
        todo.pop_back();
        if (each.scope != cls)
            if (std::ranges::any_of(
                    declared(each.scope, name, false, nullptr).decls, [&](DeclRef ref) {
                        return is_method(project_.decl(ref)) && project_.decl(ref).is_virtual;
                    }))
                found.push_back(each.scope);
        add(add, base_of(each));
        const auto& scope = project_.scope(each.scope);
        const auto& graph = project_.graph(each.scope.shard);
        for (auto arg = scope.implements; arg != kNone; arg = graph.exprs[arg].args)
            add(add, type({each.scope.shard, scope.parent, each.env, 0, 0}, graph.exprs[arg].base));
    }
    return found;
}

const std::map<ScopeRef, std::vector<ScopeRef>>& Resolver::overrides(std::string_view name) {
    const auto [it, added] = overrides_.try_emplace(std::string(name));
    if (!added)
        return it->second;
    std::set<ScopeRef> classes;
    for (uint32_t i = 0; i < project_.shards().size(); ++i) {
        const auto& graph = project_.graph(i);
        const auto [first, last] = graph.declared(graph.find(name));
        for (const auto* decl = first; decl != last; ++decl)
            if (const auto cls = opening({i, decl->scope});
                is_method(*decl) && project_.scope(cls).kind == ScopeKind::Class)
                classes.insert(cls);
    }
    for (const auto& cls : classes)
        for (const auto& above : virtual_above(cls, name)) {
            it->second[cls].push_back(above);
            it->second[above].push_back(cls);
        }
    // `class d extends b implements i`: `b::f` is what `i::f` calls.
    for (uint32_t i = 0; i < project_.shards().size() && !classes.empty(); ++i) {
        const auto& scopes = project_.graph(i).scopes;
        for (Id id = 0; id < scopes.size(); ++id) {
            if (scopes[id].implements == kNone || scopes[id].is_interface)
                continue;
            const auto above = virtual_above(opening({i, id}), name);
            for (size_t each = 1; each < above.size(); ++each) {
                it->second[above.front()].push_back(above[each]);
                it->second[above[each]].push_back(above.front());
            }
        }
    }
    return it->second;
}

Resolver::Twins Resolver::twins(ScopeRef scope) {
    if (const auto it = twins_.find(scope); it != twins_.end())
        return it->second;
    std::vector<ScopeRef> found{scope};
    std::set<ScopeRef> seen{scope};
    const auto add = [&](ScopeRef each) {
        if (seen.insert(each).second)
            found.push_back(each);
    };
    Twins outer; // of the scope around it, if any
    const auto& own = project_.graph(scope.shard);
    if (scope.scope == 0) {
        for (const auto shard : project_.shards_of(project_.file(scope.shard).uri))
            add(opening({shard, 0}));
    } else {
        // The scope a declaration opens: its own, or of the struct it names.
        const auto opened = [](const Graph& graph, const Decl& decl) {
            if (decl.inner != kNone || decl.kind != DeclKind::Typedef || decl.type == kNone)
                return decl.inner;
            const auto& type = graph.exprs[decl.type];
            return type.kind == ExprKind::Scope ? type.base : kNone;
        };
        for (const auto& decl : own.decls) {
            if (opened(own, decl) != scope.scope)
                continue;
            const auto name = own.text(decl.name);
            outer = twins(opening({scope.shard, decl.scope}));
            for (const auto& twin : *outer)
                for (const auto& part : project_.parts(twin)) {
                    const auto& graph = project_.graph(part.shard);
                    const auto [first, last] = graph.declared(part.scope, graph.find(name));
                    for (const auto* each = first; each != last; ++each)
                        if (const auto inner = opened(graph, *each);
                            inner != kNone && each->kind == decl.kind)
                            add(opening({part.shard, inner}));
                }
            break;
        }
    }
    const auto all = std::make_shared<const std::vector<ScopeRef>>(std::move(found));
    // The same scope in another text has the same twins, if what is around it has.
    for (const auto& each : *all)
        if (each.scope == scope.scope &&
            project_.shards()[each.shard].file == project_.shards()[scope.shard].file) {
            const auto around = scope.scope == 0 ? twins_.end() : twins_.find(parent(each));
            if (outer ? around != twins_.end() && around->second == outer : scope.scope == 0)
                twins_.emplace(each, all);
        }
    return twins_[scope] = all;
}

std::set<DeclRef> Resolver::family(const std::vector<DeclRef>& decls, bool everywhere) {
    std::set<DeclRef> family;
    std::vector<DeclRef> todo = decls;
    // What is the same for each shard of a file is added once.
    std::set<std::pair<uint32_t, uint32_t>> read;
    std::set<std::pair<Twins, std::string_view>> joined;
    std::set<std::pair<bool, std::string_view>> units;
    while (!todo.empty()) {
        const auto ref = todo.back();
        todo.pop_back();
        if (!family.insert(ref).second)
            continue;
        const auto& decl = project_.decl(ref);
        const auto name = project_.name(ref);
        const auto scope = opening({ref.shard, decl.scope});
        const auto& around = project_.scope(scope);
        // The same text `include`d somewhere else, or read again.
        const bool first_shard = read.emplace(project_.shards()[ref.shard].file, ref.decl).second;
        for (const auto shard : first_shard ? project_.shards_of(project_.file(ref.shard).uri)
                                            : std::span<const uint32_t>{}) {
            const auto& graph = project_.graph(shard);
            const auto [first, last] = graph.declared(graph.find(name));
            for (const auto* each = first; each != last; ++each)
                // What a macro declares at each of its expansions is not one.
                if (each->line == decl.line && each->col == decl.col &&
                    graph.files[each->file] == project_.uri(ref) &&
                    (decl.macro == kNone || each - graph.decls.data() == ptrdiff_t(ref.decl)))
                    todo.push_back({shard, uint32_t(each - graph.decls.data())});
        }
        // `input a; wire a;`, `typedef class c; class c;`, one label in two branches.
        for (const auto& each : declared(scope, name, false, nullptr).decls)
            todo.push_back(each);
        // The same in the other branch of an `ifdef or of a generate `if`.  Two
        // bodies of a subroutine have only their arguments in common.
        const auto others = decl.kind == DeclKind::Local ? nullptr : twins(scope);
        if (others && joined.emplace(others, name).second)
            for (const auto& twin : *others)
                for (const auto& part : project_.parts(twin)) {
                    const auto& graph = project_.graph(part.shard);
                    const auto [first, last] = graph.declared(part.scope, graph.find(name));
                    for (const auto* each = first; each != last; ++each)
                        if (each->kind != DeclKind::Local)
                            todo.push_back({part.shard, uint32_t(each - graph.decls.data())});
                }
        if (scope.scope == 0 && is_type(decl.kind) &&
            units.emplace(decl.kind == DeclKind::ForwardTypedef, name).second)
            for (const auto& each : project_.unit(name))
                if ((project_.decl(each).kind == DeclKind::ForwardTypedef) !=
                    (decl.kind == DeclKind::ForwardTypedef))
                    todo.push_back(each);
        // The arguments of a prototype and of its body.
        if (decl.kind == DeclKind::Formal && around.kind == ScopeKind::Subroutine) {
            const auto method = project_.graph(scope.shard).text(around.name);
            const auto outer = around.base != kNone
                                   ? type({scope.shard, around.parent, {}, 0, 0}, around.base)
                                   : Type{Type::Class, parent(scope), 0, {}, {}, {}};
            if (outer.kind == Type::Class && project_.scope(outer.scope).kind == ScopeKind::Class) {
                for (const auto& proto : declared(outer.scope, method, false, nullptr).decls)
                    if (const auto inner = project_.decl(proto).inner; inner != kNone)
                        for (const auto& each :
                             declared({proto.shard, inner}, name, false, nullptr).decls)
                            if (project_.decl(each).kind == DeclKind::Formal)
                                todo.push_back(each);
                for (uint32_t i = 0; everywhere && i < project_.shards().size(); ++i) {
                    const auto& graph = project_.graph(i);
                    const auto id = graph.find(method), own = graph.find(name);
                    if (id == kNone || own == kNone)
                        continue;
                    for (Id body = 0; body < graph.scopes.size(); ++body) {
                        const auto& each = graph.scopes[body];
                        if (each.kind != ScopeKind::Subroutine || each.name != id ||
                            each.base == kNone)
                            continue;
                        const auto [first, last] = graph.declared(body, own);
                        if (first == last)
                            continue;
                        if (type({i, each.parent, {}, 0, 0}, each.base).scope != outer.scope)
                            continue;
                        for (const auto* formal = first; formal != last; ++formal)
                            if (formal->kind == DeclKind::Formal)
                                todo.push_back({i, uint32_t(formal - graph.decls.data())});
                    }
                }
            }
        }
        // A virtual method and its overrides.
        if (is_method(decl) && name != "new" && around.kind == ScopeKind::Class) {
            const auto add = [&](const std::vector<ScopeRef>& classes) {
                for (const auto& cls : classes)
                    for (const auto& each : declared(cls, name, false, nullptr).decls)
                        todo.push_back(each);
            };
            if (!everywhere)
                add(virtual_above(scope, name));
            else if (const auto& links = overrides(name); links.contains(scope))
                add(links.at(scope));
        }
    }
    return family;
}

/// The types @p parameter is given anywhere in the project, and its default.
std::vector<Resolver::Type> Resolver::possible(DeclRef parameter) {
    if (const auto it = possible_.find(parameter); it != possible_.end())
        return it->second;
    const std::tuple key{parameter, std::string{}, false};
    if (!working_.insert(key).second) {
        asked_again_.insert(key);
        return {};
    }
    const auto& decl = project_.decl(parameter);
    const auto cls = opening({parameter.shard, decl.scope});
    std::vector<Type> types;
    const auto name = project_.graph(cls.shard).text(project_.scope(cls).name);
    const auto everywhere = purpose_ == For::Rename ? project_.shards().size() : size_t(0);
    for (uint32_t i = 0; i < everywhere; ++i) {
        const auto& graph = project_.graph(i);
        const auto id = graph.find(name);
        if (id == kNone)
            continue;
        for (const auto& each : graph.specialized) {
            const auto& base = graph.exprs[graph.exprs[each.expr].base];
            if (base.name != id)
                continue;
            const auto of = type({i, each.scope, {}, 0, 0}, each.expr);
            if ((of.kind == Type::Class || of.kind == Type::Space) && of.scope == cls)
                types.push_back(named_type(parameter, of.env));
        }
    }
    if (decl.type != kNone)
        types.push_back(named_type(parameter, env(cls, nullptr, kNone, {})));
    working_.erase(key);
    asked_again_.erase(key);
    if (asked_again_.empty())
        possible_[parameter] = types;
    return types;
}

bool Resolver::undeclared(const Context& at, Id expr) {
    while (expr != kNone) {
        const auto& each = project_.graph(at.shard).exprs[expr];
        switch (each.kind) {
        case ExprKind::Name:
        case ExprKind::TypeName:
            return lookup(at, project_.graph(at.shard).text(each.name), false).kind ==
                   Meaning::Foreign;
        case ExprKind::Member:
        case ExprKind::Select:
        case ExprKind::Call:
            expr = each.base;
            break;
        default:
            return false;
        }
    }
    return false;
}

void Resolver::incomplete(References& result, std::string_view name) {
    std::set<ScopeRef> classes;
    for (const auto& ref : result.family) {
        const auto& decl = project_.decl(ref);
        const auto scope = opening({ref.shard, decl.scope});
        const auto& around = project_.scope(scope);
        if (decl.kind == DeclKind::Subroutine || decl.kind == DeclKind::Prototype)
            if (around.kind == ScopeKind::Class)
                classes.insert(scope);
        // `extern function int f(int name);` whose body is not in the project.
        if (decl.kind != DeclKind::Formal || around.kind != ScopeKind::Subroutine)
            continue;
        const auto outer = parent(scope);
        if (!outer || around.base != kNone)
            continue;
        const auto method = project_.graph(scope.shard).text(around.name);
        const auto protos = declared(outer, method, false, nullptr).decls;
        const bool is_extern = std::ranges::any_of(protos, [&](DeclRef proto) {
            return project_.decl(proto).is_extern && project_.decl(proto).inner == scope.scope &&
                   proto.shard == scope.shard;
        });
        const bool has_body = std::ranges::any_of(result.family, [&](DeclRef each) {
            return project_.graph(each.shard).scopes[project_.decl(each).scope].base != kNone;
        });
        if (is_extern && !has_body)
            result.doubts.push_back(
                {ref.shard, nullptr,
                 "cannot tell where the body of `" +
                     std::string(project_.graph(outer.shard).text(project_.scope(outer).name)) +
                     "::" + std::string(method) + "` is, whose argument `" + std::string(name) +
                     "` has to have the same name",
                 true});
    }
    // `function void f();` behind a head that another configuration has another of overrides the
    // f of that one there.
    std::array<bool, 2> is_virtual{};     // one that is not of the family, and one that is
    std::array<ScopeRef, 2> other_head{}; // the class of such, too
    for (uint32_t i = 0; i < project_.shards().size() && !classes.empty() && name != "new"; ++i) {
        const auto& graph = project_.graph(i);
        const auto [first, last] = graph.declared(graph.find(name));
        for (const auto* decl = first; decl != last; ++decl) {
            const auto cls = opening({i, decl->scope});
            if (!is_method(*decl) || project_.scope(cls).kind != ScopeKind::Class)
                continue;
            const bool ours = result.family.contains({i, uint32_t(decl - graph.decls.data())});
            is_virtual[ours] = is_virtual[ours] || decl->is_virtual;
            if (project_.behind_a_branch({i, decl->scope}))
                other_head[ours] = cls;
        }
    }
    for (const bool ours : {false, true})
        if (const auto cls = other_head[ours]; cls && is_virtual[!ours])
            result.doubts.push_back(
                {cls.shard, nullptr,
                 "cannot tell which `" + std::string(name) + "` that of `" +
                     std::string(project_.graph(cls.shard).text(project_.scope(cls).name)) +
                     "` overrides: the class has its head in a branch of a conditional",
                 true});
    // `super.f()` where the class above is not in the project: f overrides it.
    for (uint32_t i = 0; i < project_.shards().size() && !classes.empty(); ++i) {
        const auto& graph = project_.graph(i);
        const auto [first, last] = graph.used(graph.find(name));
        for (const auto* use = first; use != last; ++use) {
            if (use->role != Role::Member || use->qualifier == kNone ||
                graph.exprs[use->qualifier].kind != ExprKind::Super)
                continue;
            const auto cls = this_type({i, use->scope, {}, 0, 0});
            if (cls.kind != Type::Class || !classes.contains(cls.scope) ||
                resolve(i, *use).kind != Meaning::Foreign)
                continue;
            const auto& owner = project_.graph(cls.scope.shard);
            const auto text = [&](Id id) { return "`" + std::string(owner.text(id)) + "`"; };
            auto base = project_.scope(cls.scope).base;
            while (base != kNone && owner.exprs[base].name == kNone)
                base = owner.exprs[base].base;
            result.doubts.push_back(
                {i, use,
                 text(project_.scope(cls.scope).name) + " extends " +
                     (base == kNone ? "a class" : text(owner.exprs[base].name)) +
                     ", which is not indexed, and `super." + std::string(name) +
                     "` shows that it declares `" + std::string(name) + "` too",
                 true});
        }
    }
}

Resolver::References Resolver::references(const std::vector<DeclRef>& target,
                                          std::string_view only) {
    References result;
    if (target.empty())
        return result;
    const std::string name(project_.name(target.front()));
    // For one file, what is above each declaration it uses tells whether that is
    // the same as the target, without a look at every other file.
    result.family = family(target, only.empty());
    std::map<DeclRef, bool> known;
    const auto ours = [&](DeclRef decl) {
        if (only.empty() || result.family.contains(decl))
            return result.family.contains(decl);
        const auto [it, added] = known.try_emplace(decl, false);
        if (added)
            it->second = std::ranges::any_of(
                family({decl}, false), [&](DeclRef each) { return result.family.contains(each); });
        return it->second;
    };
    std::vector<uint32_t> shards;
    if (only.empty())
        for (uint32_t i = 0; i < project_.shards().size(); ++i)
            shards.push_back(i);
    else
        std::ranges::copy(project_.shards_of(only), std::back_inserter(shards));

    // `input data;` in a clocking block is the signal and the block's variable.
    for (bool again = true; again;) {
        again = false;
        for (const auto i : shards) {
            if (again)
                break;
            const auto& graph = project_.graph(i);
            const auto id = graph.find(name);
            const auto [first, last] = graph.declared(id);
            for (const auto* decl = first; decl != last && !again; ++decl) {
                if (decl->kind != DeclKind::ClockVar)
                    continue;
                const DeclRef variable{i, uint32_t(decl - graph.decls.data())};
                std::vector<DeclRef> both{variable};
                const auto [use, end] = graph.used(id);
                for (const auto* each = use; each != end; ++each)
                    if (each->line == decl->line && each->col == decl->col)
                        for (const auto& signal : resolve(i, *each).decls)
                            both.push_back(signal);
                const auto shared = std::ranges::count_if(both, ours);
                if (shared == 0 || size_t(shared) == both.size())
                    continue;
                both.insert(both.end(), result.family.begin(), result.family.end());
                result.family = family(both, only.empty());
                known.clear();
                again = true;
            }
        }
    }

    // One place can be read more than once: a macro's argument, a file that is
    // `include`d twice.  It is changed once, so it has to mean one thing.
    struct Place {
        const Use* use{nullptr};
        uint32_t shard{0};
        bool again{false}, ours{false}, other{false}, undeclared{false};
        std::string why;
        /// What it means in the first reading of the project, and in others.
        std::array<std::vector<DeclRef>, 2> meant;
    };
    std::map<std::tuple<std::string_view, int, int, Form, bool>, Place> places;
    for (bool more = true; more;) {
        more = false;
        places.clear();
        for (const auto i : shards) {
            const auto& file = project_.file(i);
            const auto id = file.graph->find(name);
            if (id == kNone)
                continue;
            const auto [first, last] = file.graph->used(id);
            for (const auto* use = first; use != last; ++use) {
                auto& place = places[{file.uri, use->line, use->col, use->form, use->made}];
                const auto answer = resolve(i, *use);
                auto& meant = place.meant[project_.read_again(i)];
                if (answer.kind == Meaning::Found)
                    meant.insert(meant.end(), answer.decls.begin(), answer.decls.end());
                if (place.use && place.again != file.again) {
                    if (file.again)
                        continue;
                    auto both = std::move(place.meant);
                    place = {};
                    place.meant = std::move(both);
                }
                if (!place.use ||
                    (use->macro == kNone && place.use->macro != kNone && !place.ours)) {
                    place.use = use;
                    place.shard = i;
                }
                place.again = file.again;
                if (answer.kind == Meaning::Unknown) {
                    if (answer.decls.empty() || std::ranges::any_of(answer.decls, ours))
                        place.why = answer.why;
                    continue;
                }
                place.undeclared |= answer.undeclared;
                for (const auto& decl : answer.decls) {
                    const bool is_ours = ours(decl);
                    if (is_ours && use->macro != kNone) { // the one that cannot change
                        place.use = use;
                        place.shard = i;
                    }
                    (is_ours ? place.ours : place.other) = true;
                }
            }
        }
        // One is the name in one branch of an `ifdef, the other in the other.
        for (const auto& [at, place] : places) {
            const auto& [first, second] = place.meant;
            if (first.empty() || second.empty())
                continue;
            const bool one = std::ranges::all_of(first, ours),
                       two = std::ranges::all_of(second, ours);
            if (one == two || std::ranges::any_of(one ? second : first, ours))
                continue;
            auto both = one ? second : first;
            both.insert(both.end(), result.family.begin(), result.family.end());
            result.family = family(both, only.empty());
            known.clear();
            more = true;
            break;
        }
    }
    for (auto& [at, place] : places) {
        if (place.why.empty() && place.ours && place.other)
            place.why = "it can also mean another `" + name + "`";
        if (!place.why.empty())
            result.doubts.push_back({place.shard, place.use, std::move(place.why)});
        else if (place.ours)
            result.places.push_back({place.shard, place.use, nullptr});
        else if (place.undeclared)
            result.undeclared.push_back({place.shard, place.use, nullptr});
    }
    if (only.empty())
        incomplete(result, name);
    // A port that is in a branch which is off is of a second reading of the module.
    const auto readings = [&](std::vector<DeclRef> modules) {
        for (size_t i = 0, count = modules.size(); i < count; ++i) {
            const auto& decl = project_.decl(modules[i]);
            for (const auto shard : project_.shards_of(project_.uri(modules[i]))) {
                const auto& graph = project_.graph(shard);
                if (shard == modules[i].shard || !project_.file(shard).again)
                    continue;
                const auto [first, last] = graph.declared(graph.find(project_.name(modules[i])));
                for (const auto* each = first; each != last; ++each)
                    if (each->line == decl.line && each->col == decl.col)
                        modules.push_back({shard, uint32_t(each - graph.decls.data())});
            }
        }
        return modules;
    };
    // `.*` connects by name what is not connected otherwise.
    for (const auto i : shards) {
        const auto& graph = project_.graph(i);
        const auto [first, last] = graph.used(graph.find(""));
        for (const auto* use = first; use != last; ++use) {
            if (use->role != Role::Wildcard || use->qualifier == kNone)
                continue;
            const auto& call = graph.exprs[use->qualifier];
            bool named = false;
            for (auto arg = call.args; arg != kNone && !named; arg = graph.exprs[arg].args)
                named = graph.text(graph.exprs[arg].name) == name;
            if (named)
                continue;
            const Context at{i, use->scope, {}, use->line, use->col};
            bool port = false, own_port = false;
            for (const auto& module : readings(this->named(at, call.base).decls))
                if (const auto inner = project_.decl(module).inner; inner != kNone)
                    for (const auto& each :
                         this->declared(opening({module.shard, inner}), name, false, nullptr).decls)
                        if (project_.decl(each).kind == DeclKind::Port) {
                            port = true;
                            own_port |= ours(each);
                        }
            if (port && own_port != std::ranges::any_of(lookup(at, name, false).decls, ours))
                result.doubts.push_back({i, use, "`.*` connects it by its name"});
        }
    }
    std::set<std::tuple<std::string_view, int, int>> declared;
    if (!only.empty())
        for (const auto i : shards) {
            const auto& graph = project_.graph(i);
            const auto [first, last] = graph.declared(graph.find(name));
            for (const auto* decl = first; decl != last; ++decl)
                if (const DeclRef ref{i, uint32_t(decl - graph.decls.data())}; ours(ref))
                    result.family.insert(ref);
        }
    for (const auto& ref : result.family) {
        const auto& decl = project_.decl(ref);
        if ((only.empty() || project_.uri(ref) == only) &&
            declared.emplace(project_.uri(ref), decl.line, decl.col).second)
            result.places.push_back({ref.shard, nullptr, &decl});
    }
    return result;
}

Resolver::Made Resolver::made(std::string_view name, const Changes& changes) {
    Made result;
    const auto declared = [&](DeclRef ref) {
        const auto& decl = project_.decl(ref);
        return decl.made && changes(project_.file(ref.shard).uri, decl.call());
    };
    const auto used = [&](uint32_t shard, const Use& use) {
        return use.made && changes(project_.file(shard).uri, {use.line, use.col});
    };
    std::vector<DeclRef> target;
    const auto count = uint32_t(project_.shards().size());
    for (uint32_t i = 0; i < count; ++i) {
        const auto& graph = project_.graph(i);
        const auto [first, last] = graph.declared(graph.find(name));
        for (const auto* decl = first; decl != last; ++decl)
            if (const DeclRef ref{i, uint32_t(decl - graph.decls.data())}; declared(ref))
                target.push_back(ref);
    }
    result.found = references(target);
    const auto& family = result.found.family;
    for (const auto& ref : family)
        if (!declared(ref)) {
            result.left = {ref.shard, nullptr, &project_.decl(ref)};
            return result;
        }
    for (const auto& place : result.found.places)
        if (place.use && !used(place.shard, *place.use)) {
            result.left = place;
            return result;
        }
    // What is read again counts where nothing else reads it.
    std::set<std::tuple<std::string_view, int, int>> read;
    for (const bool again : {false, true})
        for (uint32_t i = 0; i < count; ++i) {
            const auto& file = project_.file(i);
            if (file.again != again)
                continue;
            const auto [first, last] = file.graph->used(file.graph->find(name));
            for (const auto* use = first; use != last; ++use) {
                const std::tuple at{std::string_view(file.uri), use->line, use->col};
                if (!used(i, *use) || (again && read.contains(at)))
                    continue;
                if (!again)
                    read.insert(at);
                const auto answer = resolve(i, *use);
                if (answer.kind != Meaning::Found ||
                    !std::ranges::all_of(answer.decls,
                                         [&](DeclRef ref) { return family.contains(ref); })) {
                    result.left = {i, use, nullptr};
                    return result;
                }
            }
        }
    return result;
}

int Resolver::distance(const Context& at, const std::vector<DeclRef>& decls) {
    int out = 0;
    for (auto scope = opening({at.shard, at.scope}); scope; scope = parent(scope), ++out) {
        const auto& here = project_.scope(scope);
        const bool inherits = here.kind == ScopeKind::Class || here.kind == ScopeKind::With;
        for (const auto& each : decls) {
            const auto holder = opening({each.shard, project_.decl(each).scope});
            if (holder == scope)
                return out;
            const auto kind = project_.scope(holder).kind;
            if (inherits && (kind == ScopeKind::Class || kind == ScopeKind::Struct) &&
                (here.kind == ScopeKind::With ||
                 std::ranges::count(
                     member({Type::Class, scope, 0, {}, {}, {}}, project_.name(each)).decls, each)))
                return out;
        }
    }
    return out; // imported, or of another file
}

std::optional<Resolver::Clash> Resolver::clash(const References& target, std::string_view name) {
    const auto told = [&](uint32_t shard, int line, std::string why) {
        return Clash{shard, line, std::move(why)};
    };
    const std::string quoted = "`" + std::string(name) + "`";
    const auto other = [&](DeclRef ref) { return !target.family.contains(ref); };
    // The scope it is declared in, what that inherits and the unit.
    for (const auto& ref : target.family) {
        const auto scope = opening({ref.shard, project_.decl(ref).scope});
        auto there = project_.scope(scope).kind == ScopeKind::Class
                         ? member({Type::Class, scope, 0, {}, {}, {}}, name)
                         : declared(scope, name, false, nullptr);
        if (scope.scope == 0)
            std::ranges::copy(project_.unit(name), std::back_inserter(there.decls));
        for (const auto& each : there.decls)
            if (other(each))
                return told(each.shard, project_.decl(each).line, quoted + " is declared");
    }
    const std::vector<DeclRef> family(target.family.begin(), target.family.end());
    const auto plain = [](Role role) {
        return role == Role::Plain || role == Role::Path || role == Role::Type;
    };
    // A nearer declaration of the new name takes a use of the old one.
    for (const auto& place : target.places) {
        if (!place.use || !(plain(place.use->role) || place.use->role == Role::Member))
            continue;
        const auto& use = *place.use;
        const Context at{place.shard, use.scope, {}, use.line, use.col};
        const bool member = use.role == Role::Member;
        const auto found =
            member ? member_of(at, use.qualifier, name) : lookup(at, name, use.role == Role::Type);
        if (found.kind == Meaning::Found && other(found.decls.front()) &&
            (member || distance(at, found.decls) <= distance(at, family)))
            return told(place.shard, use.line, quoted + " means something else");
    }
    // It takes a use of the new name from what is declared further out.
    const std::string old(project_.name(family.front()));
    for (uint32_t i = 0; i < project_.shards().size(); ++i) {
        const auto& graph = project_.graph(i);
        const auto [first, last] = graph.used(graph.find(name));
        for (const auto* use = first; use != last; ++use) {
            if (!plain(use->role))
                continue;
            const Context at{i, use->scope, {}, use->line, use->col};
            const auto taken = lookup(at, old, use->role == Role::Type);
            if (taken.kind != Meaning::Found || other(taken.decls.front()))
                continue;
            const auto now = resolve(i, *use);
            if (now.kind != Meaning::Found || distance(at, family) <= distance(at, now.decls))
                return told(i, use->line, quoted + " would mean it");
        }
    }
    return std::nullopt;
}

} // namespace names
