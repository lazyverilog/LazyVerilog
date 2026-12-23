#include "lint.hpp"
#include "lint_codes.hpp"
#include "../lsp_position.hpp"
#include "../analyzer.hpp"
#include "../dynamic_file_index.hpp"
#include "../port_order.hpp"
#include "../string_utils.hpp"
#include "../syntax_index_shared.hpp"
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>
#include <slang/parsing/TokenKind.h>
#include <algorithm>
#include <span>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <regex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

using namespace slang;
using namespace slang::syntax;
using namespace slang::parsing;

static ParseDiagInfo make_diag(SourceManager& sm, SourceLocation loc,
                               int sev, LintCode code, std::string msg) {
    ParseDiagInfo d;
    d.severity = sev;
    d.code     = std::string(lint_code_info(code).code);
    d.message  = valid_utf8(std::move(msg));  // quotes identifiers as written
    if (loc.valid()) {
        try {
            d.uri = uri_from_source_location(sm, loc);
        } catch (const std::exception& e) {
            // URI attribution failures should not drop the diagnostic, but they
            // also should not be invisible: clients will fall back to the
            // owning document when d.uri is empty, and this log explains why an
            // included-file diagnostic may not carry its original URI.
            std::cerr << "[lazyverilog] lint diagnostic URI resolution failed: "
                      << e.what() << "\n";
        } catch (...) {
            std::cerr << "[lazyverilog] lint diagnostic URI resolution failed: "
                         "non-standard exception\n";
        }
        size_t ln = sm.getFileLineNumber(loc);
        d.line = ln > 0 ? (int)ln - 1 : 0;
        d.col  = lsp_column(sm, loc);
    }
    return d;
}

/// Record a lint finding unless it describes code the user did not write.
///
/// A token from a macro *body* has no position of its own, so it is reported
/// against the line that invoked the macro.  That line is not something the
/// reader can act on -- the construct lives in whoever wrote the macro, often a
/// vendor header -- and on a UVM file every `uvm_*_utils invocation otherwise
/// contributes several such warnings, burying the user's real findings.
///
/// A macro *argument* is text typed at the call site, so it stays lintable.
/// This is the same isMacroLoc / isMacroArgLoc split the indexer uses to decide
/// where a declaration versus a reference belongs.
static void push_diag(std::vector<ParseDiagInfo>& diags, SourceManager& sm, SourceLocation loc,
                      int sev, LintCode code, std::string msg) {
    if (loc.valid() && sm.isMacroLoc(loc) && !sm.isMacroArgLoc(loc))
        return;
    diags.emplace_back(make_diag(sm, loc, sev, code, std::move(msg)));
}

static std::vector<ParseDiagInfo> lint_trailing_whitespace(const std::string& text) {
    std::vector<ParseDiagInfo> diags;
    size_t line_start = 0;
    int line = 0;

    while (line_start < text.size()) {
        size_t line_end = text.find('\n', line_start);
        bool has_newline = line_end != std::string::npos;
        if (!has_newline)
            line_end = text.size();

        size_t content_end = line_end;
        if (content_end > line_start && text[content_end - 1] == '\r')
            --content_end;

        size_t trailing_start = content_end;
        while (trailing_start > line_start &&
               (text[trailing_start - 1] == ' ' || text[trailing_start - 1] == '\t')) {
            --trailing_start;
        }

        if (trailing_start < content_end) {
            ParseDiagInfo d;
            d.line = line;
            d.col = static_cast<int>(trailing_start - line_start);
            d.severity = 2;
            d.code = std::string(lint_code_info(LintCode::StyleTrailingWhitespace).code);
            d.message = "[style] trailing whitespace";
            diags.push_back(std::move(d));
        }

        if (!has_newline)
            break;
        line_start = line_end + 1;
        ++line;
    }

    return diags;
}

// ── Naming helpers ────────────────────────────────────────────────────────────

enum class PortDir { None, Input, Output, InOut };

static PortDir get_port_direction(const PortHeaderSyntax& hdr) {
    Token dir;
    if (const auto* v = hdr.as_if<VariablePortHeaderSyntax>()) dir = v->direction;
    else if (const auto* n = hdr.as_if<NetPortHeaderSyntax>()) dir = n->direction;
    else return PortDir::None;
    if (!dir.valid()) return PortDir::None;
    switch (dir.kind) {
        case TokenKind::InputKeyword:  return PortDir::Input;
        case TokenKind::OutputKeyword: return PortDir::Output;
        case TokenKind::InOutKeyword:  return PortDir::InOut;
        default: return PortDir::None;
    }
}

using CachedRegex = std::shared_ptr<const std::regex>;

static CachedRegex compile_re(const std::string& pat) {
    if (pat.empty())
        return nullptr;

    // Naming lint runs on every diagnostics refresh.  Cache compilation keyed by
    // the exact config pattern so repeated didChange notifications pay only a
    // hash lookup, while config edits naturally compile a new pattern the first
    // time it is observed.
    //
    // Invalid patterns are cached as nullptr too.  That preserves the previous
    // "silently disable invalid naming rule" behavior without repeatedly
    // throwing std::regex_error on every keystroke.
    //
    // One process-wide map, not thread_local: MinGW's emulated TLS frees a
    // thread's storage before running its thread_local destructors, so a map
    // here was torn down from freed memory whenever a thread that had used it
    // exited (heap corruption, seen at server exit).
    static std::mutex mutex;
    static std::unordered_map<std::string, CachedRegex> cache;
    std::lock_guard<std::mutex> lock(mutex);
    if (auto it = cache.find(pat); it != cache.end())
        return it->second;

    CachedRegex compiled;
    try {
        compiled = std::make_shared<const std::regex>(pat);
    } catch (...) {
        compiled = nullptr;
    }
    cache.emplace(pat, compiled);
    return compiled;
}

static int severity_from(const std::string& severity) {
    if (severity == "error") return 1;
    if (severity == "hint") return 4;
    return 2;
}

