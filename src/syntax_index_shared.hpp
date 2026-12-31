#pragma once

#include "slang_source_manager.hpp"
#include "string_utils.hpp"
#include "syntax_index.hpp"
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <slang/parsing/Token.h>
#include <slang/syntax/SyntaxNode.h>
#include <slang/syntax/SyntaxFwd.h>
#include <slang/text/SourceLocation.h>

namespace slang {
class SourceManager;
namespace syntax {
class ClassDeclarationSyntax;
class ClockingDeclarationSyntax;
class DefineDirectiveSyntax;
class ExpressionSyntax;
class MacroUsageSyntax;
class FunctionPrototypeSyntax;
class MemberSyntax;
class PropertyExprSyntax;
class SyntaxTree;
}
}

/// Convert a SourceManager file name to a URI.  slang may already store a URI
/// for in-memory buffers; real file paths are normalised through uri_from_path().
std::string uri_from_file_name(std::string_view file_name);

/// Convert a SourceManager buffer to a URI using its absolute full path,
/// returning an empty string for invalid or non-file-backed buffers.
std::string uri_from_source_buffer(const slang::SourceManager& sm, slang::BufferID buffer);

/// Convert a SourceManager location to a URI, returning an empty string for
/// invalid or non-file-backed locations.
std::string uri_from_source_location(const slang::SourceManager& sm,
                                     slang::SourceLocation location);


class PortOrderReader;

/// Per-index-build cache for SourceLocation buffer -> SourceFileID.
///
/// SourceManager lookups eventually normalize filesystem paths, and reference
/// indexing can ask for the source file of thousands of identifier tokens in a
/// single large RTL file.  The buffer id is stable for the lifetime of one
/// SyntaxTree / SourceManager, so callers that walk many tokens should use this
/// resolver instead of repeatedly normalizing the same path.  The cache is
/// intentionally transient: SyntaxIndex stores compact SourceFileIDs, not this
/// build-only helper.
///
/// The lookup is two-level because slang allocates a fresh BufferID for every
/// macro expansion, while every one of those buffers expands inside the same
/// file buffer.  Keying only on the raw buffer therefore misses on almost every
/// token in macro-heavy code and re-canonicalizes a path that always resolves
/// to the same file.  The expanded-buffer level absorbs those misses; the raw
/// buffer level stays in front of it because walking the expansion chain takes
/// a SourceManager lock.
///
/// The resolver also carries the build's *scope*, because deciding which file a
/// token belongs to and deciding whether this build wants that file are the same
/// question asked twice.  An include-heavy design otherwise indexes the same
/// header once per including file: 60 modules sharing two large headers built
/// the same declarations 60 times, which
/// measured 7.9 s and 1.8 GB where the unique work is ~2.0 s.  Restricting a
/// build to one file lets the analyzer index each header once and reference that
/// shard from every dependent.
class SourceFileIdResolver {
public:
    /// File of a use: the call site.
    SourceFileID for_token(SyntaxIndex& index, const slang::SourceManager& sm,
                           const slang::parsing::Token& token);
    /// File of a declaration's name token: its true origin, matching
    /// token_pos_line1_col0().  A member declared inside a macro body belongs
    /// to the file that defined the macro, not the one that invoked it.
    SourceFileID for_declaration_token(SyntaxIndex& index, const slang::SourceManager& sm,
                                       const slang::parsing::Token& token);
    SourceFileID for_location(SyntaxIndex& index, const slang::SourceManager& sm,
                              slang::SourceLocation location);

    /// Restrict this build to entries originating in @p uri.  An empty URI (the
    /// default) keeps the historical behaviour of indexing every buffer the
    /// SyntaxTree covers, which is what live current-file builds want.
    void restrict_to_uri(std::string uri) { only_uri_ = std::move(uri); }

