#pragma once

#include "name_graph.hpp"
#include "syntax_index.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

/// What a written name means, over the name graphs of a project.  See
/// docs/dev/name-resolution.md.
namespace names {

/// One file's graph.
struct File {
    std::string uri;
    std::shared_ptr<const Graph> graph;
    /// The file read again with the other branches of its conditionals: only
    /// what the first reading did not see counts.
    bool again{false};
    /// The projects whose filelist names it or a file that `include`s it, at any
    /// depth; sorted, and kept by whoever made this.
    std::vector<std::string_view> projects{};
    /// The definitions of the macros it calls, when the parser gave up on the file
    /// with them: `graph` is of the text without, and lacks what they write.
    std::shared_ptr<const std::string> gave_up_with{};
    /// Known only because it is open: what a filelist names comes before it.
    bool unlisted{false};
    /// How near a declaration in @p other is, of several files that have one: a
    /// filelist both are in decides, then the path, as for go-to-definition.
    std::pair<bool, PathProximityScore> nearness(const File& other) const;
    /// Whether @p a is nearer than @p b.  A tie goes by path: which of them is open must
    /// not decide it.
    bool is_nearer(const File& a, const File& b) const;
    bool is_of(std::string_view project) const;
};

/// Several files declare a unit of one name: which of @p declaring a use in @p here means,
/// one or, when @p here is of projects that each have their own, one of each.  The file
/// itself first (@p own, if it is one of them), then its project, what a filelist names,
/// and the path.  The one place that decides it, for every feature.
std::vector<size_t> nearest_units(const File& here, std::span<const File* const> declaring,
                                  std::optional<size_t> own);

/// Gives what each of @p files `include`s the projects of that file as well.
void hand_down_projects(std::vector<File>& files);

/// Whether one file can take the place of the other with nothing changed outside of it: they
/// `include` the same in the same scopes, and declare the same names outside of any design
/// unit.  So it is for most edits, which are inside of a module.
bool same_outline(const Graph& a, const Graph& b);

/// A file, or a file at one of the places that `include` it.
struct Shard {
    uint32_t file{0};
    /// The scope its text goes into, or none.
    uint32_t by{0};
    Id scope{kNone};
};

struct DeclRef {
    uint32_t shard{0};
    uint32_t decl{0};
    auto operator<=>(const DeclRef&) const = default;
};
struct ScopeRef {
    uint32_t shard{0};
    Id scope{kNone};
    explicit operator bool() const { return scope != kNone; }
    auto operator<=>(const ScopeRef&) const = default;
};

/// The graphs of a project, with what no single file knows: which files a scope
/// is spread over, and what is declared outside any design unit.  Immutable.
class Project {
  public:
    explicit Project(std::vector<File> files);
    /// Of the files of @p before, some with another graph.  Costs as much as is different
    /// when each has the outline it had.
    Project(std::vector<File> files, const Project& before);

    /// Of every interface the scope it opens.
    std::span<const ScopeRef> interfaces() const { return layout_->interfaces; }
    const std::vector<File>& files() const { return files_; }
    const std::vector<Shard>& shards() const { return layout_->shards; }
    const File& file(uint32_t shard) const { return files_[shards()[shard].file]; }
    const Graph& graph(uint32_t shard) const { return *file(shard).graph; }
    const Decl& decl(DeclRef ref) const { return graph(ref.shard).decls[ref.decl]; }
    const Scope& scope(ScopeRef ref) const { return graph(ref.shard).scopes[ref.scope]; }
    std::string_view name(DeclRef ref) const { return graph(ref.shard).text(decl(ref).name); }
    std::string_view uri(DeclRef ref) const { return graph(ref.shard).files[decl(ref).file]; }
    /// The shards of @p uri, one for each place it is `include`d at.
    std::span<const uint32_t> shards_of(std::string_view uri) const;