static bool is_block_statement(const SyntaxNode* node) {
    return node && node->as_if<BlockStatementSyntax>() != nullptr;
}

static bool is_blocking_assignment(SyntaxKind kind) {
    static const std::unordered_set<SyntaxKind> kinds = {
        SyntaxKind::AssignmentExpression,
        SyntaxKind::AddAssignmentExpression,
        SyntaxKind::SubtractAssignmentExpression,
        SyntaxKind::MultiplyAssignmentExpression,
        SyntaxKind::DivideAssignmentExpression,
        SyntaxKind::ModAssignmentExpression,
        SyntaxKind::AndAssignmentExpression,
        SyntaxKind::OrAssignmentExpression,
        SyntaxKind::XorAssignmentExpression,
        SyntaxKind::LogicalLeftShiftAssignmentExpression,
        SyntaxKind::LogicalRightShiftAssignmentExpression,
        SyntaxKind::ArithmeticLeftShiftAssignmentExpression,
        SyntaxKind::ArithmeticRightShiftAssignmentExpression,
    };
    return kinds.count(kind) != 0;
}

static std::string file_stem_from_uri(const std::string& uri) {
    std::string path = path_from_file_uri(uri);
    return std::filesystem::path(path).stem().string();
}

using SignalSet = std::unordered_set<std::string>;

/// What a statement writes.  Only `whole` names cover a later if-without-else:
/// `o[0] = 0;` or `s.a = 0;` leaves the rest of `o` / `s` unassigned.
struct Assigned {
    SignalSet whole;     // `a = ...`, `{a, b} = ...`
    SignalSet partial;   // `a[i] = ...`, `s.f = ...`, `a++`
    bool unknown{false}; // a target with no plain base name: assume uncovered
};

/// The leftmost plain name of a select / member / scoped target, or empty.
static std::string_view base_name(const SyntaxNode& node) {
    if (const auto* id = node.as_if<IdentifierNameSyntax>())
        return id->identifier.valueText();
    if (const auto* sel = node.as_if<IdentifierSelectNameSyntax>())
        return sel->identifier.valueText();
    if (const auto* elem = node.as_if<ElementSelectExpressionSyntax>())
        return base_name(*elem->left);
    if (const auto* member = node.as_if<MemberAccessExpressionSyntax>())
        return base_name(*member->left);
    if (const auto* scoped = node.as_if<ScopedNameSyntax>())
        return base_name(*scoped->left);
    return {};
}

static void collect_lhs_names(const SyntaxNode& lhs, Assigned& out) {
    if (const auto* id = lhs.as_if<IdentifierNameSyntax>()) {
        out.whole.insert(std::string(id->identifier.valueText()));
    } else if (const auto* concat = lhs.as_if<ConcatenationExpressionSyntax>()) {
        for (const auto* expr : concat->expressions)
            if (expr)
                collect_lhs_names(*expr, out);
    } else if (const auto name = base_name(lhs); !name.empty()) {
        out.partial.insert(std::string(name));
    } else {
        out.unknown = true;
    }
}

static bool is_increment_or_decrement(SyntaxKind kind) {
    return kind == SyntaxKind::UnaryPreincrementExpression ||
           kind == SyntaxKind::UnaryPredecrementExpression ||
           kind == SyntaxKind::PostincrementExpression ||
           kind == SyntaxKind::PostdecrementExpression;
}

/// Every signal assigned anywhere under `node`.
static void collect_assigned(const SyntaxNode& node, Assigned& out) {
    if (const auto* bin = node.as_if<BinaryExpressionSyntax>()) {
        if (is_blocking_assignment(bin->kind) ||
            bin->kind == SyntaxKind::NonblockingAssignmentExpression)
            collect_lhs_names(*bin->left, out);
    } else if (is_increment_or_decrement(node.kind)) {
        // `q++` reads q, so it never covers it.
        const SyntaxNode* operand = nullptr;
        if (const auto* pre = node.as_if<PrefixUnaryExpressionSyntax>())
            operand = pre->operand;
        else if (const auto* post = node.as_if<PostfixUnaryExpressionSyntax>())
            operand = post->operand;
        Assigned target;
        if (operand)
            collect_lhs_names(*operand, target);
        out.partial.insert(target.whole.begin(), target.whole.end());
        out.partial.insert(target.partial.begin(), target.partial.end());
        out.unknown = out.unknown || target.unknown || !operand;
    }
    for (uint32_t i = 0; i < node.getChildCount(); ++i)
        if (const SyntaxNode* child = node.childNode(i))
            collect_assigned(*child, out);
}

/// True if `node` holds an if-without-else that assigns a signal not yet in
/// `covered`, the signals already assigned whole on every path before it (the
/// default-assignment pattern: `o = '0; if (en) o = d;` is no latch).  Grows
/// `covered` with what `node` assigns whole on every path.
static bool has_latch_risk(const SyntaxNode& node, SignalSet& covered) {
    if (const auto* block = node.as_if<BlockStatementSyntax>()) {
        for (const auto* item : block->items)
            if (item && has_latch_risk(*item, covered))
                return true;
        return false;
    }
    if (const auto* cond = node.as_if<ConditionalStatementSyntax>()) {
        if (!cond->elseClause) {
            Assigned assigned;
            collect_assigned(*cond->statement, assigned);
            const auto uncovered = [&](const std::string& name) { return !covered.count(name); };
            return assigned.unknown ||
                   std::any_of(assigned.whole.begin(), assigned.whole.end(), uncovered) ||
                   std::any_of(assigned.partial.begin(), assigned.partial.end(), uncovered);
        }
        SignalSet then_covered = covered, else_covered = covered;
        if (has_latch_risk(*cond->statement, then_covered) ||
            has_latch_risk(*cond->elseClause->clause, else_covered))
            return true;
        for (const auto& name : then_covered)
            if (else_covered.count(name))
                covered.insert(name);
        return false;
    }
    if (const auto* stmt = node.as_if<ExpressionStatementSyntax>()) {
        Assigned assigned;
        collect_assigned(*stmt->expr, assigned);
        covered.insert(assigned.whole.begin(), assigned.whole.end());
        return false;
    }
    // case, loops, timing controls: what they assign is conditional, so it
    // covers nothing after them.
    for (uint32_t i = 0; i < node.getChildCount(); ++i) {
        SignalSet scoped = covered;
        const SyntaxNode* child = node.childNode(i);
        if (child && has_latch_risk(*child, scoped))
            return true;
    }
    return false;
}

