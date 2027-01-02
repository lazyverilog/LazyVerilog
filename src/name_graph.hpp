#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace slang::syntax {
class SyntaxTree;
}

/// What a file writes, before anything is resolved: its scopes, declarations and
/// uses of names, with what stands before each use.  See
/// docs/dev/name-resolution.md.  Nothing here depends on another file.
namespace names {

using Id = uint32_t;
inline constexpr Id kNone = ~Id(0);

/// Types and receivers alike, as small shared trees.  `base` is what the node is
/// about; `args` the first of a chain of Arg nodes.
enum class ExprKind : uint8_t {
    Name,       ///< `a`, looked up from the scope of the use
    TypeName,   ///< the same where only a type or a design unit can stand
    Member,     ///< `base.name`
    Scoped,     ///< `base::name`
    Select,     ///< `base[i]`
    Call,       ///< `base(...)`
    Specialize, ///< `base #(args)`
    Arg,        ///< one of a chain: `name` when given by name, `base`, `args` the next
    Key,        ///< what indexes `base`: `i` of `foreach (base[i])`
    Object,     ///< a value of type `base`: a cast, `C c = new(...)`
    TypeOf,     ///< `type(base)`
    /// What a call of `base` takes as the argument `name`, or as `#2`, the third.
    Formal,
    Scope,        ///< the struct or union written here; `base` is its scope
    AnyInterface, ///< of a port `interface p`: which is said where it is connected
    Builtin,      ///< `int`, `logic [3:0]`, a literal
    Enum,         ///< the enum written here, the type of its members; `name` is its number
    This,         ///< `base` is Local for `local::this`
    Super,
    Unit,  ///< `$unit`
    Root,  ///< `$root`
    Local, ///< `local::` in a `with` clause
    Other, ///< an expression no receiver is made of
};

struct Expr {
    ExprKind kind{ExprKind::Other};
    Id name{kNone}; ///< a string
    Id base{kNone};
    Id args{kNone};
    bool operator==(const Expr&) const = default;
};

enum class ScopeKind : uint8_t {
    Unit,
    Package,
    Module, ///< a program as well
    Interface,
    Class,
    Subroutine, ///< also a property, a sequence, a `let`, a production
    Block,
    Generate,
    Struct,
    Covergroup,
    Coverpoint,
    Clocking,
    Modport,
    With, ///< `randomize() with {}`: names of the object of type `base` first
    Bind, ///< `bind m ...`: the names of `m`
    /// Opened in another file and going on in this one, which is not the text
    /// `include`d there: what it declares is not known here.
    Elsewhere,
};

struct Scope {
    ScopeKind kind{ScopeKind::Unit};
    Id name{kNone}; ///< of an unnamed one `#line:col`, so that it differs from its siblings
    Id parent{kNone};
    /// Class: what it extends.  Subroutine: `C` of the body `C::f`.  With and
    /// Bind: see ScopeKind.  Generate, around the block of a loop: its genvar,
    /// which that block has as a parameter of the same name.
    Id base{kNone};
    Id implements{kNone}; ///< chain of Arg
    /// `interface class`: it inherits from what it `implements`.
    bool is_interface{false};
    /// From its first token to where its last one starts, as Use::line and col; 0 of one
    /// that is opened in another file.
    std::pair<int, int> begin, end;
    bool operator==(const Scope&) const = default;
};

enum class DeclKind : uint8_t {
    Module,
    Interface,
    Package,
    Class,
    Typedef,
    ForwardTypedef,
    TypeParameter, ///< `type` its default
    Parameter,
    Variable, ///< a net, a class property, a struct member
    Port,
    Formal,
    Local, ///< of a block or a subroutine, visible from where it is declared
    Genvar,
    Subroutine,
    Prototype, ///< `extern function`
    Constraint,
    EnumMember,
    Instance,
    Block, ///< a named block, a generate block or a statement label
    Clocking,
    ClockVar,
    Modport,
    ModportPort, ///< `.p(expr)` of a modport
    Covergroup,
    Coverpoint, ///< a cross and a bin as well
    Iterator,   ///< `x` of `find(x) with (...)`
};

/// What the source calls a declaration where its kind does not tell.
enum class Word : uint8_t { None, Function, Task, Localparam, Net, Program };

/// A part of a declaration.  Where it is, is said from the name on, so that an edit
/// elsewhere in the file leaves it.  Of a name that a macro's text writes or takes as an
/// argument it is what the macro makes of it, a string.
struct Text {
    Id at{0};         ///< bytes from the start of the name, modulo 2^32: `from()`
    uint32_t size{0}; ///< kNone: `at` is a string
    bool made() const { return size == kNone; }
    int32_t from() const { return int32_t(at); }
    bool operator==(const Text&) const = default;
};

struct Decl {
    DeclKind kind{DeclKind::Variable};
    Word word{Word::None};
    bool has_default{false}; ///< of a formal: a call may leave it out
    Id name{kNone};
    Id scope{kNone};
    Id type{kNone};  ///< an Expr; of a subroutine what it returns
    Id inner{kNone}; ///< the scope it opens
    uint8_t dims{0}; ///< dimensions an index selects from
    bool made{false}; ///< put together by the macro call it is at, see Pasted
    uint16_t place{0}; ///< of a type parameter or a formal, among those a call gives
    /// Chain of Arg, one for each of `dims`, when one of them is indexed by a
    /// type of the project: `int count[key_t]`.
    Id keys{kNone};
    bool is_virtual{false};
    bool is_static{false};
    bool is_extern{false}; ///< its body is elsewhere
    Id macro{kNone};       ///< the macro whose own text writes the name
    uint32_t file{0};      ///< of the position; of the macro's text when `macro`
    int line{0};           ///< 1-based
    int col{0};
    /// The macro call that wrote the name or put it together; 0 of another name.
    int call_line{0}, call_col{0};
    std::pair<int, int> call() const { return {call_line, call_col}; }
    /// What says what it is: `input logic [3:0]` of each of `input logic [3:0] a, b`,
    /// what a function returns, the name of the type of an enum member.
    Text head;
    Text dimensions; ///< behind the name
    Text value;      ///< its default, without the `=`
    bool operator==(const Decl&) const = default;
};

enum class Role : uint8_t {
    Plain,
    Path, ///< the first name of `a.b`, which can be an instance further up
    Type, ///< where only a type or a design unit can stand
    Member,
    Scoped,
    /// `.a(1)`; `qualifier` is the callee.  Here and of a Parameter `name` is empty when
    /// nothing is written right behind the dot, as of an Unwritten.
    Argument,
    Port,       ///< `.p(x)`; `qualifier` is the module
    Parameter,  ///< `#(.W(4))`; `qualifier` is the class or module
    EndLabel,   ///< `endclass : c`; names the scope it is in
    PatternKey, ///< `'{id: 1}`; `qualifier` the value it fills, when known
    /// `.*`; `name` is empty and `qualifier` a Call of the module, with an Arg for
    /// each port connected by name.
    Wildcard,
    /// In the arguments of a macro nobody expanded.  What the macro makes of them
    /// is not known: `imm` of `RANDOMIZE_WITH(item, imm == 1;) is a member of
    /// `item`.  `qualifier` is a chain of Arg, the arguments that are values.
    Given,
    New,     ///< the `new` of a call; `qualifier` is the callee
    Foreign, ///< a name of C: `import "DPI-C" name = function int f();`
    /// Skipped by the parser after a syntax error: what it means is a guess.
    Skipped,
    /// Nothing is written right behind `a.` or `a::`: what the parser took for the
    /// name, if anything, stands apart.  `name` is empty, `qualifier` a Member or
    /// Scoped of an empty name, and the position right after the dot.
    Unwritten,
    /// A place the builder has no rule for.  Of a name the parser skipped, `qualifier` is
    /// the Member or Scoped it is, when what stands before the dot is known.
    Unhandled,
};

/// Whether a use of @p role can be of no name: nothing is written behind a dot.
constexpr bool can_be_empty(Role role) {
    return role == Role::Unwritten || role == Role::Argument || role == Role::Parameter;
}

/// How the use spells the name; see RefForm.
enum class Form : uint8_t { Plain, ImplicitPortName, ImplicitPortValue };

struct Use {
    Id name{kNone};
    Id scope{kNone};
    Id qualifier{kNone};
    Role role{Role::Plain};
    Form form{Form::Plain};
    bool made{false}; ///< put together by the macro call it is at, see Pasted
    Id macro{kNone};  ///< the macro whose own text writes it; the position is the call's
    int line{0};      ///< 1-based
    int col{0};
    bool operator==(const Use&) const = default;
};

struct Import {
    Id scope{kNone};
    Id package{kNone}; ///< kNone: `export *::*`, of all that is imported here
    Id item{kNone};    ///< kNone: `*`
    bool exported{false};
    int line{0};
    int col{0};
    bool operator==(const Import&) const = default;
};

/// A specialization and the scope its arguments are looked up from.
struct Specialized {
    Id expr{kNone};
    Id scope{kNone};
    bool operator==(const Specialized&) const = default;
};

/// An `include and the scope its text goes into.
struct Included {
    uint32_t file{0};
    Id scope{kNone};
    bool operator==(const Included&) const = default;
};

/// An argument that a macro makes a part of another token: `get_``A`, `8'h``A`.
struct Pasted {
    int line{0};
    int col{0};
    Id name{kNone}; ///< the name that is made, or kNone for what is no name
    int call_line{0}, call_col{0};
    uint32_t offset{0}; ///< of the argument in the name
    auto operator<=>(const Pasted&) const = default;
    std::pair<int, int> at() const { return {line, col}; }
    std::pair<int, int> call() const { return {call_line, call_col}; }
};

/// How a name is behind what it is one of.
enum class By : uint8_t {
    Dot,            ///< `base.x`
    Scope,          ///< `base::x`
    Call,           ///< `base(.x(1))`
    Specialization, ///< `base #(.x(1))`, of a module as well
};

/// One file.  Scope 0 is where its text stands: outside everything, or in the
/// scope that `include`s it.
struct Graph {
    std::vector<std::string> strings; ///< sorted
    std::vector<std::string> files;   ///< the uris `Decl::file` and `Included::file` are of
    std::vector<Expr> exprs;
    std::vector<Scope> scopes;
    std::vector<Decl> decls;     ///< by name, then scope
    std::vector<Use> uses;       ///< by name
    std::vector<Import> imports; ///< by scope
    /// Every `C #(...)`, for what a type parameter can be.
    std::vector<Specialized> specialized;
    std::vector<Included> includes;
    /// Macros this file calls that nothing it read defines, sorted.
    std::vector<std::string> unexpanded;
    /// Sorted.  What is written there is no use, unless there is one as well.
    std::vector<Pasted> pasted;