    /// Whether @p shard is a second reading of its file, or `include`d in one.
    bool read_again(uint32_t shard) const;
    /// @p scope, or what it is a part of: the scope a file is `include`d in.
    ScopeRef whole(ScopeRef scope) const;
    /// What parts() answers, to iterate over.  Holds the scope itself, which is
    /// most often all there is, so nothing here points at the caller's.
    class Parts {
      public:
        Parts(ScopeRef scope, std::span<const ScopeRef> all) : scope_(scope), all_(all) {}
        const ScopeRef* begin() const { return all_.empty() ? &scope_ : all_.data(); }
        const ScopeRef* end() const { return begin() + (all_.empty() ? 1 : all_.size()); }

      private:
        ScopeRef scope_;
        std::span<const ScopeRef> all_; ///< the project's; empty: only scope_
    };
    /// @p scope, a whole one, and scope 0 of each file `include`d in it.
    Parts parts(ScopeRef scope) const;
    /// How text outside of the scope of @p decl can name it.
    enum class Reach : uint8_t {
        Never,  ///< it is in a block that has no name
        Dotted, ///< in a subroutine or a block: `f(.a(1))`, `top.f.a`
        Member, ///< in a struct: like that, or in `'{a: 1}`
        Bound,  ///< in a module or an interface: like that, or in a `bind` of it
        Inherited, ///< in a class: like that, or in one that extends it
        Anywhere,
    };
    Reach reach(DeclRef decl) const;
    /// Declarations of @p name outside any design unit, in every file.
    std::vector<DeclRef> unit(std::string_view name) const;
    /// What a second reading of a file declares as well is the first one's.
    void prefer_first_reading(std::vector<DeclRef>& decls) const;
    /// Shards with an `import` outside any design unit.
    std::span<const uint32_t> unit_imports() const { return layout_->unit_imports; }

  private:
    /// What the outlines of the files make.
    struct Layout {
        explicit Layout(std::vector<File> files);

        /// Whose names the keys below are.
        std::vector<File> named;
        std::vector<Shard> shards;
        std::unordered_map<std::string_view, std::vector<uint32_t>> by_uri;
        std::map<ScopeRef, std::vector<ScopeRef>> parts;
        /// Which shards declare a name outside of any design unit: where in its graph is
        /// another matter, which an edit inside of a module changes.
        std::unordered_map<std::string_view, std::vector<uint32_t>> unit;
        std::vector<uint32_t> unit_imports;
        std::vector<ScopeRef> interfaces;
    };
    Project(std::vector<File> files, std::shared_ptr<const Layout> layout)
        : files_(std::move(files)), layout_(std::move(layout)) {}

    std::vector<File> files_;
    std::shared_ptr<const Layout> layout_;
};

/// The answer for one use.
struct Meaning {
    enum Kind : uint8_t {
        Found,   ///< `decls`, one or the several spellings of one
        Foreign, ///< nothing the project declares
        /// `why`.  With `decls`: one of them, or something the project does not declare.
        Unknown,
    } kind{Foreign};
    std::vector<DeclRef> decls;
    std::string why;
    /// Foreign: a member of something that no file declares, `x` of `x.name`.
    bool undeclared{false};
};


class Resolver {
  public:
    enum class For : uint8_t {
        Rename, ///< a type parameter is each type the project gives it
        /// What shows one answer: a type parameter is its default, and see packaged().
        Display,
        /// Where a name leads, the likeliest of several, and the names that lead somewhere:
        /// as for a rename, and see packaged().
        Definition,
        /// What can be written: as for a definition, and a type parameter that nothing in
        /// the project gives a type is the nearest type of its name.
        Completion,
    };
    explicit Resolver(const Project& project, For purpose = For::Rename)
        : project_(project), purpose_(purpose) {}

    /// Of a use of a type parameter's member, the members of every type the
    /// project gives it: `decls` can hold several that are unrelated.
    Meaning resolve(uint32_t shard, const Use& use);

    /// The design unit that @p instance is one of.
    Meaning unit_of(DeclRef instance);

    /// The type that `typedef class c;` announces.
    std::optional<DeclRef> defined_by(DeclRef forward);