static bool has_latch_risk(const SyntaxNode& node) {
    SignalSet covered;
    return has_latch_risk(node, covered);
}

struct CurrentModulePorts {
    std::vector<std::string> ports;
    std::unordered_set<std::string> port_by_name;
    const ModuleDeclarationSyntax* module{nullptr};

    void add(std::string name) {
        if (name.empty() || !port_by_name.insert(name).second)
            return;
        ports.push_back(std::move(name));
    }
};

using CurrentModulePortMap = std::unordered_map<std::string, CurrentModulePorts>;

struct CurrentModulePortCollector : public SyntaxVisitor<CurrentModulePortCollector> {
    CurrentModulePortMap modules;

    void add_ansi_ports(const AnsiPortListSyntax* port_list, CurrentModulePorts& out) {
        if (!port_list)
            return;
        for (const auto* member : port_list->ports) {
            if (!member)
                continue;
            if (const auto* implicit = member->as_if<ImplicitAnsiPortSyntax>()) {
                if (implicit->declarator && implicit->declarator->name)
                    out.add(std::string(implicit->declarator->name.valueText()));
            } else if (const auto* explicit_port = member->as_if<ExplicitAnsiPortSyntax>()) {
                if (explicit_port->name)
                    out.add(std::string(explicit_port->name.valueText()));
            }
        }
    }

    void add_port_declarations(const SyntaxList<MemberSyntax>& members, CurrentModulePorts& out) {
        for (const auto* member : members) {
            if (!member)
                continue;
            const auto* declaration = member->as_if<PortDeclarationSyntax>();
            if (!declaration)
                continue;
            for (const auto* declarator : declaration->declarators) {
                if (declarator && declarator->name)
                    out.add(std::string(declarator->name.valueText()));
            }
        }
    }

    void handle(const ModuleDeclarationSyntax& node) {
        if (!node.header || !node.header->name)
            return;

        CurrentModulePorts ports;
        ports.module = &node;
        if (node.header->ports && node.header->ports->kind == SyntaxKind::AnsiPortList)
            add_ansi_ports(node.header->ports->as_if<AnsiPortListSyntax>(), ports);
        add_port_declarations(node.members, ports);
        modules[std::string(node.header->name.valueText())] = std::move(ports);

        // Do not call visitDefault(node): SystemVerilog modules are not nested,
        // and this prepass only needs top-level module declarations from the
        // current live AST snapshot.  Keeping it shallow avoids extra work on
        // every diagnostics refresh.
    }
};

struct LintVisitor : public SyntaxVisitor<LintVisitor> {
    const LintConfig&          cfg;
    const SyntaxTree&          tree;
    const CurrentModulePortMap& current_modules;
    const SyntaxIndex*         project_index;
    const ProjectIndexSnapshot* project_snapshot;
    // The file being linted, for the project snapshot's duplicate-name
    // tie-break.  See ProjectIndexSnapshot::find_module().
    std::string                from_path;
    SourceManager&             sm;
    std::vector<ParseDiagInfo> diags;
    bool in_always_ff_{false};
    bool in_always_comb_{false};
    int module_count_{0};
    std::optional<PortOrderReader> port_orders_;
    std::unordered_map<const ModuleDeclarationSyntax*, std::optional<size_t>> position_counts_;
    std::string file_stem_;

    // Shared pointers into a thread-local pattern cache.  Copying the pointer is
    // cheap; compiling std::regex on every lint pass is not.
    CachedRegex module_re_;
    CachedRegex input_port_re_;
    CachedRegex output_port_re_;
    CachedRegex signal_re_;
    CachedRegex register_re_;
    CachedRegex interface_re_;
    CachedRegex struct_re_;
    CachedRegex union_re_;
    CachedRegex enum_re_;
    CachedRegex parameter_re_;
    CachedRegex localparam_re_;

    /// The buffers the tree was parsed from -- the document's own text, never
    /// what it `include`s.  See skip_subtree().
    std::span<const slang::BufferID> own_buffers_;

    /// True when @p node is entirely `include`d text.
    ///
    /// run_lint_impl() drops every diagnostic whose URI is not the document's
    /// own, so nothing under such a node can survive.  Deciding that here
    /// instead of at the end is what keeps a params.svh shared by a whole design
    /// off the edit path: otherwise each keystroke pays the regex match, the URI
    /// derivation and the line/column resolution for every declaration in it.
    ///
    /// Both ends must agree before the subtree is skipped.  The compilation
    /// unit of a file whose first line is an `include starts in the header and
    /// ends in the file, and pruning that would discard the whole document.
    ///
    /// Macro locations are deliberately not pruned: push_diag() already applies
    /// the isMacroLoc / isMacroArgLoc rule, and text typed as a macro *argument*
    /// belongs to the call site even when the macro comes from a header.
    bool skip_subtree(const SyntaxNode& node) const {
        const auto range = node.sourceRange();
        const auto start = range.start();
        const auto end = range.end();
        if (!start.valid() || !end.valid() || start.buffer() != end.buffer())
            return false;
        if (sm.isMacroLoc(start))
            return false;
        return std::find(own_buffers_.begin(), own_buffers_.end(), start.buffer()) ==
               own_buffers_.end();
    }

    /// A location a fix may edit: a plain file location in this document's own
    /// buffer, never inside a macro expansion or an included file.
    bool editable(SourceLocation loc) const {
        return loc.valid() && !sm.isMacroLoc(loc) &&
               std::find(own_buffers_.begin(), own_buffers_.end(), loc.buffer()) !=
                   own_buffers_.end();
    }