    /// Whether an entry at @p location belongs to this build's scope.
    ///
    /// Comparison is on resolved SourceFileID rather than raw BufferID: slang
    /// allocates a fresh buffer per macro expansion, so a raw-buffer test would
    /// reject every macro-expanded token in the very file being indexed.
    bool accepts(SyntaxIndex& index, const slang::SourceManager& sm,
                 slang::SourceLocation location);
    bool accepts(SyntaxIndex& index, const slang::SourceManager& sm,
                 const slang::parsing::Token& token);

    /// Restrict which out-of-scope declarations this build records.
    ///
    /// The set is fetched through @p provider on the first declaration that
    /// actually comes from another file, because scanning the scoped file costs
    /// more than it saves for a file that `include`s nothing worth dropping.
    /// The provider and whatever it returns must outlive the resolver; leaving
    /// it unset (the default) records every declaration.  See
    /// collect_mentioned_names().
    void set_mentions_provider(
        std::function<const std::unordered_set<std::string_view>*()> provider) {
        mentions_provider_ = std::move(provider);
    }

    /// Whether a declaration of @p name_token belongs in this build's shard.
    ///
    /// Declarations in scope always do.  One from an `include`d header is kept
    /// only when the scoped file mentions its name, because the sole reason a
    /// scoped build carries another file's declarations is to resolve its own
    /// tokens against them — the header's own shard is what records them for
    /// everyone else.  A header shared by N files otherwise costs N copies of
    /// its whole declaration set, rendered type text and all.
    bool wants_declaration(SyntaxIndex& index, const slang::SourceManager& sm,
                           const slang::parsing::Token& name_token);

private:
    std::unordered_map<uint32_t, SourceFileID> by_buffer_;
    std::unordered_map<uint32_t, SourceFileID> by_expanded_buffer_;
    std::string only_uri_;
    SourceFileID only_file_id_{kInvalidSourceFileID};
    std::function<const std::unordered_set<std::string_view>*()> mentions_provider_;
    const std::unordered_set<std::string_view>* mentioned_names_{nullptr};
};

/// Safely return a token's user-facing value text, or an empty string for a
/// missing token.  Keeping this helper shared prevents each indexer / feature
/// from making slightly different missing-token choices.
std::string token_value_text(const slang::parsing::Token& token);

/// Helpers both index builders use (closed-file shards in syntax_index.cpp, open
/// buffers in dynamic_file_index.cpp), so the two record the same facts.
/// What the header of a port declares; see PortEntry.
struct PortHeaderFacts {
    std::string direction{"unknown"}; ///< `input`/`output`/... or "unknown"
    std::string type;
    std::string decl_type;
    std::string signal_decl_type;
};
/// How a builder renders a type as it is written.
using TypeText = std::string (*)(const slang::SourceManager&, const slang::syntax::SyntaxNode&);
/// @p direction is that of a header that has none.
PortHeaderFacts port_header_facts(const slang::SourceManager& sm,
                                  const slang::syntax::PortHeaderSyntax& header, TypeText text,
                                  std::string direction = "unknown");
/// Of a port in an ANSI list, where what @p header leaves out is as in @p before, the
/// port before it: `output logic [3:0] a, b`.
PortHeaderFacts ansi_port_header_facts(const slang::SourceManager& sm,
                                       const slang::syntax::PortHeaderSyntax& header,
                                       const PortHeaderFacts& before, TypeText text);
/// `parameter` or `localparam`, in a `#(...)` where a declaration without @p keyword is
/// what the one @p before it is.
std::string parameter_port_keyword(const slang::parsing::Token& keyword, std::string before);
/// `AXI_BUS.Slave bus` -> "AXI_BUS.Slave": the interface, modport included.
std::string interface_port_type_text(const slang::syntax::InterfacePortHeaderSyntax& header);
/// 0-based line @p node ends on, or @p fallback_line when it has no valid end.
int syntax_end_line0(const slang::SourceManager& sm, const slang::syntax::SyntaxNode& node,
                     int fallback_line);

bool syntax_fragment_edge_is_wordlike(char c);

