#pragma once
#include <algorithm>
#include <functional>
#include <iterator>
#include <optional>
#include <span>
#include <memory>
#include <mutex>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace slang::syntax {
class SyntaxTree;
}

using SourceFileID = uint32_t;
inline constexpr SourceFileID kInvalidSourceFileID =
    std::numeric_limits<SourceFileID>::max();

/// Compact deterministic identity for a semantic-ish SystemVerilog symbol.
///
/// The project index stores this instead of using raw names as identities.  The
/// canonical spelling is still kept next to references for diagnostics/tests,
/// but hot lookup and equality are two integer comparisons.
///
/// This is intentionally a syntactic semantic ID, not an elaborated design ID:
///
///   module_signal::memory_top::state
///   module::memory
///   port::memory::clk
///
/// That makes it usable while code is partially broken and avoids keeping full
/// project ASTs alive.  The hashing routine is local and deterministic; it can
/// be replaced by XXH3_128 later without changing the data model.
struct SymbolID {
    uint64_t lo{0};
    uint64_t hi{0};

    constexpr bool empty() const { return lo == 0 && hi == 0; }
    constexpr explicit operator bool() const { return !empty(); }
    constexpr bool operator==(const SymbolID&) const = default;

    static SymbolID from_canonical(std::string_view canonical) {
        if (canonical.empty())
            return {};

        // Two seeded FNV-1a streams.  FNV is not chosen as the final hash
        // recommendation; it is a tiny deterministic bootstrap so the index can
        // move from string identity to compact 128-bit identity immediately.
        // Performance-wise this is already far below parse/index walking cost.
        uint64_t h1 = 14695981039346656037ull;
        uint64_t h2 = 1099511628211ull ^ 0x9e3779b97f4a7c15ull;
        for (unsigned char c : canonical) {
            h1 ^= c;
            h1 *= 1099511628211ull;
            h2 ^= static_cast<unsigned char>(c + 0x9d);
            h2 *= 14029467366897019727ull;
        }
        if (h1 == 0 && h2 == 0)
            h2 = 1;
        return SymbolID{h1, h2};
    }
};

struct SymbolIDHash {
    size_t operator()(const SymbolID& id) const {
        return static_cast<size_t>(id.lo ^ (id.hi + 0x9e3779b97f4a7c15ull +
                                            (id.lo << 6) + (id.lo >> 2)));
    }
};

struct PortEntry {
    std::string name;
    SourceFileID file_id{kInvalidSourceFileID};
    std::string direction; // input/output/inout/ref/parameter/localparam
    std::string type;
    // Complete datatype / net declaration prefix for command/UI metadata. This
    // may include a net kind that `type` omits for display compatibility, for
    // example `wire [5:0]` for `input wire [5:0] a`.
    std::string decl_type;
    // Datatype to use when synthesizing an internal bridge signal. This is
    // derived from slang syntax facts, not from string inspection. Net ports
    // become variables, for example `output wire [5:0] o` -> `logic [5:0] s`.
    std::string signal_decl_type;
    // Default value text for parameter/localparam ports (empty for regular ports).
    std::string default_value;
    int line{0}; // 1-based, 0 if unknown
    int col{0};  // 0-based
};

struct ModportEntry {
    std::string name;
    SourceFileID file_id{kInvalidSourceFileID};
    int line{0};
    int col{0};
};

/// One position of a module's header port list.
struct PortSlot {
    /// As written, so an escaped name keeps its `\`.  Empty for a position no
    /// name reaches: `a[3:0]`, `{a, b}` or nothing in a non-ANSI list.
    std::string name;
    /// The port has a default value, which a blank position takes.
    bool has_default{false};

    bool operator==(const PortSlot&) const = default;
};

/// Whether a positional connection list can be written against a PortOrder.
enum class PortOrderStatus : uint8_t {
    Broken,            ///< not read, or the header has a syntax error or unknown macro
    Known,             ///< `slots` is the header's list
    ConditionalPorts,  ///< an `ifdef in the port list
    ConditionalModule, ///< an `ifdef branch that was not taken declares the module
    IncludedPorts,     ///< an `include in the port list
    MacroPorts,        ///< a macro writes a port or a separator, or nothing, in the list
    PragmaPorts,       ///< a translate_off or translate_on comment in the port list
    NotListed,         ///< the body declares a port the header does not list, or `(.*)`
    Duplicate,         ///< a name is listed twice
};

/// The order positional connections take: the header's list, which is not the
/// order of ModuleEntry::ports when the body declares them.
struct PortOrder {
    PortOrderStatus status{PortOrderStatus::Broken};
    std::vector<PortSlot> slots; ///< empty unless Known