    /// Text of @p loc's line before the token, and its leading blanks.
    std::pair<std::string_view, std::string_view> line_prefix(SourceLocation loc) const {
        auto text = sm.getSourceText(loc.buffer());
        size_t off = loc.offset();
        size_t bol = off ? text.rfind('\n', off - 1) : std::string_view::npos;
        bol = bol == std::string_view::npos ? 0 : bol + 1;
        auto prefix = text.substr(bol, off - bol);
        return {prefix, prefix.substr(0, prefix.find_first_not_of(" 	"))};
    }

    FixInfo insert_fix(std::string title, bool safe, SourceLocation at, std::string text) const {
        int line = (int)sm.getFileLineNumber(at) - 1;
        int col  = lsp_column(sm, at);
        return FixInfo{std::move(title), safe, {FixEdit{line, col, line, col, std::move(text)}}};
    }

    /// Shadows SyntaxVisitor::visit so the check runs at every level: the base
    /// visitDefault() dispatches children through `child->visit(DERIVED)`, which
    /// resolves here.
    template<typename T>
    void visit(const T& node) {
        if (skip_subtree(node))
            return;
        SyntaxVisitor<LintVisitor>::visit(node);
    }

    LintVisitor(const LintConfig& c, const SyntaxTree& t, const CurrentModulePortMap& current,
                const SyntaxIndex* project, const ProjectIndexSnapshot* snapshot,
                std::string from, SourceManager& s, std::string file_stem,
                std::span<const slang::BufferID> own_buffers)
        : cfg(c), tree(t), current_modules(current), project_index(project), project_snapshot(snapshot),
          from_path(std::move(from)), sm(s),
          file_stem_(std::move(file_stem)), own_buffers_(own_buffers) {
        if (cfg.naming.enable) {
            module_re_      = compile_re(cfg.naming.module_pattern);
            input_port_re_  = compile_re(cfg.naming.input_port_pattern);
            output_port_re_ = compile_re(cfg.naming.output_port_pattern);
            signal_re_      = compile_re(cfg.naming.signal_pattern);
            register_re_    = compile_re(cfg.naming.register_pattern);
            interface_re_   = compile_re(cfg.naming.interface_pattern);
            struct_re_      = compile_re(cfg.naming.struct_pattern);
            union_re_       = compile_re(cfg.naming.union_pattern);
            enum_re_        = compile_re(cfg.naming.enum_pattern);
            parameter_re_   = compile_re(cfg.naming.parameter_pattern);
            localparam_re_  = compile_re(cfg.naming.localparam_pattern);
        }
    }

    int naming_sev() const { return severity_from(cfg.naming.severity); }
    int module_sev() const { return severity_from(cfg.module.severity); }
    int instance_sev() const { return severity_from(cfg.instance.severity); }
    int statement_sev() const { return severity_from(cfg.statement.severity); }
    int function_sev() const { return severity_from(cfg.function.severity); }

    // The statement rules are spread over eight visitor handlers, several of
    // which also do unrelated work (always_ff tracking, register naming), so the
    // section switch cannot be a single early return the way it is for
    // functions.  Gate each rule instead.
    bool statement_rules_on() const { return cfg.statement.enable; }
    bool module_rules_on() const { return cfg.module.enable; }
    bool instance_rules_on() const { return cfg.instance.enable; }

    void chk_name(const std::string& name, SourceLocation loc,
                  const CachedRegex& re,
                  const std::string& pat, const char* cat, LintCode code) {
        if (!re || name.empty()) return;
        if (!std::regex_match(name, *re))
            push_diag(diags, sm, loc, naming_sev(), code,
                std::string("[naming] ") + cat + " '" + name + "' does not match pattern '" + pat + "'");
    }

    void chk_port(const std::string& name, SourceLocation loc, PortDir dir) {
        if (!cfg.naming.enable) return;
        if (dir == PortDir::Input)
            chk_name(name, loc, input_port_re_, cfg.naming.input_port_pattern, "input port",
                     LintCode::NamingInputPort);
        else if (dir == PortDir::Output)
            chk_name(name, loc, output_port_re_, cfg.naming.output_port_pattern, "output port",
                     LintCode::NamingOutputPort);
    }

    // ── case_missing_default ──────────────────────────────────────────────
    void handle(const CaseStatementSyntax& node) {
        if (statement_rules_on() && cfg.statement.case_missing_default &&
            !node.uniqueOrPriority.valid()) {
            bool has_default = false;
            for (uint32_t i = 0; i < node.items.size() && !has_default; ++i)
                if (node.items[i]->as_if<DefaultCaseItemSyntax>())
                    has_default = true;
            if (!has_default) {
                size_t before = diags.size();
                push_diag(diags, sm, node.caseKeyword.location(), statement_sev(),
                    LintCode::StatementCaseMissingDefault,
                    "[statement] case statement missing default item");
                auto end = node.endcase.location();
                if (diags.size() > before && editable(end) &&
                    editable(node.caseKeyword.location())) {
                    auto [prefix, _] = line_prefix(end);
                    if (prefix.find_first_not_of(" 	") != std::string_view::npos) {
                        // `endcase` shares its line with code: put the item right before it.
                        diags.back().fixes.push_back(
                            insert_fix("Add default case", true, end, "default: ; "));
                    } else {
                        auto indent = line_prefix(node.caseKeyword.location()).second;
                        int line = (int)sm.getFileLineNumber(end) - 1;
                        diags.back().fixes.push_back(FixInfo{
                            "Add default case", true,
                            {FixEdit{line, 0, line, 0, std::string(indent) + "  default: ;\n"}}});
                    }
                }
            }
        }
        visitDefault(node);
    }