/// Return where @p token was actually written, redirecting a macro-body
/// literal (e.g. the method name in a UVM-style `` `define FOO(...) task
/// get_next_item(...); ... endtask ``) to its true origin instead of the
/// macro-expansion buffer, which has no real line/column to report.  A plain
/// token, or a substituted macro argument, is returned unchanged.
slang::SourceLocation token_true_origin_location(const slang::SourceManager& sm,
                                                 const slang::parsing::Token& token);

/// Return a token position using slang's 1-based line numbers and LSP-style
/// 0-based columns.  This is the historical coordinate shape stored in
/// SyntaxIndex entries: callers convert the line to LSP coordinates at the
/// API boundary with to_lsp_line().
std::pair<int, int> token_pos_line1_col0(const slang::SourceManager& sm,
                                         const slang::parsing::Token& token);

/// Return a fully LSP-style token position: 0-based line and 0-based column.
/// Feature implementations that edit the current document use this form
/// directly because LSP text edits are already 0-based.
std::pair<int, int> token_pos_line0_col0(const slang::SourceManager& sm,
                                         const slang::parsing::Token& token);

/// Where @p node ends, as the file holding its start spells it: 1-based line,
/// 0-based column, exclusive.  An end produced by a macro is the end of that
/// macro's usage, and one in an `include`d file is the `include`.  {0, 0}
/// when unknown.
std::pair<int, int> syntax_end_pos_line1_col0(const slang::SourceManager& sm,
                                              const slang::syntax::SyntaxNode& node);

/// Where @p loc is spelled in @p buffer: 1-based line, 0-based column.  A
/// macro location maps to its usage (its end when @p is_end), and a location
/// in a file included from @p buffer to the `include`.  An invalid @p buffer
/// only maps macros.  {0, 0} when @p loc does not reach @p buffer.
std::pair<int, int> spelled_pos_line1_col0(const slang::SourceManager& sm,
                                           slang::SourceLocation loc, slang::BufferID buffer,
                                           bool is_end = false);
bool syntax_needs_space_between_fragments(std::string_view previous, std::string_view next);
std::optional<std::string> source_text_for_syntax_range(const slang::SourceManager& sm,
                                                       slang::SourceRange range);
std::string render_syntax_token_text(const slang::SourceManager& sm,
                                     const slang::parsing::Token& token,
                                     std::optional<slang::SourceRange>& last_macro_range);
std::string render_syntax_node_text(const slang::SourceManager& sm,
                                    const slang::syntax::SyntaxNode& node);

/// Same, but always renders the tokens themselves instead of substituting the
/// macro invocation they came from.
///
/// render_syntax_node_text() deliberately shows the user's spelling, which is
/// right for a node the user wrote (`` `uvm_object_utils(T) ``).  It is wrong
/// for a declaration that *lives inside* a macro body in a shared header: the
/// field `bp_lce_mode_e icache_mode;` inside `declare_bp_cfg_bus_s` would
/// otherwise report its type as the whole `` `declare_bp_cfg_bus_s(...) ``
/// invocation, which is not a type at all.
/// Type text of a declaration, resolved through macro expansion when the
/// declaration itself was produced *inside* a macro body.
///
/// render_syntax_node_text() deliberately preserves macro spelling, so a
/// hand-written `logic [`WIDTH-1:0] x;` keeps the `` `WIDTH `` the user typed in
/// hover, in the outline and in generated code.  For a declaration a macro body
/// created, every token maps back to the invocation, so that same rule reports
/// the invocation as the declaration's type:
///
///     `DECLARE_COUNTER(beat, 8)  ->  beat_cnt : `DECLARE_COUNTER(beat, 8)
///
/// which is not a type.  The declaration's own tokens are the answer there.
/// The check is on the node's first token, so a hand-written declaration that
/// merely uses a macro in its dimensions keeps the spelling-preserving form.
std::string render_declaration_type_text(const slang::SourceManager& sm,
                                         const slang::syntax::SyntaxNode& node);