    /// What can be written where @p use has its name, which does not matter, behind a `.` or
    /// a `::`: the declarations of the nearest class first, then of what it extends; the
    /// arguments of what is called; the parameters of a class.
    struct Members {
        std::vector<std::vector<DeclRef>> levels;
        /// What the language gives it: the methods of an array, a string, an enum.
        std::span<const std::string_view> methods;
        bool body{false};  ///< @p use names a body that is outside of its class: `C::f`
    };
    Members members(uint32_t shard, const Use& use);
    /// What can be assigned, by names alone.
    struct Fitting {
        std::vector<std::string_view> literals; ///< of the enum
        std::vector<std::string_view> values;   ///< of @p names, those of the same type
    };
    /// To what @p use names, with @p selects `[i]` behind it: what has its type where the
    /// use stands, an enum, a struct or a class.  None for any other type.
    Fitting fitting(uint32_t shard, const Use& use, int selects,
                    std::span<const std::string_view> names);
    /// What can be written at @p place of @p shard with nothing before it: what is declared
    /// in the scope around it first, then outwards, with what each extends and imports, and
    /// last what the files of @p units declare outside of any design unit.  A name of a
    /// project's other files means something as well (lookup()), but is not listed.
    Members visible(uint32_t shard, std::pair<int, int> place, std::span<const uint32_t> units);

    /// The declarations that are one name with @p decls: they change together.
    /// Not @p everywhere: only those above them, in what a class extends and in the
    /// prototype of a body.
    std::set<DeclRef> family(const std::vector<DeclRef>& decls, bool everywhere = true);

    struct Reference {
        uint32_t shard{0};
        const Use* use{nullptr};   ///< or
        const Decl* decl{nullptr}; ///< a declaration
    };
    struct Doubt {
        uint32_t shard{0};
        const Use* use{nullptr};
        std::string why;
        bool stated{false}; ///< `why` is all there is to say
    };
    struct References {
        std::set<DeclRef> family;
        std::vector<Reference> places; ///< where the name is the target
        /// Uses of the name that could mean it, and those of `places` that mean something
        /// else as well: a file several modules `include` has one text for all of them.
        std::vector<Doubt> doubts;
        /// Uses that mean nothing the project declares; see Meaning::undeclared.
        std::vector<Reference> undeclared;
    };
    /// Where @p name would mean something else than it does, or what @p target is,
    /// were @p target called so.
    struct Clash {
        uint32_t shard{0};
        int line{0};
        std::string why;
    };
    std::optional<Clash> clash(const References& target, std::string_view name);
    /// Of some macro calls, whose argument changes: whether one is at a place of a file.
    using Changes = std::function<bool(std::string_view uri, std::pair<int, int> call)>;
    /// A name some calls make, which changes with their argument.
    struct Made {
        References found; ///< of what those calls declare with it
        /// One the calls make of what stays, or that stays, of what they make.
        std::optional<Reference> left;
    };
    Made made(std::string_view name, const Changes& changes);
    /// @p only: the uses in this file.
    References references(const std::vector<DeclRef>& target, std::string_view only = {});

  private:
    struct Env;
    /// One object for equal specializations, owned by `envs_`.
    using EnvPtr = const Env*;
    /// Where an expression is read.
    struct Context {
        uint32_t shard{0};
        Id scope{0};
        EnvPtr env{nullptr};
        int line{0}; ///< of the use, or 0: everything in a block is visible
        int col{0};
        /// In what a class extends: its parameters are seen, what it inherits not.
        bool header{false};
        auto operator<=>(const Context&) const = default;
    };
    /// A specialization: what the parameters of `cls` are given.
    struct Env {
        ScopeRef cls;
        EnvPtr outer{nullptr}; ///< of the class `cls` is nested in
        Id args{kNone};        ///< chain of Arg, read in `at`
        Context at;
        auto operator<=>(const Env&) const = default;
    };
    struct Type {
        enum Kind : uint8_t {
            Unknown,
            Builtin,
            Outside, ///< not declared in the project; `types` is what it is given
            Class,
            Space, ///< members are the declarations of `scope`
            /// One of `types`.  With `why`: which of them is not known, else it
            /// is each of them in turn.
            Any,
            /// Of a member of an Outside: what that is given, or something else.
            Given,
            Open, ///< a type parameter: any type the project gives it
        } kind{Unknown};
        ScopeRef scope;
        int dims{0};
        EnvPtr env{nullptr};
        std::string why;
        DeclRef parameter{}; ///< of Open
        std::vector<Type> types;
        /// What indexes each dimension, when one is indexed by a type.
        std::vector<std::pair<Context, Id>> keys;
        /// Of a Builtin that is an enum: the shard and the expression that writes it.
        std::pair<uint32_t, Id> enumeration{0, kNone};
        bool text{false}; ///< of a Builtin that is a `string`