    // ── functions_automatic / explicit_function_lifetime / explicit_task_lifetime
    void handle(const FunctionDeclarationSyntax& node) {
        if (!cfg.function.enable) {
            visitDefault(node);
            return;
        }

        bool is_task   = (node.kind == SyntaxKind::TaskDeclaration);
        auto& proto    = *node.prototype;
        bool  has_life = proto.lifetime.valid() && !proto.lifetime.rawText().empty();
        // Replace an existing lifetime (`function static`) rather than add a second one.
        auto attach = [&](size_t before, const char* title) {
            if (diags.size() == before)
                return;
            if (has_life && editable(proto.lifetime.location())) {
                auto at = proto.lifetime.location();
                int line = (int)sm.getFileLineNumber(at) - 1;
                int col  = lsp_column(sm, at);
                int len  = (int)proto.lifetime.rawText().size();
                diags.back().fixes.push_back(
                    FixInfo{title, false, {FixEdit{line, col, line, col + len, "automatic"}}});
            } else if (!has_life && editable(proto.keyword.location())) {
                auto at = proto.keyword.location();
                int line = (int)sm.getFileLineNumber(at) - 1;
                int col  = lsp_column(sm, at) + (int)proto.keyword.rawText().size();
                diags.back().fixes.push_back(
                    FixInfo{title, false, {FixEdit{line, col, line, col, " automatic"}}});
            }
        };
        size_t before = diags.size();

        if (!is_task) {
            if (cfg.function.functions_automatic) {
                bool is_auto = has_life && proto.lifetime.rawText() == "automatic";
                if (!is_auto)
                    push_diag(diags, sm, proto.keyword.location(), function_sev(),
                        LintCode::FunctionAutomatic,
                        "[function] function declaration should use 'automatic' lifetime");
                attach(before, "Add 'automatic' lifetime");
            } else if (cfg.function.explicit_function_lifetime && !has_life) {
                push_diag(diags, sm, proto.keyword.location(), function_sev(),
                    LintCode::FunctionExplicitLifetime,
                    "[function] function declaration missing explicit lifetime (automatic/static)");
                attach(before, "Add 'automatic' lifetime");
            }
        } else if (cfg.function.explicit_task_lifetime && !has_life) {
            push_diag(diags, sm, proto.keyword.location(), function_sev(),
                LintCode::TaskExplicitLifetime,
                "[task] task declaration missing explicit lifetime (automatic/static)");
            attach(before, "Add 'automatic' lifetime to task");
        }
        visitDefault(node);
    }

    // ── function_call_style: "named" | "positional" | "both" ─────────────────
    void handle(const InvocationExpressionSyntax& node) {
        const auto& style = cfg.function.function_call_style;
        if (cfg.function.enable && !style.empty() && node.arguments) {
            bool has_positional = false, has_named = false;
            for (auto* arg : node.arguments->parameters) {
                if (!arg) continue;
                if (arg->as_if<OrderedArgumentSyntax>())
                    has_positional = true;
                else if (arg->as_if<NamedArgumentSyntax>())
                    has_named = true;
            }
            auto fn_sev = function_sev();
            if (style == "named" && has_positional)
                push_diag(diags, sm, node.left->getFirstToken().location(), fn_sev,
                    LintCode::FunctionCallStyle,
                    "[function] call uses positional arguments; named arguments required");
            else if (style == "positional" && has_named)
                push_diag(diags, sm, node.left->getFirstToken().location(), fn_sev,
                    LintCode::FunctionCallStyle,
                    "[function] call uses named arguments; positional arguments required");
            else if (style == "both" && has_positional && has_named)
                push_diag(diags, sm, node.left->getFirstToken().location(), fn_sev,
                    LintCode::FunctionCallStyle,
                    "[function] call mixes positional and named arguments");
        }
        visitDefault(node);
    }

    const CurrentModulePorts* find_current_module_ports(std::string_view module_name) const {
        const auto it = current_modules.find(std::string(module_name));
        return it == current_modules.end() ? nullptr : &it->second;
    }

    const ModuleEntry* find_project_module_entry(std::string_view module_name) const {
        const std::string key(module_name);
        if (project_snapshot) {
            const auto* ref = project_snapshot->find_module(key, from_path);
            if (!ref || !ref->shard || ref->module_index >= ref->shard->modules.size())
                return nullptr;
            return &ref->shard->modules[ref->module_index];
        }
        if (!project_index)
            return nullptr;
        const auto it = project_index->module_by_name.find(key);
        if (it == project_index->module_by_name.end() || it->second >= project_index->modules.size())
            return nullptr;
        return &project_index->modules[it->second];
    }

    /// How many positions a header's list has, which is not the number of ports
    /// its body declares: `(.p(a[0]), .r(a[1]))`.  Nullopt when it is not certain.
    static std::optional<size_t> position_count(const PortOrder& order) {
        if (order.status != PortOrderStatus::Known)
            return std::nullopt;
        return order.slots.size();
    }

    /// position_count() of a module of this file, read when an instance needs it.
    std::optional<size_t> current_position_count(const ModuleDeclarationSyntax& module) {
        const auto [it, added] = position_counts_.try_emplace(&module);
        if (added) {
            if (!port_orders_)
                port_orders_.emplace(tree);
            it->second = position_count(port_orders_->read(module));
        }
        return it->second;
    }