std::string render_syntax_node_text_expanded(const slang::SourceManager& sm,
                                             const slang::syntax::SyntaxNode& node);

/// Return the token a subroutine's *name* occupies.
///
/// A constructor's name parses as `SyntaxKind::ConstructorName`, which is a
/// KeywordNameSyntax rather than an IdentifierNameSyntax, so an
/// `as_if<IdentifierNameSyntax>()` test misses it.  Callers used to fall back to
/// the `function` keyword there, which left go-to-definition on `super.new()`
/// pointing a few columns left of `new`.  The keyword fallback is still the
/// right answer for a name that is a macro-body literal, which has no
/// identifier token of its own.
slang::parsing::Token subroutine_name_token(const slang::syntax::FunctionPrototypeSyntax& proto);

/// True for a class constructor's prototype.  Index builders name it `new`
/// themselves: rendering the name node of a constructor written by a macro
/// gives the macro's invocation (UVM's TLM ports are declared that way).
bool is_constructor(const slang::syntax::FunctionPrototypeSyntax& proto);

/// Prototype of a module/interface/package member that declares a subroutine:
/// a function/task declaration or an `import "DPI-C"` import, which declares a
/// scope-level subroutine of its own.  Null for any other member.
const slang::syntax::FunctionPrototypeSyntax*
member_subroutine_prototype(const slang::syntax::MemberSyntax& member);

/// Replacement text of a `` `define `` as hover renders it: the body tokens with
/// their trivia, trimmed.  Shared by the live-tree hover and the shard entry.
std::string macro_body_text(const slang::syntax::DefineDirectiveSyntax& def);

/// Calls @p f with every `` `NAME `` written inside @p usage's arguments,
/// nested ones included, in source order.  slang's getMacroRefs() records only
/// the top-level usage: the ones in its arguments are expanded on the way and
/// never recorded, and one in an argument the body never uses is not expanded
/// at all.  The argument tokens are what the user wrote, so this sees each of
/// them exactly once however often the body uses it.
void for_each_macro_usage_in_arguments(const slang::syntax::MacroUsageSyntax& usage,
                                       const std::function<void(slang::parsing::Token)>& f);

/// MacroEntry for @p def.  Used by the shard and the open-buffer index alike;
/// @p with_body false skips the body text (see collect_macros()).
MacroEntry macro_entry_from_define(SyntaxIndex& index, SourceFileIdResolver& resolver,
                                   const slang::SourceManager& sm,
                                   const slang::syntax::DefineDirectiveSyntax& def,
                                   bool with_body = true);

/// Index a named clocking block declared in @p scope (an interface or module).
///
/// The block becomes `ValueEntry{kind="clocking", parent_scope=scope}`, so
/// `vif.drv_cb` resolves like any other interface member, and each clockvar
/// becomes `ValueEntry{kind="clockvar", type=<direction>,
/// parent_scope="<scope>.<block>"}` for `vif.drv_cb.ready`.  Shared so the
/// closed-file shard and the open-buffer index record identical entries.
void index_clocking_block(const slang::syntax::ClockingDeclarationSyntax& block, SyntaxIndex& index,
                          SourceFileIdResolver& resolver, const slang::SourceManager& sm,
                          const std::string& scope);

/// Adds the instances of @p hierarchy, a statement of @p parent_module, to
/// `SyntaxIndex::instances`.
void index_instances(const slang::syntax::HierarchyInstantiationSyntax& hierarchy,
                     SyntaxIndex& index, SourceFileIdResolver& resolver,
                     const slang::SourceManager& sm, const std::string& parent_module);

/// Whether @p name can be declared: letters, digits, `_` and `$`, and no keyword,
/// or `\\` and anything printable.
bool is_free_identifier(std::string_view name);

/// One formal argument of a task or function.
struct SubroutineFormal {
    slang::parsing::Token direction; ///< no token when it is left out
    const slang::syntax::DataTypeSyntax* type; ///< null when it is left out
    const slang::syntax::DeclaratorSyntax* declarator;
};