    bool operator==(const PortOrder&) const = default;
};

/// How a module's own always blocks use one of its ports as an edge.
enum EdgeRole : uint8_t {
    kClockPosedge = 1,
    kClockNegedge = 2,
    kResetHigh = 4, ///< asynchronous, `posedge rst`
    kResetLow = 8,  ///< asynchronous, `negedge rst_n`
    kResetLoads = 16,       ///< the reset branch takes a signal: it may be a load
    kResetContradicts = 32, ///< `negedge rst` where the code tests `if (rst)`
};

struct PortEdge {
    std::string port;
    uint8_t roles{0}; ///< of EdgeRole

    bool operator==(const PortEdge&) const = default;
};

/// A port handed on to an instance with `.name`, which InstanceEntry records
/// without a signal.
struct PortHandOver {
    std::string port;
    std::string module;
    int position{-1}; ///< in a positional list; -1: handed to the port of its name

    bool operator==(const PortHandOver&) const = default;
};

/// What a module's body is, where the statements prove it.  Never from a name.
enum class ModulePattern : uint8_t {
    Other,
    Fifo,      ///< a memory with its own write and read pointer, one clock
    AsyncFifo, ///< the same with a clock for each pointer
    FlopChain, ///< nothing but `chain_in` through flops in a row to `chain_out`
    HasFifo,      ///< a Fifo beside other things
    HasAsyncFifo, ///< an AsyncFifo beside other things
};

/// Facts the diagram marks an instance with.  See module_facts.hpp.
struct ModuleFacts {
    std::vector<PortEdge> edges;
    std::vector<PortHandOver> handed_over;
    ModulePattern pattern{ModulePattern::Other};
    std::string depth; ///< flops of the chain, a number or the text of a range
    std::string chain_in;
    std::string chain_out;
    std::string chain_clock;

    bool operator==(const ModuleFacts&) const = default;
};

struct ModuleEntry {
    std::string name;
    SourceFileID file_id{kInvalidSourceFileID};
    int line{0}; // 1-based, 0 if unknown
    int col{0};  // 0-based
    // Edit-oriented source facts derived from the current-file AST or from a
    // closed-file SyntaxIndex shard.  These are intentionally small ranges, not
    // retained AST nodes, so cross-file edit features can follow the project
    // model: current files use AST snapshots, closed project files use index
    // facts.  Lines here are 0-based because they feed LSP TextEdit ranges.
    int header_semi_line{-1};
    int header_semi_col{-1};
    bool has_port_list{false};
    bool ansi_port_list{false};
    bool port_list_has_ports{false};
    int port_list_close_line{-1};
    int port_list_close_col{-1};
    std::vector<PortEntry> ports;
    std::vector<ModportEntry> modports;
    std::unordered_map<std::string, size_t> port_by_name;
    PortOrder port_order; // stays Broken for a package
    ModuleFacts facts;    // empty for a package
};

struct NamedPortConn {
    std::string port_name;
    std::string signal_name;
    SourceFileID file_id{kInvalidSourceFileID};
    int line{0};
    int col{0};
    int hint_col{0};
};

struct InstanceEntry {
    std::string module_name;
    std::string instance_name;
    std::string parent_module;
    SourceFileID file_id{kInvalidSourceFileID};
    int line{0};
    int start_line{0}; // 0-based
    int end_line{0};   // 0-based
    std::vector<NamedPortConn> connections;
};

// ── New symbol types for completion ───────────────────────────────────────────

struct FieldEntry {
    std::string name;
    std::string type; // syntactic type text (best-effort)
    SourceFileID file_id{kInvalidSourceFileID};
    int line{0};
    int col{0};
};

struct MethodEntry {
    std::string name;
    std::string return_type;
    // Declared formals exactly as written, parentheses included ("(int a, ref b)"),
    // empty when the declaration has no port list.
    //
    // A closed project file keeps no AST, so a call into another file has no
    // parameter list to read anywhere else.  ValueEntry::signature already
    // carries the same fact for module- and package-level subroutines; this is
    // the class-method half of it, kept as the raw text so indexing pays one
    // render and the request path only formats it.
    std::string params;
    bool is_task{false};
    SourceFileID file_id{kInvalidSourceFileID};
    int line{0};
    int col{0};
};

/// One `#(...)` slot of a class: a declared parameter (`value` its default) or
/// an argument of the `extends` clause (`name` empty when it is positional).
struct ClassParamEntry {
    std::string name;
    std::string value;
};