    template <typename PositionCount, typename HasPort, typename ForEachPort>
    void check_stale_autoinst_connections(const HierarchyInstantiationSyntax& node,
                                          PositionCount&& position_count_of_module,
                                          HasPort&& has_port,
                                          ForEachPort&& for_each_port) {
        for (uint32_t i = 0; i < node.instances.size(); ++i) {
            const auto* inst = node.instances[i];
            if (!inst)
                continue;
            std::unordered_set<std::string> seen;
            for (uint32_t j = 0; j < inst->connections.size(); ++j) {
                const auto* named = inst->connections[j]
                                        ? inst->connections[j]->as_if<NamedPortConnectionSyntax>()
                                        : nullptr;
                if (!named)
                    continue;
                std::string port = std::string(named->name.valueText());
                if (!seen.insert(port).second)
                    push_diag(diags, sm, named->name.location(), instance_sev(),
                        LintCode::InstanceDuplicateConnection,
                        "[instance] duplicate autoinst connection for port '" + port + "'");
                else if (!has_port(port))
                    push_diag(diags, sm, named->name.location(), instance_sev(),
                        LintCode::InstanceStaleConnection,
                        "[instance] stale autoinst connection for unknown port '" + port + "'");
            }
            // A positional list names no port: one as long as the port list is
            // complete.  A blank is a position only in such a list, not after
            // the last comma of a named one.
            size_t positional = 0;
            bool named_list = false;
            for (const auto* conn : inst->connections) {
                const bool position = conn->kind == SyntaxKind::OrderedPortConnection ||
                                      conn->kind == SyntaxKind::EmptyPortConnection;
                positional += position;
                named_list = named_list || !position;
            }
            if (positional > 0 && !named_list) {
                const std::optional<size_t> ports = position_count_of_module();
                if (!ports)
                    continue;
                // Without its `)` the list may have taken in the next line.
                if (positional > *ports && inst->decl && !inst->closeParen.isMissing())
                    push_diag(diags, sm, inst->decl->name.location(), instance_sev(),
                        LintCode::InstanceStaleConnection,
                        "[instance] " + std::to_string(positional) +
                            " positional connections for " + std::to_string(*ports) + " ports");
                if (positional >= *ports)
                    continue;
            }
            for_each_port([&](const std::string& port_name) {
                if (!seen.count(port_name) && inst->decl)
                    push_diag(diags, sm, inst->decl->name.location(), instance_sev(),
                        LintCode::InstanceMissingConnection,
                        "[instance] autoinst connection missing port '" + port_name + "'");
            });
        }
    }

    // ── module_instantiation_style: "named" | "positional" | "both" ─────────
    void handle(const HierarchyInstantiationSyntax& node) {
        const auto& style = cfg.instance.module_instantiation_style;
        if (instance_rules_on() && !style.empty()) {
            for (uint32_t i = 0; i < node.instances.size(); ++i) {
                const auto* inst = node.instances[i];
                if (!inst) continue;
                bool has_positional = false, has_named = false;
                for (uint32_t j = 0; j < inst->connections.size(); ++j) {
                    if (const auto* conn = inst->connections[j]) {
                        if (conn->as_if<OrderedPortConnectionSyntax>())
                            has_positional = true;
                        else if (conn->as_if<NamedPortConnectionSyntax>())
                            has_named = true;
                    }
                }
                if (style == "named" && has_positional)
                    push_diag(diags, sm, node.type.location(), instance_sev(),
                        LintCode::InstanceStyle,
                        "[instance] instance uses positional port connections; named connections required");
                else if (style == "positional" && has_named)
                    push_diag(diags, sm, node.type.location(), instance_sev(),
                        LintCode::InstanceStyle,
                        "[instance] instance uses named port connections; positional connections required");
                else if (style == "both" && has_positional && has_named)
                    push_diag(diags, sm, node.type.location(), instance_sev(),
                        LintCode::InstanceStyle,
                        "[instance] instance mixes positional and named port connections");
            }
        }
        if (instance_rules_on() && cfg.instance.stale_instance_diagnostic) {
            const auto module_name = std::string_view(node.type.valueText());
            if (const auto* current = find_current_module_ports(module_name)) {
                // Current/open-file facts come from the live AST.  They win over
                // the project index so unsaved edits are reflected immediately.
                check_stale_autoinst_connections(
                    node,
                    [&] { return current_position_count(*current->module); },
                    [&](const std::string& port) { return current->port_by_name.count(port) != 0; },
                    [&](auto&& fn) {
                        for (const auto& port : current->ports)
                            fn(port);
                    });
            } else if (const auto* project = find_project_module_entry(module_name)) {
                // Closed/project-file facts come from the immutable background
                // index snapshot.  Request-time diagnostics do not build or
                // merge project-wide indexes.
                check_stale_autoinst_connections(
                    node,
                    [&] { return position_count(project->port_order); },
                    [&](const std::string& port) { return project->port_by_name.count(port) != 0; },
                    [&](auto&& fn) {
                        for (const auto& port : project->ports) {
                            if (port.direction == "parameter" || port.direction == "localparam")
                                continue;
                            fn(port.name);
                        }
                    });
            }
        }
        visitDefault(node);
    }

    // ── naming: module name ───────────────────────────────────────────────────
    void handle(const ModuleDeclarationSyntax& node) {
        auto name = std::string(node.header->name.valueText());
        if (node.kind == SyntaxKind::ModuleDeclaration) {
            ++module_count_;
            if (module_rules_on() && cfg.module.one_module_per_file && module_count_ > 1)
                push_diag(diags, sm, node.header->name.location(), module_sev(),
                    LintCode::ModuleOnePerFile,
                    "[module] more than one module declared in this file");
            if (cfg.naming.enable) {
                chk_name(name, node.header->name.location(), module_re_,
                         cfg.naming.module_pattern, "module", LintCode::NamingModule);
                if (cfg.naming.check_module_filename && !file_stem_.empty() && name != file_stem_)
                    push_diag(diags, sm, node.header->name.location(), naming_sev(),
                        LintCode::NamingModuleFilename,
                        "[naming] module '" + name + "' does not match filename '" + file_stem_ + "'");
            }
        } else if (node.kind == SyntaxKind::InterfaceDeclaration) {
            if (cfg.naming.enable)
                chk_name(name, node.header->name.location(), interface_re_,
                         cfg.naming.interface_pattern, "interface", LintCode::NamingInterface);
        } else if (node.kind == SyntaxKind::PackageDeclaration) {
            if (cfg.naming.enable && cfg.naming.check_package_filename && !file_stem_.empty() &&
                name != file_stem_)
                push_diag(diags, sm, node.header->name.location(), naming_sev(),
                    LintCode::NamingPackageFilename,
                    "[naming] package '" + name + "' does not match filename '" + file_stem_ + "'");
        }
        visitDefault(node);
    }

    // ── naming: ANSI port names ───────────────────────────────────────────────
    void handle(const ImplicitAnsiPortSyntax& node) {
        if (cfg.naming.enable && (input_port_re_ || output_port_re_)) {
            PortDir dir = get_port_direction(*node.header);
            auto name = std::string(node.declarator->name.valueText());
            chk_port(name, node.declarator->name.location(), dir);
        }
        visitDefault(node);
    }