/// The formals of @p proto in order, those of the older form included, which
/// declares them in the body: `function f; input [3:0] a, b;`.
std::vector<SubroutineFormal>
subroutine_formals(const slang::syntax::FunctionPrototypeSyntax& proto);

/// Those as `( ... )`, empty for a subroutine declared without.
std::string subroutine_ports_text(const slang::syntax::FunctionPrototypeSyntax& proto);

/// Render the hover/documentation signature block for a function or task
/// prototype.  Shared so the closed-file shard and the open-buffer dynamic
/// index produce byte-identical `ValueEntry::signature` text for the same
/// declaration.
std::string make_subroutine_signature(const slang::syntax::FunctionPrototypeSyntax& proto,
                                      const std::string& name, const slang::SourceManager& sm);

/// Reduce a verbatim `extends` clause to the bare class name used as the
/// `ClassEntry` key.  The clause is stored as written, so it may carry a
/// package qualifier and parameter overrides (`extends cfg_pkg::base_cfg #(8)`)
/// that no index is keyed by.
std::string base_class_lookup_name(std::string_view base_class);

bool is_module_value_kind(std::string_view kind);

/// Bare type identifier a declared-type text names, e.g.
///
///   `virtual bus_if #(.W_ADDR(8))`  -> `bus_if`
///   `virtual interface axi_if`      -> `axi_if`
///   `AXI_BUS.Slave`                 -> `AXI_BUS`
///   `cfg_pkg::base_cfg #(8)`        -> `base_cfg`
///   `logic [7:0]`                   -> `logic`
///
/// The leading component, so a modport suffix does not win over the interface
/// name.
std::string base_type_identifier(std::string_view type);

/// Return the plain identifier name represented by a syntax expression, or an
/// empty string if the expression is more complex than a single identifier.
std::string simple_identifier_from_expr(const slang::syntax::ExpressionSyntax* expr);

/// Property-expression wrapper used by named port / parameter connections.
/// It intentionally accepts only the simple property -> simple sequence ->
/// identifier shape so callers do not accidentally treat arbitrary expressions
/// as connection signal names.
std::string simple_identifier_from_expr(const slang::syntax::PropertyExprSyntax* expr);
std::vector<std::string> collect_include_dependency_uris(const slang::SourceManager& sm,
                                                         const std::string& owning_uri);

/// Record the module names @p port_orders found in `ifdef branches that were
/// not taken, each with the file it is written in.
void add_skipped_modules(const PortOrderReader& port_orders, SyntaxIndex& index,
                         SourceFileIdResolver& resolver, const slang::SourceManager& sm);

/// Identifier-shaped words a build scoped to a single file could possibly
/// resolve.
///
/// An `include`d header contributes its declarations to every file that includes
/// it, so one widely shared header is tens of thousands of entries, almost none
/// of which any token in the scoped file mentions.  Having the scoped file's
/// words up front lets those entries be skipped before they are built.
///
/// The result is deliberately a superset.  It is scanned out of raw text, so
/// keywords and words inside comments and string literals are included too;
/// that only makes the filter less aggressive, never wrong.  Macro bodies are
/// added because a macro defined in a header can expand inside the scoped file,
/// and the tokens it expands to spell names that never appear in that file's
/// own text.
///
/// Returned views borrow from @p source and from @p tree, so the set must not
/// outlive either.
std::unordered_set<std::string_view> collect_mentioned_names(
    std::string_view source, const slang::syntax::SyntaxTree& tree);

/// Where the macros of @p tree are defined, used and `undef'd, for the references
/// of a macro.  With @p restrict_to_uri only in that file: what an `include`d
/// header writes is its own shard's.
void collect_macro_references(const slang::syntax::SyntaxTree& tree, SyntaxIndex& index,
                              std::string_view restrict_to_uri = {});