        /// Nothing the project declares.
        bool foreign() const { return kind == Builtin || kind == Outside; }
        void drop_dimension() {
            --dims;
            if (!keys.empty())
                keys.erase(keys.begin());
        }
    };
    /// Declarations with the environment their types are read in.
    struct Found {
        Meaning::Kind kind{Meaning::Foreign};
        std::vector<DeclRef> decls;
        EnvPtr env{nullptr};
        std::string why;
        /// Of a type parameter: some type it is given has no such member.
        bool maybe{false};
        /// Foreign, though all that could declare it is in the project.
        bool missing{false};
        /// Foreign, and declared by an Outside: what that is given.
        std::vector<Type> given{};
    };

    Found lookup(const Context& at, std::string_view name, bool type_only, bool skip_with = false);
    Found declared(ScopeRef scope, std::string_view name, bool type_only,
                   const Context* before) const;
    Found member(const Type& type, std::string_view name, bool type_only = false);
    Found imported(ScopeRef scope, std::string_view name, bool type_only, const Context& at);
    Found in_package(std::string_view package, std::string_view name, bool type_only,
                     const Context& at, std::set<ScopeRef>& seen);
    Found in_unit(const Context& at, std::string_view name, bool type_only) const;
    /// Not for a rename: the one class or type any package has of @p name, for text that
    /// does not see it: a file no package `include`s yet, or an `import` to come.
    Found packaged(std::string_view name);
    Found scoped(const Context& at, Id base, std::string_view name, bool type_only);
    Found named(const Context& at, Id expr);
    /// @p name of what the expression @p base stands for.
    Found member_of(const Context& at, Id base, std::string_view name);
    /// What stands before a dot: a subroutine there is its scope as well.
    Type receiver(const Context& at, Id expr);
    /// The instances and generate blocks @p name can be when nothing around the
    /// use declares it: hierarchical names are looked for further up.
    Found upward(std::string_view name);
    Type value(const Context& at, Id expr);
    Type type(const Context& at, Id expr);
    Type type_of(const Found& found);
    Type named_type(DeclRef decl, const EnvPtr& env);
    /// Whether they are one enum, struct or class; not for the types that have no name.
    bool same(const Type& a, const Type& b) const;
    Type base_of(const Type& cls);
    Type this_type(const Context& at, bool skip_with = false);
    /// What a class inherits from.
    struct Lineage {
        std::vector<Type> classes; ///< itself first, in the order a name is looked for;
                                   ///< what one `implements` gives it no names
        Type end;                  ///< what the last of them extends that is no class
        bool ends{false};          ///< whether that says there is nothing more
    };
    Lineage lineage(const Type& cls);
    /// What is in a Members already, and what was looked into for it: a class can extend a
    /// type parameter that is given the class itself.
    struct Listed {
        std::set<ScopeRef> scopes;
        std::set<DeclRef> parameters;
    };
    void add_given(Members& result, ScopeRef scope);
    void add_members(Members& result, const Type& of, Listed& listed);
    /// The nearest type with the name of @p parameter: what a module that nothing in the
    /// project instantiates is likely given.  To suggest only, never what a name means.
    std::optional<DeclRef> namesake(DeclRef parameter);
    void add_scope(Members& result, ScopeRef scope, Listed& listed);
    void add_package(Members& result, std::string_view package, const Context& at,
                     Listed& listed);
    void add_imports(Members& result, ScopeRef scope, const Context& at, Listed& listed);
    void add_visible(Members& result, const Context& at, Listed& listed);
    Lineage find_lineage(const Type& cls);
    EnvPtr env(ScopeRef cls, EnvPtr around, Id args, const Context& at);
    /// What is known of the specialization of @p cls, given @p env.
    static EnvPtr env_of(ScopeRef cls, EnvPtr env);
    /// The part of @p env that says something about what encloses @p scope.
    EnvPtr around(ScopeRef scope, EnvPtr env) const;
    Type find_type(const Context& at, Id expr);
    Type find_value(const Context& at, Id expr);
    Type find_base(const Type& cls);
    Type with_arguments(Type of, Id args, const Context& at);
    Type member_call(const Type& of, std::string_view name) const;
    ScopeRef parent(ScopeRef scope) const;
    ScopeRef opening(ScopeRef scope) const { return project_.whole(scope); }
    Meaning meaning(Found&& found) const;
    /// @p found, of the member @p name of something.  A legal name that nothing
    /// declares is one this resolver has no rule for: not known, instead of foreign.
    static Found settled(Found&& found);
    /// What a call of the expression @p callee calls.
    Found called(const Context& at, uint32_t callee);
    Meaning argument(const Context& at, const Use& use, std::string_view name);
    /// @p name in each of @p types.
    Found member_of_any(const std::vector<Type>& types, std::string_view name, bool type_only);
    /// @p name in the types the project gives @p parameter.
    Found open_member(DeclRef parameter, std::string_view name, bool type_only);
    std::vector<Type> possible(DeclRef parameter);
    /// Whether the first name of @p expr is declared nowhere.
    bool undeclared(const Context& at, Id expr);
    /// How many scopes out from @p at the first is that one of @p decls is seen in.
    int distance(const Context& at, const std::vector<DeclRef>& decls);
    /// The scopes that are @p scope in another reading of the file or another
    /// branch: `begin : g` after an `if` and after its `else`.
    const std::vector<ScopeRef>& twins(ScopeRef scope);
    /// The declarations of @p name in @p shard that are written at @p line and @p col.
    std::span<const Id> declared_at(uint32_t shard, Id name, int line, int col);
    /// Why @p family cannot be told to be all that has to change.
    void incomplete(References& result, std::string_view name);
    /// The classes above @p cls that declare a virtual @p name.
    std::vector<ScopeRef> virtual_above(ScopeRef cls, std::string_view name);
    /// The classes whose methods @p name override each other, each with the ones
    /// right above or below it.
    const std::map<ScopeRef, std::vector<ScopeRef>>& overrides(std::string_view name);