    // ── naming: non-ANSI port declarations ───────────────────────────────────
    void handle(const PortDeclarationSyntax& node) {
        if (cfg.naming.enable && (input_port_re_ || output_port_re_)) {
            PortDir dir = get_port_direction(*node.header);
            for (uint32_t i = 0; i < node.declarators.size(); ++i) {
                const auto* decl = node.declarators[i];
                if (!decl) continue;
                auto name = std::string(decl->name.valueText());
                chk_port(name, decl->name.location(), dir);
            }
        }
        visitDefault(node);
    }

    // ── naming: signal names (logic/wire/var declarations) ───────────────────
    void handle(const DataDeclarationSyntax& node) {
        if (cfg.naming.enable && signal_re_) {
            for (uint32_t i = 0; i < node.declarators.size(); ++i) {
                const auto* decl = node.declarators[i];
                if (!decl) continue;
                auto name = std::string(decl->name.valueText());
                chk_name(name, decl->name.location(), signal_re_,
                         cfg.naming.signal_pattern, "signal", LintCode::NamingSignal);
            }
        }
        visitDefault(node);
    }

    void handle(const TypedefDeclarationSyntax& node) {
        if (cfg.naming.enable) {
            if (node.type->kind == SyntaxKind::StructType)
                chk_name(std::string(node.name.valueText()), node.name.location(), struct_re_,
                         cfg.naming.struct_pattern, "struct", LintCode::NamingStruct);
            else if (node.type->kind == SyntaxKind::UnionType)
                chk_name(std::string(node.name.valueText()), node.name.location(), union_re_,
                         cfg.naming.union_pattern, "union", LintCode::NamingUnion);
            else if (node.type->kind == SyntaxKind::EnumType)
                chk_name(std::string(node.name.valueText()), node.name.location(), enum_re_,
                         cfg.naming.enum_pattern, "enum", LintCode::NamingEnum);
        }
        visitDefault(node);
    }

    void handle(const ParameterDeclarationSyntax& node) {
        if (cfg.naming.enable) {
            bool is_localparam = node.keyword.kind == TokenKind::LocalParamKeyword;
            const auto& re = is_localparam ? localparam_re_ : parameter_re_;
            const auto& pat = is_localparam ? cfg.naming.localparam_pattern : cfg.naming.parameter_pattern;
            const char* cat = is_localparam ? "localparam" : "parameter";
            const LintCode code =
                is_localparam ? LintCode::NamingLocalparam : LintCode::NamingParameter;
            for (uint32_t i = 0; i < node.declarators.size(); ++i) {
                const auto* decl = node.declarators[i];
                if (!decl) continue;
                chk_name(std::string(decl->name.valueText()), decl->name.location(), re, pat,
                         cat, code);
            }
        }
        visitDefault(node);
    }

    void handle(const NetDeclarationSyntax& node) {
        if (cfg.naming.enable && signal_re_) {
            for (uint32_t i = 0; i < node.declarators.size(); ++i) {
                const auto* decl = node.declarators[i];
                if (!decl) continue;
                auto name = std::string(decl->name.valueText());
                chk_name(name, decl->name.location(), signal_re_,
                         cfg.naming.signal_pattern, "signal", LintCode::NamingSignal);
            }
        }
        visitDefault(node);
    }

    // ── latch_inference_detection + register naming (always_ff) ──────────────
    void handle(const ProceduralBlockSyntax& node) {
        if (statement_rules_on() && cfg.statement.no_raw_always &&
            node.kind == SyntaxKind::AlwaysBlock)
            push_diag(diags, sm, node.keyword.location(), statement_sev(),
                LintCode::StatementRawAlways,
                "[statement] raw always block should use always_comb, always_ff, or always_latch");
        if (statement_rules_on() && cfg.statement.latch_inference_detection &&
            node.kind == SyntaxKind::AlwaysCombBlock) {
            if (has_latch_risk(*node.statement))
                push_diag(diags, sm, node.keyword.location(), statement_sev(),
                    LintCode::StatementLatchInference,
                    "[statement] always_comb block may infer a latch (incomplete if)");
        }
        bool was_ff = in_always_ff_;
        bool was_comb = in_always_comb_;
        if (node.kind == SyntaxKind::AlwaysFFBlock)
            in_always_ff_ = true;
        if (node.kind == SyntaxKind::AlwaysCombBlock)
            in_always_comb_ = true;
        visitDefault(node);
        in_always_ff_ = was_ff;
        in_always_comb_ = was_comb;
    }

    // ── naming: register names (nonblocking assignment LHS in always_ff) ─────
    void handle(const BinaryExpressionSyntax& node) {
        if (statement_rules_on() && cfg.statement.blocking_nonblocking_assignments) {
            if (in_always_ff_ && is_blocking_assignment(node.kind))
                push_diag(diags, sm, node.getFirstToken().location(), statement_sev(),
                    LintCode::StatementAssignmentKind,
                    "[statement] always_ff should use nonblocking assignments");
            else if (in_always_comb_ && node.kind == SyntaxKind::NonblockingAssignmentExpression)
                push_diag(diags, sm, node.getFirstToken().location(), statement_sev(),
                    LintCode::StatementAssignmentKind,
                    "[statement] always_comb should use blocking assignments");
        }
        if (in_always_ff_ && cfg.naming.enable && register_re_ &&
            node.kind == SyntaxKind::NonblockingAssignmentExpression) {
            Token tok = node.left->getFirstToken();
            if (tok.valid() && tok.kind == TokenKind::Identifier) {
                auto name = std::string(tok.valueText());
                chk_name(name, tok.location(), register_re_,
                         cfg.naming.register_pattern, "register", LintCode::NamingRegister);
            }
        }
        visitDefault(node);
    }