struct ClassEntry {
    std::string name;
    SourceFileID file_id{kInvalidSourceFileID};
    std::string base_class; // empty if no extends clause
    std::string parent_scope; // package/class scope when known
    std::vector<FieldEntry> fields;
    std::vector<MethodEntry> methods;
    int line{0};
    int col{0};
    /// `class C #(type REQ = item, int N = 4)`, in declaration order.  A closed
    /// base class keeps no tree, so this is where `REQ` is mapped back to the
    /// argument a subclass's `extends C #(...)` gave it.
    std::vector<ClassParamEntry> params;
    /// The arguments of this class's own `extends X #(...)`, in order.
    std::vector<ClassParamEntry> base_args;
    /// Bare names of the interface classes it `implements`, or an interface
    /// class `extends`.
    std::vector<std::string> implements;
};

struct EnumMemberEntry {
    std::string name;
    SourceFileID file_id{kInvalidSourceFileID};
    int line{0};
    int col{0};
};

struct TypedefEntry {
    std::string name;
    std::string resolved; // best-effort one-step type name
    std::string parent_scope; // package/class scope when known
    SourceFileID file_id{kInvalidSourceFileID};
    bool is_enum{false};
    bool is_struct{false};
    std::vector<EnumMemberEntry> enum_members;
    std::vector<FieldEntry> fields;
    int line{0};
    int col{0};
};

struct MacroEntry {
    std::string name;
    SourceFileID file_id{kInvalidSourceFileID};
    bool is_function_like{false};
    std::vector<std::string> params;
    int line{0};
    int col{0}; // 0-based UTF-16 column of the name
    // Replacement text as hover shows it (macro_body_text()).  A closed file
    // keeps no tree, so this is the only place hover can read it from.
    std::string body;

    bool operator==(const MacroEntry&) const = default;
};

struct ValueEntry {
    std::string name;
    std::string type;
    std::string kind; // variable/net/function/task/parameter/localparam/port
    std::string parent_scope; // module/interface/package/class name when known
    // Label of the named generate block this declaration sits directly inside,
    // empty otherwise.  `g_lane[0].acc` addresses the block, so a file that
    // only instantiates the module still has to name the right `acc`; the
    // identity for those is `module_signal::<parent_scope>.<generate_label>`.
    std::string generate_label;
    // Initializer text for parameter/localparam kinds (empty for other kinds).
    // Mirrors PortEntry::default_value so hover can render `int = 8`.
    std::string default_value;
    SourceFileID file_id{kInvalidSourceFileID};
    // 1-based lexical visibility range for block-local declarations.  A zero
    // range means the symbol is visible throughout parent_scope.
    int scope_start_line{0};
    int scope_end_line{0};
    int line{0};
    int col{0};
    // Pre-formatted doc for function/task hover (empty for other kinds).
    // Format: "```\n[function|task] [return_type] name(params)\n```"
    std::string signature;
};

struct ImportEntry {
    std::string package_name;
    std::string symbol_name; // empty when wildcard == true
    bool wildcard{false};
    std::string parent_scope; // empty means compilation-unit import
    SourceFileID file_id{kInvalidSourceFileID};
    // Visibility range: 1-based lines, 0-based UTF-16 columns, end exclusive.
    // end_line == 0 means visible to end of file.  Columns tell apart design
    // units that share a line.
    // shortcut: positions are in the spelling (asking) file's coordinates and may not match file_id in a fragment header's shard (split_by_source_file()); upgrade if a request path ever reads shard import positions.
    int start_line{0};
    int end_line{0};
    int start_col{0};
    int end_col{0};
};

/// Whether @p imp is in effect at 1-based @p line, 0-based @p col.
inline bool import_in_effect_at(const ImportEntry& imp, int line, int col) {
    if (imp.start_line > 0 && std::pair{line, col} < std::pair{imp.start_line, imp.start_col})
        return false;
    return imp.end_line == 0 || std::pair{line, col} < std::pair{imp.end_line, imp.end_col};
}

/// The imports of @p imports in effect at 1-based @p line, 0-based @p col.
inline std::vector<ImportEntry> imports_in_effect_at(const std::vector<ImportEntry>& imports,
                                                     int line, int col) {
    std::vector<ImportEntry> out;
    std::copy_if(imports.begin(), imports.end(), std::back_inserter(out),
                 [&](const ImportEntry& imp) { return import_in_effect_at(imp, line, col); });
    return out;
}

/// Which half of an implicit `.p,` port connection an occurrence stands for.
/// Plain covers every ordinary identifier, including the explicit `.p(expr)`
/// form, which already spells both halves and needs no expansion.
enum class RefForm : uint8_t {
    Plain,
    ImplicitPortName,  ///< `.p,` reached as the instantiated module's port
    ImplicitPortValue, ///< `.p,` reached as the enclosing module's signal
    /// A `name:` member reached through a virtual interface handle
    /// (`vif.cb.addr`): an interface item, never a class member.  Spelled like
    /// Plain in the source; find_references() reports it as Plain.
    ViaInterface,
};