    const Project& project_;
    const For purpose_;
    bool leads() const { return purpose_ == For::Definition || purpose_ == For::Completion; }
    int depth_{0};
    std::set<Env> envs_;
    std::map<std::pair<Context, Id>, Type> types_;
    std::map<std::pair<Context, Id>, Type> values_;
    std::map<std::pair<ScopeRef, EnvPtr>, Type> bases_;
    std::map<std::pair<ScopeRef, EnvPtr>, Lineage> lineages_;
    // The names are the resolver's own: it answers more than one request, and
    // what a request asks about goes away with it.
    std::map<std::tuple<ScopeRef, EnvPtr, std::string, bool>, Found, std::less<>> members_;
    std::map<std::tuple<DeclRef, std::string, bool>, Found, std::less<>> open_members_;
    std::map<DeclRef, std::vector<Type>> possible_;
    std::map<std::string, Found, std::less<>> packaged_;
    std::map<std::string, Found, std::less<>> upward_;
    std::map<ScopeRef, std::vector<ScopeRef>> twins_;
    /// For twins(): by shard and scope, the first declaration that opens it.
    std::map<uint32_t, std::vector<Id>> openers_;
    /// For declared_at(): the declarations of a name in a shard, by line and column.
    std::map<std::pair<uint32_t, Id>, std::vector<Id>> by_place_;
    std::map<std::string, std::map<ScopeRef, std::vector<ScopeRef>>> overrides_;
    /// Questions being answered that were asked again meanwhile.  What was found
    /// with one of them open is not kept.
    /// Of a type parameter: a member of it, or its types.  Of a class: its base.
    using Question =
        std::variant<std::tuple<DeclRef, std::string, bool>, std::pair<ScopeRef, EnvPtr>>;
    std::set<Question> asked_again_;
    std::set<Question> working_;
};

} // namespace names