    void handle(const ConditionalStatementSyntax& node) {
        if (statement_rules_on() && cfg.statement.explicit_begin) {
            if (!is_block_statement(node.statement))
                push_diag(diags, sm, node.ifKeyword.location(), statement_sev(),
                    LintCode::StatementExplicitBegin,
                    "[statement] if statement body should use begin/end");
            if (node.elseClause && !node.elseClause->clause->as_if<ConditionalStatementSyntax>() &&
                !is_block_statement(node.elseClause->clause))
                push_diag(diags, sm, node.elseClause->elseKeyword.location(), statement_sev(),
                    LintCode::StatementExplicitBegin,
                    "[statement] else statement body should use begin/end");
        }
        visitDefault(node);
    }

    void handle(const LoopStatementSyntax& node) {
        if (statement_rules_on() && cfg.statement.explicit_begin && !is_block_statement(node.statement))
            push_diag(diags, sm, node.repeatOrWhile.location(), statement_sev(),
                LintCode::StatementExplicitBegin,
                "[statement] loop body should use begin/end");
        visitDefault(node);
    }

    void handle(const ForLoopStatementSyntax& node) {
        if (statement_rules_on() && cfg.statement.explicit_begin && !is_block_statement(node.statement))
            push_diag(diags, sm, node.forKeyword.location(), statement_sev(),
                LintCode::StatementExplicitBegin,
                "[statement] for loop body should use begin/end");
        visitDefault(node);
    }

    void handle(const ForeachLoopStatementSyntax& node) {
        if (statement_rules_on() && cfg.statement.explicit_begin && !is_block_statement(node.statement))
            push_diag(diags, sm, node.keyword.location(), statement_sev(),
                LintCode::StatementExplicitBegin,
                "[statement] foreach loop body should use begin/end");
        visitDefault(node);
    }

    void handle(const ForeverStatementSyntax& node) {
        if (statement_rules_on() && cfg.statement.explicit_begin && !is_block_statement(node.statement))
            push_diag(diags, sm, node.foreverKeyword.location(), statement_sev(),
                LintCode::StatementExplicitBegin,
                "[statement] forever body should use begin/end");
        visitDefault(node);
    }

    void handle(const DoWhileStatementSyntax& node) {
        if (statement_rules_on() && cfg.statement.explicit_begin && !is_block_statement(node.statement))
            push_diag(diags, sm, node.doKeyword.location(), statement_sev(),
                LintCode::StatementExplicitBegin,
                "[statement] do body should use begin/end");
        visitDefault(node);
    }
};

static std::vector<ParseDiagInfo> run_lint_impl(const DocumentState& state, const LintConfig& config,
                                                const SyntaxIndex* project_index,
                                                const ProjectIndexSnapshot* project_snapshot) {
    std::vector<ParseDiagInfo> diags;
    if (!config.enable)
        return diags;
    if (config.style.trailing_whitespace)
        diags = lint_trailing_whitespace(state.text);

    if (!state.tree)
        return diags;
    // Fast path: skip if no rules are enabled
    bool naming_active = config.naming.enable && (
        !config.naming.module_pattern.empty() ||
        !config.naming.input_port_pattern.empty() ||
        !config.naming.output_port_pattern.empty() ||
        !config.naming.signal_pattern.empty() ||
        !config.naming.register_pattern.empty() ||
        !config.naming.interface_pattern.empty() ||
        !config.naming.struct_pattern.empty() ||
        !config.naming.union_pattern.empty() ||
        !config.naming.enum_pattern.empty() ||
        !config.naming.parameter_pattern.empty() ||
        !config.naming.localparam_pattern.empty() ||
        config.naming.check_module_filename ||
        config.naming.check_package_filename);
    const bool instance_lint_active = config.instance.enable &&
        (!config.instance.module_instantiation_style.empty() || config.instance.stale_instance_diagnostic);
    if (!config.statement.case_missing_default && !config.function.functions_automatic &&
        !config.function.explicit_function_lifetime && !config.function.explicit_task_lifetime &&
        !instance_lint_active && config.function.function_call_style.empty() &&
        !(config.module.enable && config.module.one_module_per_file) &&
        !config.statement.latch_inference_detection &&
        !config.statement.explicit_begin && !config.statement.no_raw_always &&
        !config.statement.blocking_nonblocking_assignments && config.naming.register_pattern.empty() &&
        !naming_active)
        return diags;

    auto& sm = state.tree->sourceManager();
    // Most lint rules are pure SyntaxTree walks.  Do not synthesize a broad
    // file index just because lint is running on didChange; that puts indexing
    // back on the editing hot path.  The stale-autoinst rule needs module port
    // declarations, but current/open-file facts are derived from the live AST
    // below while closed/project facts are read from project_index.
    CurrentModulePortMap current_modules;
    if (config.instance.enable && config.instance.stale_instance_diagnostic) {
        CurrentModulePortCollector collector;
        state.tree->root().visit(collector);
        current_modules = std::move(collector.modules);
    }
    // slang v12 lists every `include`d buffer after the tree's own; a document
    // is parsed from one buffer, so its own is the first.
    const auto buffers = state.tree->getSourceBufferIds();
    LintVisitor v(config, *state.tree, current_modules, project_index, project_snapshot,
                  state.normalized_path, sm, file_stem_from_uri(state.uri),
                  buffers.first(std::min<size_t>(buffers.size(), 1)));
    state.tree->root().visit(v);
    v.diags.erase(std::remove_if(v.diags.begin(), v.diags.end(), [&](const auto& diag) {
        return !diag.uri.empty() && diag.uri != state.uri;
    }), v.diags.end());
    diags.insert(diags.end(), v.diags.begin(), v.diags.end());
    return diags;
}

std::vector<ParseDiagInfo> run_lint(const DocumentState& state, const LintConfig& config,
                                    const SyntaxIndex* project_index) {
    return run_lint_impl(state, config, project_index, nullptr);
}

std::vector<ParseDiagInfo> run_lint(const DocumentState& state, const LintConfig& config,
                                    const ProjectIndexSnapshot* project_index) {
    return run_lint_impl(state, config, nullptr, project_index);
}