struct ReferenceEntry {
    std::string name;
    // Actual source file for this occurrence when the token came from another
    // file via `include`.
    //
    // A project index shard is keyed by the file that was parsed, but slang's
    // SyntaxTree may contain tokens from included headers:
    //
    //     a.sv        `include "defs.svh"
    //     defs.svh    task add_number; endtask
    //
    // If we report the shard URI (`a.sv`) for every occurrence, the line/column
    // from `defs.svh` points at unrelated text in `a.sv`.  Keep the actual URI
    // here as a compact FileID so reference results can jump to the real
    // header location. Invalid means "use the shard/open-document URI" for
    // older/synthesized entries.
    SourceFileID file_id{kInvalidSourceFileID};
    // Stable-enough syntactic semantic identity used by the project index.
    //
    // References in closed project files cannot be re-resolved through a live
    // AST on every request.  A plain name match is too broad:
    //
    //     module cpu(input clk); endmodule
    //     module uart(input clk); endmodule
    //
    // Searching references to cpu.clk must not return uart.clk just because the
    // spelling is the same.  `symbol_id` therefore stores the compact hash of
    // a resolved canonical owner path when parser context makes it available,
    // for example:
    //
    //     module:memory
    //     port:memory:clk
    //     param:memory:DEPTH
    //
    // Some identifiers are still not semantically resolved by the lightweight
    // index.  Those keep the conservative fallback form `name:<identifier>`.
    SymbolID symbol_id;
    // Debug / migration spelling for `symbol_id`.
    //
    // Keep this non-authoritative string while the codebase migrates away from
    // string IDs.  It makes tests and logs understandable and lets us recognize
    // unresolved fallback IDs (`name:<identifier>`) without reversing a hash.
    std::string symbol_debug;
    int line{0};    // 1-based, 0 if unknown
    int col{0};     // 0-based
    int end_col{0}; // 0-based exclusive
    // How the occurrence spells the symbol.  `.p,` in a port connection list is
    // shorthand for `.p(p)`: one token that is both a port name and a
    // same-spelled signal reference.  A rename changes one of those meanings, so
    // the token has to be rewritten as the expanded `port(net)` form rather than
    // replaced -- after the rename the two halves no longer spell alike.
    //
    // Deciding this in the index rather than by looking at source text is what
    // keeps closed files working: rename must emit edits for files that were
    // never parsed, and a shard retains no source text.
    RefForm form{RefForm::Plain};
};

// ─────────────────────────────────────────────────────────────────────────────

enum class IndexDepth {
    Full,         ///< Everything — used for explicit full-index builds.
    Declarations, ///< Skips two expensive full-tree walks:
                  ///<   - LocalVariableVisitor (block-local vars inside
                  ///<     always/initial/function bodies)
                  ///<   - collect_imports (package import declarations)
                  ///< Still collects: modules, ports, instances, modports,
                  ///< module-level data/function members, classes, typedefs,
                  ///< package symbols, and macros.
                  ///< Used for .f extra-file states.
};

/// Key for the package-scoped lookup maps below.
///
/// The "package\nsymbol" spelling matches the `package_values` convention
/// already used by collect_combined_occurrences() in syntax_index_shared.cpp.
inline std::string package_scoped_key(std::string_view package, std::string_view symbol) {
    std::string key(package);
    key += '\n';
    key.append(symbol);
    return key;
}

/// `pa::base_t #(x)` as a package_scoped_key() (`pa\nbase_t`); empty when
/// @p written has no package qualifier.
std::string package_scoped_name(std::string_view written);

/// A module name declared in an `ifdef branch that was not taken.  The module
/// another file declares under that name is then one of two.
struct SkippedModuleEntry {
    std::string name;
    SourceFileID file_id{kInvalidSourceFileID};

    bool operator==(const SkippedModuleEntry&) const = default;
};

namespace names {
struct Graph;
}

struct SyntaxIndex {
    // Per-index file table.  All source-backed entries store SourceFileID
    // instead of repeating URI strings.  IDs are local to this index's table.
    std::vector<std::string> source_files;
    // Reverse table for intern_source_file().  This keeps per-token and
    // per-reference file attribution O(1) instead of linearly scanning
    // source_files as the shard grows.
    std::unordered_map<std::string, SourceFileID> source_file_ids;
    // Files loaded through `include while parsing this shard, represented as
    // normalized file:// URIs.  The owning parsed file itself is excluded.
    // Analyzer uses this for event-driven dependent reindexing: when a header
    // changes, only shards that actually included that header are reparsed.
    std::vector<std::string> include_dependencies;