    std::string_view text(Id id) const {
        return id == kNone ? std::string_view{} : std::string_view(strings[id]);
    }
    /// The name @p scope is given, or nothing.
    std::string_view name_of(const Scope& scope) const {
        const auto name = text(scope.name);
        return name.starts_with('#') ? std::string_view{} : name;
    }
    /// The id of @p name, or kNone when this file does not write it.
    Id find(std::string_view name) const;
    /// The declarations of @p name in @p scope.
    std::pair<const Decl*, const Decl*> declared(Id scope, Id name) const;
    /// Every declaration of @p name.
    std::pair<const Decl*, const Decl*> declared(Id name) const;
    std::pair<const Use*, const Use*> used(Id name) const;
    std::pair<const Import*, const Import*> imported(Id scope) const;
    /// What the name of a use stands behind, and by what.
    struct Behind {
        Id base{kNone}; ///< none: behind nothing, or not known
        By by{By::Dot};
    };
    Behind behind(const Use& use) const;
    /// The innermost scope around a place.
    Id scope_at(std::pair<int, int> place) const;
    bool operator==(const Graph&) const = default;
};

struct FileGraph {
    std::string uri;
    std::shared_ptr<const Graph> graph;
};

/// Offsets in the text a tree was made of.
struct CallText {
    size_t start{0}, end{0};
};

/// The graph of every file @p tree read, or of each of @p only and in its order.
/// @p calls: where the text of the tree calls macros nobody expanded, written as
/// system tasks.  Without them, a name the parser skipped after a syntax error is
/// taken to mean what it would where it stands.
std::vector<FileGraph> build(const slang::syntax::SyntaxTree& tree,
                             std::span<const std::string> only = {},
                             const std::vector<CallText>* calls = nullptr);

} // namespace names