    // Modules (also used for interface/package declarations — see interface_names / package_names)
    std::vector<ModuleEntry>   modules;
    std::vector<InstanceEntry> instances;
    std::unordered_map<std::string, size_t> module_by_name;

    std::vector<SkippedModuleEntry> skipped_modules;

    // Names that are interfaces (subset of module_by_name keys)
    std::unordered_set<std::string> interface_names;
    // Names that are packages (subset of module_by_name keys)
    std::unordered_set<std::string> package_names;
    // Package name → exported symbol names (functions, typedefs, params, etc.)
    std::unordered_map<std::string, std::vector<std::string>> package_symbols;

    // Classes
    std::vector<ClassEntry> classes;
    std::unordered_map<std::string, size_t> class_by_name;

    // Typedefs (including enum typedefs with their members)
    std::vector<TypedefEntry> typedefs;
    std::unordered_map<std::string, size_t> typedef_by_name;

    // Macros (`define entries)
    std::vector<MacroEntry> macros;

    // Values visible to completion: module/package variables, nets, parameters,
    // functions, tasks, and ports. This is a lightweight syntactic index; it is
    // not a full semantic symbol table, but it gives completion enough local
    // scope/type facts for common RTL editing.
    std::vector<ValueEntry> values;

    // Package imports visible to identifier completion.  These are syntactic
    // facts from PackageImportDeclarationSyntax, not preprocessor-expanded
    // semantic imports.  Completion uses them to avoid flattening package
    // libraries such as UVM into files that did not import them.
    std::vector<ImportEntry> imports;

    // Package-scoped lookup for qualified names (`pkg::WIDTH`, `pkg::byte_t`,
    // `pkg::my_class`).  Keyed by package_scoped_key(); values are indices into
    // `values` / `typedefs` / `classes`.
    //
    // The bare-name `typedef_by_name` / `class_by_name` maps cannot serve this
    // role: they are first-wins, so two packages declaring the same type name
    // would resolve `pkg_b::foo_t` to pkg_a's declaration.  Qualified resolution
    // must be exact, and must stay O(1) because it runs on the request path for
    // every identifier that fails earlier resolution.
    std::unordered_map<std::string, size_t> package_value_by_scoped_name;
    std::unordered_map<std::string, size_t> package_type_by_scoped_name;
    std::unordered_map<std::string, size_t> package_class_by_scoped_name;

    // Identifier occurrences for scalable cross-file references / rename.
    // These are syntactic occurrences, not a full semantic xref graph.  Current
    // and open files still validate through AST resolution; closed project files
    // use this compact occurrence index until a richer resolved-reference index
    // is available.
    std::vector<ReferenceEntry> references;

    /// The scopes, declarations and uses this file writes, for find-references and
    /// rename; see docs/dev/name-resolution.md.  File ids are of this index.
    /// Null in an index of an open buffer, whose graph its DocumentState keeps.
    std::shared_ptr<const names::Graph> names;

    /// Names this file writes that `references` has no occurrence of here: in the
    /// arguments of a macro nothing expanded, or switched off.  Sorted.  A search
    /// for a name reads the files that write it, and no other.
    std::vector<std::string> unlisted_names;
    /// False for an index of an open buffer, whose text is at hand.
    bool lists_unlisted_names{false};

    /// Build index from a parsed SyntaxTree.
    /// @param source  the source text that produced @p tree (used for line-number lookup).
    /// @param restrict_to_uri  when non-empty, index only entries originating in
    ///        that file.  The project indexer uses this to give each `include`d
    ///        header one shard of its own instead of rebuilding the header's
    ///        declarations and occurrences inside every file that includes it.
    ///        Empty (the default) indexes every buffer the tree covers, which is
    ///        what live current-file builds want.
    static SyntaxIndex build(const slang::syntax::SyntaxTree& tree, std::string_view source = {},
                             IndexDepth depth = IndexDepth::Full,
                             std::string_view restrict_to_uri = {});

    /// Split this index into one shard per URI in @p uris, keeping each entry
    /// with the file it originated in and dropping entries from files not
    /// listed.  Shards come back in the order of @p uris; a URI this index
    /// never saw yields an empty shard.
    ///
    /// This exists so a set of `include`d headers can be sharded from one walk
    /// of the including file's tree.  Calling build() once per header instead
    /// costs O(headers x includer) — a package that `include`s its whole
    /// library, which is how UVM is written, made that the dominant term of
    /// project start-up.  See PERF.md round 8.
    ///
    /// Scope context that is not itself file-attributed — the set of package
    /// names, and the package-scoped lookup keys — is carried into every shard
    /// that keeps an entry, because a class declared in a header is still a
    /// member of the package the includer opened.
    std::vector<SyntaxIndex> split_by_source_file(const std::vector<std::string>& uris) const;

    SourceFileID intern_source_file(std::string uri);
    std::string source_uri(SourceFileID file_id) const;
};

struct ProjectIndexModuleRef {
    std::shared_ptr<const SyntaxIndex> shard;
    size_t module_index{0};
    /// Index into ProjectIndexSnapshot::shards of the file this declaration was
    /// found in, for the duplicate-name tie-break; resolve it with
    /// ProjectIndexSnapshot::module_path().  A slot rather than the path itself
    /// because every module in a file would otherwise copy the same string, and
    /// a per-declaration allocation on the publish path is what shows up in
    /// maxRSS on a large project.
    size_t shard_slot{0};
};

/// A project's macros, one per name, the first in shard order (headers first).
struct ProjectMacros {
    /// The shards they were read from, in order.  A later snapshot whose
    /// project shards are these, or hold equal macros, reuses this answer as
    /// is; holding them also keeps the entries below alive.
    std::vector<std::shared_ptr<const SyntaxIndex>> shards;
    std::vector<const MacroEntry*> in_order;

    /// Sort orders of in_order, as indices into it: a later answer whose names
    /// are the same sequence shares them instead of sorting again.
    struct Order {
        /// Indices by name with case folded (prefix_score()'s folding).
        std::vector<uint32_t> by_folded;
        /// The folded names, in by_folded's order.
        std::vector<std::string> folded;
        /// Indices by name.
        std::vector<uint32_t> by_name;
    };
    std::shared_ptr<const Order> order;

    /// The part of order->by_folded whose names start with @p prefix, case
    /// folded: a binary search.
    std::span<const uint32_t> prefix_range(std::string_view prefix) const;
};

/// A member a class inherits, as completion offers it.  `depth` counts the
/// `extends` hops from the class that was asked about (its own base is 1).
struct InheritedMember {
    std::string name;
    std::string detail;
    int depth{1};
    bool is_method{false};
    bool is_task{false};
};

/// `typedef drv_base #(item_c) base_t;` outside any class of @p index: a name
/// a class may extend, or a handle may be declared with, in place of the
/// specialized class.
inline bool is_specialization_typedef(const SyntaxIndex& index, const TypedefEntry& td) {
    return td.resolved.find("#(") != std::string::npos &&
           (td.parent_scope.empty() || !index.class_by_name.count(td.parent_scope));
}

struct ProjectIndexSnapshot {
    struct Shard {
        std::string path;
        std::string uri;
        std::shared_ptr<const SyntaxIndex> index;
    };

    std::vector<Shard> shards;
    std::unordered_map<std::string, ProjectIndexModuleRef> module_by_name;

    /// Every declaration of a name that more than one file declares, the one in
    /// module_by_name included.  Empty for the overwhelming majority of names,
    /// which is why it is a second map rather than a vector in the first: a
    /// project of thousands of modules would otherwise pay a heap allocation
    /// per name to express "there is exactly one of these".
    std::unordered_map<std::string, std::vector<ProjectIndexModuleRef>> module_duplicates;

    /// The files with an `ifdef branch, not taken, that declares the name.
    std::unordered_map<std::string, std::vector<std::string>> skipped_module_paths;

    /// Every class declaration by name, as (shard slot, index into its classes).
    /// Filled at publish like module_by_name: a listed file's edit republishes
    /// per keystroke, so a map built on first use would be rebuilt by the
    /// request thread every time.  A package's class is also filed under its
    /// package_scoped_key(), for a qualified `pa::base_c`; same below.
    std::unordered_map<std::string, std::vector<std::pair<size_t, size_t>>> class_slots;
    /// Every specialization typedef (`typedef drv_base #(item_c) base_t;`) by
    /// name, as (shard slot, index into its typedefs).  Class-scoped ones
    /// (`type_id`) are left out.  Filled at publish like class_slots.
    std::unordered_map<std::string, std::vector<std::pair<size_t, size_t>>> specialization_slots;
    /// The slots of the shards that define a macro, in shard order.
    std::vector<size_t> macro_shard_slots;

    /// The declaration of @p name that best answers for @p from_path, or null.
    ///
    /// SystemVerilog has no namespaces: the module name space is flat and
    /// global, so two projects open in one editor session routinely both
    /// declare `fifo`.  The index is deliberately a union across projects --
    /// splitting it is what would make the buffer you were just reading
    /// disappear when you open a second project -- so the disambiguation
    /// happens here, at the lookup, and it *ranks* rather than filters: a name
    /// only this project declares still resolves into the other one.
    ///
    /// The ranking is path proximity, which is clangd's `ProximityPaths`
    /// (FileDistance.h: "an edit-distance, where edits go up or down the
    /// directory tree").  Like clangd we take no account of semantic roots, so
    /// a tie between two files equally far away keeps the order they were
    /// indexed in.  Passing an empty @p from_path opts out and takes that
    /// first-indexed declaration.
    const ProjectIndexModuleRef* find_module(const std::string& name,
                                             std::string_view from_path = {}) const;

    /// The file @p ref was declared in, or an empty string if its slot is stale.
    const std::string& module_path(const ProjectIndexModuleRef& ref) const;

    /// The declaration of class @p name nearest @p from_path, or null.  Ranked
    /// like find_module(), never filtered: the name a class's `extends` gives
    /// can be declared by two projects at once.
    const ClassEntry* find_class(const std::string& name, std::string_view from_path) const;

    /// The specialization typedef @p name nearest @p from_path, or null; ranked
    /// like find_class().
    const TypedefEntry* find_specialization(const std::string& name,
                                            std::string_view from_path) const;

    /// The class type text @p written (`drv_base #(x)`, `pa::base_t`) names,
    /// through a specialization typedef if it is one.  The package-qualified
    /// name is asked first, then the bare one; each as a class, then as a
    /// typedef.  Null when neither finds a class.
    const ClassEntry* find_class_written(std::string_view written,
                                         std::string_view from_path) const;

    /// Fields and methods the class type text @p base_name names and its bases
    /// declare, nearest level first, a name only once (the nearest declaration
    /// wins).  Every level is resolved with find_class_written() against
    /// @p from_path, so an `extends` may name a specialization typedef.
    /// Computed on first use and kept for the life of this snapshot -- a
    /// publish replaces the snapshot, and with it the answer -- so a completion
    /// per identifier keystroke costs a map lookup, not a climb.
    std::shared_ptr<const std::vector<InheritedMember>>
    inherited_members(const std::string& base_name, std::string_view from_path) const;

    /// Every macro defined in a shard whose project root (per @p project_of,
    /// given a shard's path) is @p root, one per name.  Cached per root and
    /// @p generation (the root resolver's) like the above.  @p previous, an
    /// answer from an earlier snapshot, is returned as is when its shards hold
    /// the same macros: an edit to a file that defines none, or to an open
    /// includer, republishes the snapshot but leaves the macros, and their
    /// sort, as they were.  Same names in the same order keep the sort.
    std::shared_ptr<const ProjectMacros>
    project_macros(const std::string& root, uint64_t generation,
                   const std::function<std::string(const std::string&)>& project_of,
                   const std::shared_ptr<const ProjectMacros>& previous = nullptr) const;

  private:
    struct DerivedCache;
    /// Answers built on first use and kept for this snapshot's life.
    mutable std::once_flag derived_once_;
    mutable std::shared_ptr<DerivedCache> derived_;
    DerivedCache& derived() const;
};

/// How many leading path components @p a and @p b agree on.  Accepts either
/// separator so a Windows path and a POSIX one score the same way.
size_t shared_path_prefix_components(std::string_view a, std::string_view b);

/// How many path components @p path has.  Same separator handling.
size_t path_component_count(std::string_view path);

/// How near one candidate is to the file that asked, higher being nearer.
///
/// Two numbers, because one is not enough.  The shared prefix says how much of
/// the way down the tree the two paths travel together, and it is the primary
/// term.  On its own it cannot see how far past that point the candidate then
/// goes: against `rtl/top.sv`, both `rtl/fifo.sv` and `rtl/sub/legacy/fifo.sv`
/// share exactly `rtl`, so the sibling and the one three directories below it
/// scored the same and which won was whichever the path order happened to put
/// first.
///
/// `depth` breaks that, and only that: it is consulted when the prefixes are
/// equal, so nothing the prefix already distinguishes is reordered.  It is the
/// "down" half of clangd's FileDistance (FileDistance.h: "an edit-distance,
/// where edits go up or down the directory tree"); the "up" half is a property
/// of the asking file, identical for every candidate, so it cannot order them.
struct PathProximityScore {
    /// Leading components shared with the asking file.  More is nearer.
    size_t shared{0};
    /// Components in the candidate's own path.  Fewer is nearer, at equal
    /// `shared`.
    size_t depth{0};

    /// Nearer than.  std::greater<> reaches this, which is what lets the two
    /// ranking entry points below sort on it directly.
    bool operator>(const PathProximityScore& other) const {
        return shared != other.shared ? shared > other.shared : depth < other.depth;
    }
    bool operator==(const PathProximityScore&) const = default;
};

/// @p candidate's nearness to @p from_path.  The one place the rule is defined.
inline PathProximityScore path_proximity_score(std::string_view from_path,
                                               std::string_view candidate) {
    return {shared_path_prefix_components(from_path, candidate),
            path_component_count(candidate)};
}

/// Each element's proximity score against @p from_path, or nullopt when the
/// candidates are already in the order a ranking would put them in.
///
/// The one place that decides "does this need reordering at all".  One project
/// open -- the overwhelmingly common case -- scores every candidate identically,
/// and answering that here rather than at each caller is what keeps the two
/// ranking entry points from each deriving it their own way and drifting.
///
/// `is_sorted` rather than "all scores equal", because a candidate list that
/// already happens to descend needs no sort either, and the test costs the same.
///
/// Scoring once per candidate rather than once per comparison matters more now
/// that a score is two numbers: it is still one pass, and the sort compares the
/// precomputed pairs.
template <typename T>
std::optional<std::vector<PathProximityScore>> path_proximity_scores(std::span<const T> items,
                                                                     std::string_view from_path) {
    if (from_path.empty() || items.size() < 2)
        return std::nullopt;

    // Score once per candidate rather than once per comparison: the scoring
    // walks two paths component-wise, and a sort would call it O(n log n)
    // times on a filelist that is thousands of entries on a real design.
    std::vector<PathProximityScore> score;
    score.reserve(items.size());
    for (const auto& item : items)
        score.push_back(path_proximity_score(from_path, item.path));

    if (std::is_sorted(score.begin(), score.end(), std::greater<>()))
        return std::nullopt;
    return score;
}

/// The elements of @p items, nearest-first against @p from_path.
///
/// Every by-name search over the project's files needs this order, because
/// SystemVerilog's module/package namespace is flat and global while the index
/// is a union across every open project: two projects open at once routinely
/// both declare `fifo`, and the scans that consume this take the first match
/// they meet.  Ordering the candidates is therefore the whole disambiguation --
/// a scan written as "first match wins" resolves correctly once "first" means
/// "nearest to the file that asked" instead of "first in the container".
///
/// This is the same rule, and the same scoring function, as
/// `ProjectIndexSnapshot::find_module()`; that one answers from a prebuilt
/// by-name table, this one orders a candidate sequence.  Keeping them on one
/// scoring function is what stops go-to-definition and AutoInst disagreeing
/// about which project a name belongs to.
///
/// It **ranks, it does not filter**: every element is returned, so a file under
/// no project, or an answer that lives in shared IP outside every root, is
/// still reachable -- it is simply met later.  Ties keep the order @p items
/// arrived in, which callers keep sorted by path, so the answer is stable from
/// one request to the next rather than depending on a hash container's bucket
/// order.
///
/// Returns pointers into @p items, which must outlive the result.
template <typename T>
std::vector<const T*> by_path_proximity(std::span<const T> items, std::string_view from_path) {
    std::vector<const T*> ranked;
    ranked.reserve(items.size());
    for (const auto& item : items)
        ranked.push_back(&item);
    const auto score = path_proximity_scores(items, from_path);
    if (!score)
        return ranked;

    // Stable, so equally distant candidates keep the caller's path order.  The
    // pointers are sorted in place against the precomputed scores, indexed by
    // each candidate's offset -- that is what keeps the scoring one pass rather
    // than one call per comparison.
    std::stable_sort(ranked.begin(), ranked.end(), [&](const T* a, const T* b) {
        return (*score)[static_cast<size_t>(a - items.data())] >
               (*score)[static_cast<size_t>(b - items.data())];
    });
    return ranked;
}

/// @copydoc by_path_proximity
///
/// In-place variant, for a caller that owns its candidates and hands them to
/// consumers by reference.
template <typename T>
void order_by_path_proximity(std::vector<T>& items, std::string_view from_path) {
    // Nothing to move when the candidates are already in the order we would
    // produce -- see path_proximity_scores(), which is the one place that
    // decides it.  `items` is the caller's own elements (Connect's are one
    // FileView per open buffer *and* per project shard), so rebuilding the
    // vector to reproduce its current order would be the whole cost of the call
    // in the common session.
    const auto score = path_proximity_scores(std::span<const T>(items), from_path);
    if (!score)
        return;

    std::vector<size_t> order;
    order.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i)
        order.push_back(i);
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return (*score)[a] > (*score)[b]; });

    std::vector<T> reordered;
    reordered.reserve(items.size());
    for (size_t i : order)
        reordered.push_back(std::move(items[i]));
    items = std::move(reordered);
}
