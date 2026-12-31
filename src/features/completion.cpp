#include "completion.hpp"
#include "../design_units.hpp"
#include "../name_resolver.hpp"
#include "../dynamic_file_index.hpp"
#include "../syntax_index.hpp"
#include "../syntax_index_shared.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <slang/parsing/TokenKind.h>
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

// ── Text helpers ──────────────────────────────────────────────────────────────

// Convert 0-based LSP (line, character) to byte offset in text.
//
// `character` is a UTF-16 code unit count, not a byte count, so it cannot be
// added to the line start directly -- see lsp_position_to_byte_offset().
static size_t position_to_offset(const std::string& text, int line, int col) {
    return std::min(lsp_position_to_byte_offset(text, line, col), text.size());
}

// Read an identifier backwards from pos. Returns the word in forward order;
// updates pos to the new start (before the word).
static std::string backward_read_word(const std::string& text, size_t& pos) {
    const size_t end = pos;
    while (pos > 0 && is_identifier_char(text[pos - 1]))
        --pos;
    return text.substr(pos, end - pos);
}

static void backward_skip_ws(const std::string& text, size_t& pos) {
    while (pos > 0 && std::isspace((unsigned char)text[pos - 1]))
        --pos;
}

/// How far an `include path is looked for either side of the cursor: a huge
/// one-line netlist must not make every completion scan its line.
static constexpr size_t kIncludePathScanBytes = 512;

/// The offset just past the opening '"' when @p offset is inside an
/// `include "… path on its line, else nullopt.
static std::optional<size_t> include_path_start(const std::string& text, size_t offset) {
    const size_t floor = offset > kIncludePathScanBytes ? offset - kIncludePathScanBytes : 0;
    size_t quote = offset;
    while (quote > floor && text[quote - 1] != '"' && text[quote - 1] != '\n')
        --quote;
    if (quote == 0 || text[quote - 1] != '"')
        return std::nullopt;
    size_t tmp = quote - 1;
    backward_skip_ws(text, tmp);
    const std::string kw = backward_read_word(text, tmp);
    if (kw == "include" && tmp > 0 && text[tmp - 1] == '`')
        return quote;
    return std::nullopt;
}

static bool range_contains_offset(const slang::SourceRange& range, size_t offset);

// Offset of `token` in the document the user is editing.
//
// A token written inside a macro argument is reported at an expansion
// location, whose offset belongs to the expansion buffer and has nothing to do
// with the cursor.  Mapping it back to where it was typed is what lets
// `` `uvm_info("ID", $sformatf("%0h", item.| ), UVM_MEDIUM) `` be recognized as
// member access at all.
static std::optional<size_t> completion_original_offset(const slang::SourceManager& sm,
                                                        slang::BufferID document_buffer,
                                                        slang::SourceLocation loc) {
    if (!loc.valid())
        return std::nullopt;
    const auto file_loc = sm.isMacroLoc(loc) ? sm.getFullyOriginalLoc(loc) : loc;
    if (!file_loc.valid() || file_loc.buffer() != document_buffer)
        return std::nullopt;
    return file_loc.offset();
}

static slang::BufferID completion_document_buffer(const slang::syntax::SyntaxTree& tree) {
    auto start = tree.root().sourceRange().start();
    if (!start.valid())
        return slang::BufferID{};
    start = tree.sourceManager().getFullyExpandedLoc(start); // a macro may write it

    // The first token of the tree belongs to an `include`d header whenever the
    // file opens with an include that carries declarations.  The document the
    // user is editing is the root of that include chain, so walk out of every
    // included buffer instead of trusting the first token's buffer.
    const auto& sm = tree.sourceManager();
    auto buffer = start.buffer();
    while (buffer.valid()) {
        const auto included_from = sm.getIncludedFrom(buffer);
        if (!included_from.valid())
            break;
        buffer = included_from.buffer();
    }
    return buffer;
}

static size_t token_start_offset(const slang::parsing::Token& token) {
    if (!token || token.isMissing() || !token.location().valid())
        return SIZE_MAX;
    return token.location().offset();
}

static size_t token_end_offset(const slang::parsing::Token& token) {
    const size_t start = token_start_offset(token);
    if (start == SIZE_MAX)
        return SIZE_MAX;
    return start + token.rawText().size();
}

static bool token_delimited_region_contains(const slang::parsing::Token& open,
                                            const slang::parsing::Token& close,
                                            size_t offset) {
    const size_t open_end = token_end_offset(open);
    if (open_end == SIZE_MAX || open_end > offset)
        return false;

    const size_t close_start = token_start_offset(close);
    if (close_start == SIZE_MAX)
        return true;
    return offset <= close_start;
}

static bool is_assignment_expression_kind(slang::syntax::SyntaxKind kind) {
    using slang::syntax::SyntaxKind;
    switch (kind) {
    case SyntaxKind::AssignmentExpression:
    case SyntaxKind::NonblockingAssignmentExpression:
    case SyntaxKind::AddAssignmentExpression:
    case SyntaxKind::SubtractAssignmentExpression:
    case SyntaxKind::MultiplyAssignmentExpression:
    case SyntaxKind::DivideAssignmentExpression:
    case SyntaxKind::ModAssignmentExpression:
    case SyntaxKind::AndAssignmentExpression:
    case SyntaxKind::OrAssignmentExpression:
    case SyntaxKind::XorAssignmentExpression:
    case SyntaxKind::LogicalLeftShiftAssignmentExpression:
    case SyntaxKind::LogicalRightShiftAssignmentExpression:
    case SyntaxKind::ArithmeticLeftShiftAssignmentExpression:
    case SyntaxKind::ArithmeticRightShiftAssignmentExpression:
        return true;
    default:
        return false;
    }
}

struct NamedArgumentSyntaxContext {
    CompletionContextKind kind{CompletionContextKind::Identifier};
    std::string scope_name;
    std::unordered_set<std::string> connected_names;
};

static void collect_named_params_before_dot(const slang::syntax::ParameterValueAssignmentSyntax& node,
                                            size_t dot_offset,
                                            std::unordered_set<std::string>& out) {
    using namespace slang::syntax;
    for (const auto* param : node.parameters) {
        if (!param)
            continue;
        if (const auto* named = param->as_if<NamedParamAssignmentSyntax>()) {
            const size_t named_dot = token_start_offset(named->dot);
            if (named_dot != SIZE_MAX && named_dot < dot_offset && named->name &&
                !named->name.isMissing()) {
                out.insert(std::string(named->name.valueText()));
            }
        }
    }
}

static void collect_named_ports_before_dot(const slang::syntax::HierarchicalInstanceSyntax& node,
                                           size_t dot_offset,
                                           std::unordered_set<std::string>& out) {
    using namespace slang::syntax;
    for (const auto* conn : node.connections) {
        if (!conn)
            continue;
        if (const auto* named = conn->as_if<NamedPortConnectionSyntax>()) {
            const size_t named_dot = token_start_offset(named->dot);
            if (named_dot != SIZE_MAX && named_dot < dot_offset && named->name &&
                !named->name.isMissing()) {
                out.insert(std::string(named->name.valueText()));
            }
        }
    }
}

static std::optional<NamedArgumentSyntaxContext>
syntax_named_argument_context_at_dot(const slang::syntax::SyntaxTree& tree, size_t dot_offset) {
    using namespace slang::syntax;

    struct NamedArgVisitor : public SyntaxVisitor<NamedArgVisitor> {
        size_t dot_offset;
        std::optional<NamedArgumentSyntaxContext> result;
        std::string current_instantiation_type;

        explicit NamedArgVisitor(size_t dot_offset) : dot_offset(dot_offset) {}

        bool done() const { return result.has_value(); }

        void handle(const HierarchyInstantiationSyntax& node) {
            if (done())
                return;

            const std::string saved_type = current_instantiation_type;
            current_instantiation_type = std::string(node.type.valueText());

            if (node.parameters) {
                bool parameter_dot =
                    token_delimited_region_contains(node.parameters->openParen,
                                                    node.parameters->closeParen, dot_offset) ||
                    range_contains_offset(node.parameters->sourceRange(), dot_offset);
                for (const auto* param : node.parameters->parameters) {
                    if (!param)
                        continue;
                    if (const auto* named = param->as_if<NamedParamAssignmentSyntax>()) {
                        if (token_start_offset(named->dot) == dot_offset) {
                            parameter_dot = true;
                            break;
                        }
                    }
                }

                if (parameter_dot) {
                    NamedArgumentSyntaxContext ctx;
                    ctx.kind = CompletionContextKind::Parameter;
                    ctx.scope_name = current_instantiation_type;
                    collect_named_params_before_dot(*node.parameters, dot_offset,
                                                    ctx.connected_names);
                    result = std::move(ctx);
                    current_instantiation_type = saved_type;
                    return;
                }
            }

            visitDefault(node);
            current_instantiation_type = saved_type;
        }

        void handle(const HierarchicalInstanceSyntax& node) {
            if (done() || current_instantiation_type.empty()) {
                visitDefault(node);
                return;
            }

            bool port_dot = token_delimited_region_contains(node.openParen, node.closeParen,
                                                            dot_offset) ||
                            range_contains_offset(node.sourceRange(), dot_offset);
            for (const auto* conn : node.connections) {
                if (!conn)
                    continue;
                if (const auto* named = conn->as_if<NamedPortConnectionSyntax>()) {
                    if (token_start_offset(named->dot) == dot_offset) {
                        port_dot = true;
                        break;
                    }
                }
            }

            if (port_dot) {
                NamedArgumentSyntaxContext ctx;
                ctx.kind = CompletionContextKind::NamedPort;
                ctx.scope_name = current_instantiation_type;
                collect_named_ports_before_dot(node, dot_offset, ctx.connected_names);
                result = std::move(ctx);
                return;
            }

            visitDefault(node);
        }
    };

    NamedArgVisitor visitor(dot_offset);
    tree.root().visit(visitor);
    return visitor.result;
}

// Find the byte offset of the '(' that opens the argument list enclosing
// cursor_offset (paren depth 0 when scanning backward). Returns text.size()
// if not found.  String literals are skipped so parens inside them do not
// confuse the depth counter (e.g. `$display(")")` before an event control).
static size_t find_opening_paren(const std::string& text, size_t cursor_offset) {
    if (cursor_offset == 0) return text.size();
    int depth = 0;
    size_t pos = cursor_offset;
    while (pos > 0) {
        --pos;
        const char c = text[pos];
        if (c == '"') {
            // pos is at a closing '"'; scan backward for the matching opening '"'.
            while (pos > 0) {
                --pos;
                if (text[pos] != '"') continue;
                // Count preceding backslashes to detect escaped quotes.
                size_t bp = pos;
                int bs = 0;
                while (bp > 0 && text[bp - 1] == '\\') { ++bs; --bp; }
                if (bs % 2 == 0) break; // unescaped: this is the opening '"'
            }
            continue;
        }
        if (c == ')') ++depth;
        else if (c == '(') {
            if (depth == 0) return pos;
            --depth;
        }
    }
    return text.size();
}

static bool paren_is_event_control(const std::string& text, size_t open) {
    size_t pos = open;
    backward_skip_ws(text, pos);
    return pos > 0 && text[pos - 1] == '@';
}

// Prefix / fuzzy match score. Returns 0 when there is no match.
// Higher score = better match.
// Score tiers: 100 = exact case-insensitive prefix (minus length penalty),
//              50  = no prefix typed (show all),
//              30  = fuzzy subsequence match.
// rank_and_sort adds scope (+30), same-type (+500), and expected-type (+1000) bonuses.
static int prefix_score(std::string_view candidate, std::string_view pre) {
    if (pre.empty()) return 50;

    // Exact case-insensitive prefix match
    if (candidate.size() >= pre.size()) {
        bool ok = true;
        for (size_t i = 0; i < pre.size(); ++i) {
            if (std::tolower((unsigned char)candidate[i]) !=
                std::tolower((unsigned char)pre[i])) {
                ok = false;
                break;
            }
        }
        if (ok) {
            // Exact label == prefix is highest; longer candidate = slightly lower
            return 100 - (int)std::min((size_t)49, candidate.size() - pre.size());
        }
    }

    // Fuzzy: all prefix chars appear in order inside candidate
    size_t pi = 0;
    for (size_t ci = 0; ci < candidate.size() && pi < pre.size(); ++ci) {
        if (std::tolower((unsigned char)candidate[ci]) ==
            std::tolower((unsigned char)pre[pi]))
            ++pi;
    }
    return (pi == pre.size()) ? 30 : 0;
}

static std::string infer_current_scope_from_index(const SyntaxIndex& index, int line) {
    const int one_based = line + 1;
    std::string best;
    int best_line = -1;
    for (const auto& m : index.modules) {
        if (m.line > 0 && m.line <= one_based && m.line > best_line) {
            best = m.name;
            best_line = m.line;
        }
    }
    return best;
}

static bool range_contains_offset(const slang::SourceRange& range, size_t offset) {
    if (!range.start().valid() || !range.end().valid())
        return false;
    return range.start().offset() <= offset && offset <= range.end().offset();
}

/// Whether @p range, which stands in @p buffer or not at all, contains @p offset:
/// not one of a file that is `include`d, whose offsets are its own.
static bool range_contains_offset(const slang::SourceManager& sm, slang::BufferID buffer,
                                  const slang::SourceRange& range, size_t offset) {
    if (!range.start().valid() || !range.end().valid())
        return false;
    const auto start = sm.getFullyExpandedLoc(range.start());
    const auto end = sm.getFullyExpandedLoc(range.end());
    return start.buffer() == buffer && end.buffer() == buffer && start.offset() <= offset &&
           offset <= end.offset();
}

/// A 0-based line and UTF-16 column.
static std::pair<int, int> place_in(const std::string& text, size_t offset) {
    offset = std::min(offset, text.size());
    const auto line = std::count(text.begin(), text.begin() + long(offset), '\n');
    const auto start = line == 0 ? 0 : text.rfind('\n', offset - 1) + 1;
    return {int(line), lsp_column_width(std::string_view(text).substr(start, offset - start))};
}

/// Where the class around @p node is, as Analyzer::members_of_class() takes it.
static std::vector<std::string> class_path(const slang::syntax::SyntaxNode* node) {
    using namespace slang::syntax;
    std::vector<std::string> path;
    for (; node; node = node->parent) {
        if (const auto* cls = node->as_if<ClassDeclarationSyntax>())
            path.emplace_back(cls->name.valueText());
        else if (const auto* module = node->as_if<ModuleDeclarationSyntax>())
            path.emplace_back(module->header->name.valueText());
        else if (const auto* block = node->as_if<GenerateBlockSyntax>()) {
            const std::string name(block->beginName ? block->beginName->name.valueText()
                                   : block->label   ? block->label->name.valueText()
                                                    : std::string_view{});
            if (!name.empty() && !name.starts_with('#'))
                path.push_back(name);
        } else if (const auto* body = node->as_if<FunctionDeclarationSyntax>())
            if (const auto* name = body->prototype->name->as_if<ScopedNameSyntax>())
                path.push_back(std::string(name->left->getLastToken().valueText()) +
                               "::" + std::string(name->right->getLastToken().valueText()));
    }
    std::ranges::reverse(path);
    return path;
}

/// @p in_class receives the class_path() of the scope when it is a class.
static std::string infer_current_scope(const DocumentState& state, const SyntaxIndex& index,
                                       size_t offset, int line,
                                       std::vector<std::string>* in_class = nullptr) {
    if (!state.tree)
        return infer_current_scope_from_index(index, line);

    using namespace slang::syntax;

    struct Visitor : public SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        slang::BufferID buffer;
        size_t offset;
        std::string result;
        size_t best_width{SIZE_MAX};
        const SyntaxNode* cls{nullptr};

        Visitor(const slang::SourceManager& sm, slang::BufferID buffer, size_t offset)
            : sm(sm), buffer(buffer), offset(offset) {}

        void consider(const SyntaxNode& node, const slang::parsing::Token& token, bool is_class) {
            std::string name(token.valueText());
            if (name.empty())
                return;
            const auto range = node.sourceRange();
            if (!range_contains_offset(sm, buffer, range, offset))
                return;
            const size_t width = sm.getFullyExpandedLoc(range.end()).offset() -
                                 sm.getFullyExpandedLoc(range.start()).offset();
            if (width <= best_width) {
                best_width = width;
                result = std::move(name);
                cls = is_class ? &node : nullptr;
            }
        }

        void handle(const ModuleDeclarationSyntax& node) {
            consider(node, node.header->name, false);
            visitDefault(node);
        }

        void handle(const ClassDeclarationSyntax& node) {
            consider(node, node.name, true);
            visitDefault(node);
        }

        // `function void C::m(...)` outside the class: its body is C's scope.
        void handle(const FunctionDeclarationSyntax& node) {
            const auto* scoped = node.prototype && node.prototype->name
                                     ? node.prototype->name->as_if<ScopedNameSyntax>()
                                     : nullptr;
            if (scoped && scoped->left && scoped->left->getLastToken())
                consider(node, scoped->left->getLastToken(), true);
        }
    };

    Visitor visitor(state.tree->sourceManager(), completion_document_buffer(*state.tree), offset);
    state.tree->root().visit(visitor);
    if (in_class)
        *in_class = class_path(visitor.cls);
    if (!visitor.result.empty())
        return visitor.result;
    return infer_current_scope_from_index(index, line);
}

static KeywordContextKind infer_keyword_context(const DocumentState& state, size_t offset) {
    if (!state.tree)
        return KeywordContextKind::General;

    using namespace slang::syntax;

    struct Visitor : public SyntaxVisitor<Visitor> {
        size_t offset;
        KeywordContextKind result{KeywordContextKind::General};
        size_t best_width{SIZE_MAX};

        explicit Visitor(size_t offset) : offset(offset) {}

        void consider(const SyntaxNode& node, KeywordContextKind kind) {
            const auto range = node.sourceRange();
            if (!range_contains_offset(range, offset))
                return;
            const size_t width = range.end().offset() - range.start().offset();
            if (width <= best_width) {
                best_width = width;
                result = kind;
            }
        }

        void handle(const ClassDeclarationSyntax& node) {
            consider(node, KeywordContextKind::Class);
            visitDefault(node);
        }

        void handle(const CovergroupDeclarationSyntax& node) {
            consider(node, KeywordContextKind::Covergroup);
            visitDefault(node);
        }

        void handle(const StatementSyntax& node) {
            consider(node, KeywordContextKind::Procedural);
            visitDefault(node);
        }

        void handle(const ModuleDeclarationSyntax& node) {
            consider(node, KeywordContextKind::ModuleItem);
            visitDefault(node);
        }
    };

    Visitor visitor(offset);
    state.tree->root().visit(visitor);
    return visitor.result;
}

static void dedupe_completion_items(std::vector<lsCompletionItem>& items) {
    std::unordered_set<std::string> seen;
    std::vector<lsCompletionItem> deduped;
    deduped.reserve(items.size());

    for (auto& item : items) {
        // Preserve layer priority by keeping the first equivalent item.  The
        // caller appends current/open-buffer items before project-shard items,
        // so unsaved text wins over background facts without needing a flat
        // project merge.
        std::string key = item.label;
        key.push_back('\x1f');
        key += std::to_string(item.kind ? static_cast<int>(*item.kind) : -1);
        key.push_back('\x1f');
        if (item.insertText)
            key += *item.insertText;
        if (!seen.insert(std::move(key)).second)
            continue;
        deduped.push_back(std::move(item));
    }

    items = std::move(deduped);
}

/// What @p state imports at 0-based @p line and @p col: from the `import` on, to the end of
/// the module, interface or package it is in, or of the file.
static std::vector<CompletionContext::Import> imports_at(const DocumentState& state, int line,
                                                         int col) {
    std::vector<CompletionContext::Import> imports;
    if (!state.tree)
        return imports;
    using namespace slang::syntax;
    struct Visitor : SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        std::pair<int, int> cursor; ///< 1-based line, 0-based column
        std::vector<CompletionContext::Import>& imports;
        slang::BufferID buffer; ///< of what is walked; the unit's own, whatever it `include`s

        Visitor(const slang::SourceManager& sm, std::pair<int, int> cursor,
                std::vector<CompletionContext::Import>& imports)
            : sm(sm), cursor(cursor), imports(imports) {}

        void handle(const ModuleDeclarationSyntax& node) {
            const auto end = syntax_end_pos_line1_col0(sm, node);
            if (end.first != 0 && cursor >= end)
                return;
            const auto outside = std::exchange(
                buffer, sm.getFullyExpandedLoc(node.sourceRange().start()).buffer());
            visitDefault(node);
            buffer = outside;
        }
        void handle(const PackageImportDeclarationSyntax& node) {
            // Where the unit's own file spells it: a macro's usage, not its define.
            if (cursor < spelled_pos_line1_col0(sm, node.keyword.location(), buffer))
                return;
            for (const auto* item : node.items)
                if (item)
                    imports.push_back(
                        {token_value_text(item->package),
                         item->item.kind == slang::parsing::TokenKind::Star
                             ? std::string{}
                             : token_value_text(item->item)});
        }
    } visitor(state.tree->sourceManager(), {line + 1, col}, imports);
    const auto& root = state.tree->root();
    // End of file is always in the file itself, unlike its first token.
    if (const auto eof = root.getLastToken())
        visitor.buffer = visitor.sm.getFullyExpandedLoc(eof.location()).buffer();
    root.visit(visitor);
    return imports;
}

static bool value_visible_in_context(const SyntaxIndex& index, const CompletionContext& ctx,
                                     const ValueEntry& value) {
    if (!ctx.current_scope_name.empty() && !value.parent_scope.empty() &&
        value.parent_scope != ctx.current_scope_name) {
        if (!index.package_names.count(value.parent_scope))
            return false;

        if (!ctx.imported(value.parent_scope, value.name))
            return false;
    }

    return true;
}

static bool package_symbol_visible_in_identifier_context(const SyntaxIndex& index,
                                                         const CompletionContext& ctx,
                                                         std::string_view package_name,
                                                         std::string_view symbol_name) {
    if (package_name.empty() || !index.package_names.count(std::string(package_name)))
        return true;

    if (ctx.current_scope_name == package_name)
        return true;

    return ctx.imported(package_name, symbol_name);
}

static bool module_name_visible_in_identifier_context(const SyntaxIndex& index,
                                                      const CompletionContext& ctx,
                                                      const ModuleEntry& module) {
    // Package names are global namespace qualifiers.  Keeping them visible lets
    // users type `uvm_pkg::` even when package members themselves are hidden
    // until imported or explicitly scoped.
    if (index.package_names.count(module.name))
        return true;

    // Module/interface names are useful where an instantiation or declaration
    // can start.  They are noise in procedural expression contexts such as
    // `state = |`, so hide them there instead of globally removing
    // instantiation completion.
    return ctx.keyword_context != KeywordContextKind::Procedural;
}

// ── Item construction helper ──────────────────────────────────────────────────

static lsCompletionItem make_item(std::string label, lsCompletionItemKind kind) {
    lsCompletionItem item;
    item.label = std::move(label);
    item.kind = optional<lsCompletionItemKind>(kind);
    return item;
}

static std::string completion_ast_text(const slang::syntax::SyntaxNode& node) {
    return trim_copy(node.toString());
}

static void push_unique_item(std::vector<lsCompletionItem>& items,
                             std::unordered_set<std::string>& seen,
                             std::string name,
                             lsCompletionItemKind kind,
                             std::string detail = {}) {
    if (name.empty() || !seen.insert(name).second)
        return;
    auto item = make_item(std::move(name), kind);
    if (!detail.empty())
        item.detail = optional<std::string>(std::move(detail));
    items.push_back(std::move(item));
}

static std::vector<lsCompletionItem>
current_file_identifier_items_from_ast(const DocumentState& state, const CompletionContext& ctx) {
    std::vector<lsCompletionItem> items;
    if (!state.tree)
        return items;
    std::unordered_set<std::string> seen;
    const size_t offset = position_to_offset(state.text, ctx.line, ctx.col);

    using namespace slang::syntax;
    struct Visitor : SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        slang::BufferID buffer;
        const CompletionContext& ctx;
        size_t offset;
        std::vector<lsCompletionItem>& items;
        std::unordered_set<std::string>& seen;
        bool in_current_module{false};
        bool in_subroutine{false};
        int package_depth{0};
        std::vector<bool> block_contains_cursor;

        Visitor(const slang::SourceManager& sm, slang::BufferID buffer,
                const CompletionContext& ctx, size_t offset, std::vector<lsCompletionItem>& items,
                std::unordered_set<std::string>& seen)
            : sm(sm), buffer(buffer), ctx(ctx), offset(offset), items(items), seen(seen) {}

        bool contains(const SyntaxNode& node) const {
            return range_contains_offset(sm, buffer, node.sourceRange(), offset);
        }

        bool before_cursor(const slang::parsing::Token& token) const {
            return token && token.location().valid() && token.location().offset() <= offset;
        }

        void handle(const ModuleDeclarationSyntax& node) {
            const std::string name(node.header->name.valueText());
            if (node.kind == SyntaxKind::PackageDeclaration) {
                push_unique_item(items, seen, name, lsCompletionItemKind::Module, "package");
                ++package_depth;
                visitDefault(node);
                --package_depth;
                return;
            }
            if (module_name_visible_in_identifier_context(SyntaxIndex{}, ctx,
                                                          ModuleEntry{.name = name}))
                push_unique_item(items, seen, name, lsCompletionItemKind::Module, "module");

            const bool old = in_current_module;
            in_current_module = contains(node);
            if (in_current_module)
                visitDefault(node);
            in_current_module = old;
        }

        void handle(const ClassDeclarationSyntax& node) {
            if (package_depth == 0)
                push_unique_item(items, seen, std::string(node.name.valueText()),
                                 lsCompletionItemKind::Class);
            // The class the cursor is in contributes its properties and the
            // enclosing method's locals, like a module does.
            if (!contains(node))
                return;
            const bool old = in_current_module;
            in_current_module = true;
            visitDefault(node);
            in_current_module = old;
        }

        // Another subroutine's locals are not in scope; the one the cursor is
        // in -- `task cls::m` outside its class included -- is.
        void handle(const FunctionDeclarationSyntax& node) {
            if (!contains(node))
                return;
            const bool old = in_current_module;
            in_current_module = in_subroutine = true;
            visitDefault(node);
            in_current_module = old;
            in_subroutine = false;
        }

        void handle(const FunctionPortSyntax& node) {
            if (in_subroutine && node.declarator)
                push_unique_item(items, seen, std::string(node.declarator->name.valueText()),
                                 lsCompletionItemKind::Variable,
                                 node.dataType ? completion_ast_text(*node.dataType) : "");
        }

        void handle(const TypedefDeclarationSyntax& node) {
            if (package_depth > 0)
                return;
            push_unique_item(items, seen, std::string(node.name.valueText()),
                             node.type->kind == SyntaxKind::EnumType ? lsCompletionItemKind::Enum
                                                                     : lsCompletionItemKind::TypeParameter);
            if (const auto* enum_type = node.type->as_if<EnumTypeSyntax>()) {
                for (const auto* member : enum_type->members) {
                    if (member)
                        push_unique_item(items, seen, std::string(member->name.valueText()),
                                         lsCompletionItemKind::EnumMember);
                }
            }
        }

        void handle(const BlockStatementSyntax& node) {
            if (!in_current_module)
                return;
            block_contains_cursor.push_back(contains(node));
            visitDefault(node);
            block_contains_cursor.pop_back();
        }

        bool visible_here() const {
            return block_contains_cursor.empty() ||
                   std::find(block_contains_cursor.begin(), block_contains_cursor.end(), true) !=
                       block_contains_cursor.end();
        }

        void handle(const DataDeclarationSyntax& node) {
            if (!in_current_module || !visible_here())
                return;
            const auto type = completion_ast_text(*node.type);
            for (const auto* decl : node.declarators) {
                if (!decl || !before_cursor(decl->name))
                    continue;
                push_unique_item(items, seen, std::string(decl->name.valueText()),
                                 lsCompletionItemKind::Variable, type);
            }
            visitDefault(node);
        }

        void handle(const LocalVariableDeclarationSyntax& node) {
            if (!in_current_module || !visible_here())
                return;
            const auto type = completion_ast_text(*node.type);
            for (const auto* decl : node.declarators) {
                if (!decl || !before_cursor(decl->name))
                    continue;
                push_unique_item(items, seen, std::string(decl->name.valueText()),
                                 lsCompletionItemKind::Variable, type);
            }
            visitDefault(node);
        }

        void handle(const PortDeclarationSyntax& node) {
            if (!in_current_module)
                return;
            const auto type = completion_ast_text(*node.header);
            for (const auto* decl : node.declarators) {
                if (decl)
                    push_unique_item(items, seen, std::string(decl->name.valueText()),
                                     lsCompletionItemKind::Variable, type);
            }
        }
    };

    Visitor visitor(state.tree->sourceManager(), completion_document_buffer(*state.tree), ctx, offset,
                    items, seen);
    state.tree->root().visit(visitor);
    return items;
}

static std::string current_ast_decl_text(const slang::syntax::SyntaxNode& node) {
    return trim_copy(node.toString());
}

/// What can be connected in `m u (.` or overridden in `m #(.`, of the module @p ctx is in.
static std::vector<lsCompletionItem> named_argument_items(DesignUnits& units,
                                                          const CompletionContext& ctx) {
    std::vector<lsCompletionItem> items;
    const auto* unit = units.find(ctx.scope_name);
    if (!unit)
        return items;
    const bool parameters = ctx.kind == CompletionContextKind::Parameter;
    for (const auto& port : unit->module->ports) {
        // A module's parameters are among its ports.
        if (port.is_parameter() != parameters ||
            ctx.connected_ports.contains(port.name))
            continue;
        std::string detail = port.direction + (port.type.empty() ? "" : " " + port.type);
        if (!port.default_value.empty())
            detail += " = " + port.default_value;
        lsCompletionItem item;
        item.label = "." + port.name;
        item.filterText = optional<std::string>(port.name);
        item.kind = optional<lsCompletionItemKind>(parameters ? lsCompletionItemKind::Constant
                                                              : lsCompletionItemKind::Field);
        item.detail = optional<std::string>(std::move(detail));
        // Without the dot, which is the character that asked and is there already: a
        // client then replaces the word typed after it.
        item.insertText = optional<std::string>(
            port.name + (parameters ? "(${1:})" : "(${1:" + port.name + "})"));
        item.insertTextFormat = optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
        items.push_back(std::move(item));
    }
    return items;
}

static std::vector<lsCompletionItem>
current_file_macro_items_from_ast(const DocumentState& state, bool with_backtick) {
    std::vector<lsCompletionItem> items;
    if (!state.tree)
        return items;
    std::unordered_set<std::string> seen;
    const auto& sm = state.tree->sourceManager();
    for (const auto* def : state.tree->getDefinedMacros()) {
        if (!def || !def->name || !def->name.location().valid() || !sm.isFileLoc(def->name.location()))
            continue;
        std::string name(def->name.valueText());
        if (!seen.insert(name).second)
            continue;
        auto item = make_item(with_backtick ? "`" + name : name,
                              def->formalArguments ? lsCompletionItemKind::Function
                                                   : lsCompletionItemKind::Constant);
        if (def->formalArguments) {
            std::string snippet = name + "(";
            int idx = 1;
            for (const auto* arg : def->formalArguments->args) {
                if (!arg)
                    continue;
                if (idx > 1)
                    snippet += ", ";
                snippet += "${" + std::to_string(idx++) + ":" + std::string(arg->name.valueText()) + "}";
            }
            snippet += ")";
            item.insertText = optional<std::string>(std::move(snippet));
            item.insertTextFormat = optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
        }
        items.push_back(std::move(item));
    }
    return items;
}

static void current_ast_emit_package_member(const slang::syntax::MemberSyntax& member,
                                            std::vector<lsCompletionItem>& items,
                                            std::unordered_set<std::string>& seen) {
    using namespace slang::syntax;
    if (const auto* td = member.as_if<TypedefDeclarationSyntax>()) {
        push_unique_item(items, seen, std::string(td->name.valueText()),
                         td->type->kind == SyntaxKind::EnumType ? lsCompletionItemKind::Enum
                                                                : lsCompletionItemKind::TypeParameter);
        if (const auto* enum_type = td->type->as_if<EnumTypeSyntax>()) {
            for (const auto* em : enum_type->members) {
                if (em)
                    push_unique_item(items, seen, std::string(em->name.valueText()),
                                     lsCompletionItemKind::EnumMember);
            }
        }
    } else if (const auto* cls = member.as_if<ClassDeclarationSyntax>()) {
        push_unique_item(items, seen, std::string(cls->name.valueText()), lsCompletionItemKind::Class);
    } else if (const auto* fn = member.as_if<FunctionDeclarationSyntax>()) {
        push_unique_item(items, seen, completion_ast_text(*fn->prototype->name),
                         lsCompletionItemKind::Function);
    } else if (const auto* data = member.as_if<DataDeclarationSyntax>()) {
        for (const auto* decl : data->declarators) {
            if (decl)
                push_unique_item(items, seen, std::string(decl->name.valueText()),
                                 lsCompletionItemKind::Variable);
        }
    } else if (const auto* ps = member.as_if<ParameterDeclarationStatementSyntax>()) {
        if (const auto* param = ps->parameter->as_if<ParameterDeclarationSyntax>()) {
            for (const auto* decl : param->declarators) {
                if (decl)
                    push_unique_item(items, seen, std::string(decl->name.valueText()),
                                     lsCompletionItemKind::Constant);
            }
        }
    }
}

/// Every class this buffer declares, for the contexts that admit only a class
/// name: `new` and an `extends`/`implements` base.
static std::vector<lsCompletionItem>
current_file_class_name_items_from_ast(const DocumentState& state) {
    std::vector<lsCompletionItem> items;
    if (!state.tree)
        return items;
    std::unordered_set<std::string> seen;
    using namespace slang::syntax;
    struct Visitor : SyntaxVisitor<Visitor> {
        std::vector<lsCompletionItem>& items;
        std::unordered_set<std::string>& seen;
        Visitor(std::vector<lsCompletionItem>& items, std::unordered_set<std::string>& seen)
            : items(items), seen(seen) {}
        void handle(const ClassDeclarationSyntax& node) {
            push_unique_item(items, seen, std::string(node.name.valueText()), lsCompletionItemKind::Class);
            visitDefault(node);
        }
    } visitor(items, seen);
    state.tree->root().visit(visitor);
    return items;
}

static void append_current_file_imported_package_items(const DocumentState& state,
                                                       const CompletionContext& ctx,
                                                       std::vector<lsCompletionItem>& items) {
    if (!state.tree)
        return;
    std::unordered_set<std::string> imported_pkgs;
    std::unordered_set<std::string> wildcard_pkgs;
    std::unordered_set<std::string> explicit_symbols;
    for (const auto& import : ctx.imports) {
        imported_pkgs.insert(import.package);
        if (import.symbol.empty())
            wildcard_pkgs.insert(import.package);
        else
            explicit_symbols.insert(import.symbol);
    }
    using namespace slang::syntax;
    if (imported_pkgs.empty())
        return;
    std::unordered_set<std::string> seen;
    struct PackageVisitor : SyntaxVisitor<PackageVisitor> {
        const std::unordered_set<std::string>& pkgs;
        const std::unordered_set<std::string>& wildcard_pkgs;
        const std::unordered_set<std::string>& explicit_symbols;
        std::vector<lsCompletionItem>& items;
        std::unordered_set<std::string>& seen;
        PackageVisitor(const std::unordered_set<std::string>& pkgs,
                       const std::unordered_set<std::string>& wildcard_pkgs,
                       const std::unordered_set<std::string>& explicit_symbols,
                       std::vector<lsCompletionItem>& items, std::unordered_set<std::string>& seen)
            : pkgs(pkgs), wildcard_pkgs(wildcard_pkgs), explicit_symbols(explicit_symbols),
              items(items), seen(seen) {}
        void handle(const ModuleDeclarationSyntax& node) {
            const std::string pkg_name(node.header->name.valueText());
            if (node.kind != SyntaxKind::PackageDeclaration || !pkgs.count(pkg_name))
                return;
            std::vector<lsCompletionItem> tmp;
            std::unordered_set<std::string> tmp_seen;
            for (const auto* member : node.members) {
                if (member)
                    current_ast_emit_package_member(*member, tmp, tmp_seen);
            }
            for (auto& item : tmp) {
                if (wildcard_pkgs.count(pkg_name) || explicit_symbols.count(item.label))
                    push_unique_item(items, seen, item.label,
                                     item.kind ? *item.kind : lsCompletionItemKind::Variable);
            }
        }
    } pv(imported_pkgs, wildcard_pkgs, explicit_symbols, items, seen);
    state.tree->root().visit(pv);
}

// ── Providers ─────────────────────────────────────────────────────────────────

// KeywordProvider: comprehensive context-aware SystemVerilog keyword list.
class KeywordProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::Identifier ||
               ctx.kind == CompletionContextKind::Unknown;
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& ctx,
                                           const SyntaxIndex& /*index*/,
                                           const CancellationToken& /*tok*/) const override {
        // Snippets must be context-aware just like keywords.  Editors usually
        // render snippet labels in the same completion menu as keywords, so a
        // context-insensitive snippet list makes class scope look as if it
        // supports illegal module items:
        //
        //     class pkt;
        //         |   // should suggest function/task/constraint-ish items,
        //             // not always_comb / always_ff / generate.
        //     endclass
        //
        // Keep the tables separate instead of filtering by string after the
        // fact; this documents which structural templates are valid in each
        // SyntaxTree-derived keyword context.
        // clang-format off
        static const char* kGeneral[] = {
            "module","interface","package","class","program","primitive",
            "function","task","typedef","struct","union","enum","import",
            "logic","wire","reg","bit","byte","shortint","int","longint",
            "integer","real","realtime","time","shortreal","string","chandle",
            "event","void","signed","unsigned","packed","unpacked",
            nullptr
        };
        static const char* kModuleItem[] = {
            "assign","always_comb","always_ff","always_latch","always",
            "initial","final","generate","endgenerate","endmodule",
            "function","task","typedef","class","covergroup","property",
            "sequence","clocking","parameter","localparam","genvar",
            "logic","wire","import","export",
            nullptr
        };
        static const char* kProcedural[] = {
            "if","else","case","casez","casex","endcase","unique","unique0",
            "priority","for","foreach","while","do","repeat","forever",
            "return","break","continue","disable","begin","end","fork",
            "join","join_any","join_none","assert","assume","cover",
            "wait","@(posedge","@(negedge",
            "$display","$write","$finish","$stop","$fatal","$error",
            "$warning","$info","$cast","$bits","$size","$signed","$unsigned",
            nullptr
        };
        static const char* kClass[] = {
            "function","task","constraint","covergroup","rand","randc",
            "static","virtual","local","protected","extern","pure",
            "typedef","class","extends","implements","new","this","super",
            "endclass",
            nullptr
        };
        static const char* kCovergroup[] = {
            "coverpoint","cross","bins","illegal_bins","ignore_bins",
            "option","type_option","with","iff","endgroup",
            nullptr
        };
        // clang-format on
        const char** keywords = kGeneral;
        switch (ctx.keyword_context) {
        case KeywordContextKind::ModuleItem:
            keywords = kModuleItem;
            break;
        case KeywordContextKind::Procedural:
            keywords = kProcedural;
            break;
        case KeywordContextKind::Class:
            keywords = kClass;
            break;
        case KeywordContextKind::Covergroup:
            keywords = kCovergroup;
            break;
        case KeywordContextKind::General:
            keywords = kGeneral;
            break;
        }
        std::vector<lsCompletionItem> items;
        for (int i = 0; keywords[i]; ++i)
            items.push_back(make_item(keywords[i], lsCompletionItemKind::Keyword));
        return items;
    }
};

// IdentifierProvider: modules, classes, interfaces, typedefs, ports, macros.
class IdentifierProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::Identifier ||
               ctx.kind == CompletionContextKind::Unknown;
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& ctx,
                                           const SyntaxIndex& index,
                                           const CancellationToken& tok) const override {
        std::vector<lsCompletionItem> items;

        for (const auto& v : index.values) {
            if (tok.cancelled) throw CompletionCancelled{};
            if (!value_visible_in_context(index, ctx, v))
                continue;

            auto item = make_item(v.name,
                                  (v.kind == "function") ? lsCompletionItemKind::Function
                                  : (v.kind == "task")   ? lsCompletionItemKind::Method
                                                        : lsCompletionItemKind::Variable);
            std::string detail = v.kind;
            if (!v.type.empty())
                detail += (detail.empty() ? "" : " ") + v.type;
            if (!detail.empty())
                item.detail = optional<std::string>(std::move(detail));
            items.push_back(std::move(item));
        }

        for (const auto& m : index.modules) {
            if (tok.cancelled) throw CompletionCancelled{};
            if (!module_name_visible_in_identifier_context(index, ctx, m))
                continue;
            const bool is_iface = index.interface_names.count(m.name) > 0;
            const bool is_pkg   = index.package_names.count(m.name)   > 0;
            const lsCompletionItemKind k = is_pkg   ? lsCompletionItemKind::Module
                                           : is_iface ? lsCompletionItemKind::Interface
                                                      : lsCompletionItemKind::Module;
            auto it = make_item(m.name, k);
            it.detail = optional<std::string>(is_iface ? std::string("interface")
                                              : is_pkg  ? std::string("package")
                                                        : std::string("module"));
            items.push_back(std::move(it));

            if (m.name != ctx.current_scope_name)
                continue;
            for (const auto& p : m.ports) {
                auto pi = make_item(p.name, lsCompletionItemKind::Variable);
                if (!p.direction.empty() || !p.type.empty())
                    pi.detail = optional<std::string>(p.direction + " " + p.type);
                items.push_back(std::move(pi));
            }
        }

        for (const auto& c : index.classes) {
            if (tok.cancelled) throw CompletionCancelled{};
            if (!package_symbol_visible_in_identifier_context(index, ctx, c.parent_scope, c.name))
                continue;
            items.push_back(make_item(c.name, lsCompletionItemKind::Class));
        }

        for (const auto& t : index.typedefs) {
            if (tok.cancelled) throw CompletionCancelled{};
            if (!package_symbol_visible_in_identifier_context(index, ctx, t.parent_scope, t.name))
                continue;
            if (t.is_enum) {
                auto it = make_item(t.name, lsCompletionItemKind::Enum);
                it.detail = optional<std::string>("enum");
                items.push_back(std::move(it));
                for (const auto& em : t.enum_members) {
                    if (package_symbol_visible_in_identifier_context(index, ctx, t.parent_scope,
                                                                     em.name))
                        items.push_back(make_item(em.name, lsCompletionItemKind::EnumMember));
                }
            } else {
                auto it = make_item(t.name, lsCompletionItemKind::TypeParameter);
                if (!t.resolved.empty()) it.detail = optional<std::string>(t.resolved);
                items.push_back(std::move(it));
            }
        }

        std::unordered_set<std::string> seen_macros;
        for (const auto& mac : index.macros) {
            if (tok.cancelled) throw CompletionCancelled{};
            if (!ctx.visible_macros.count(mac.name))
                continue;
            if (!seen_macros.insert(mac.name).second)
                continue;
            items.push_back(make_item("`" + mac.name,
                                       mac.is_function_like ? lsCompletionItemKind::Function
                                                            : lsCompletionItemKind::Constant));
        }

        return items;
    }
};

static lsCompletionItem macro_item(const MacroEntry& mac) {
    auto item = make_item(mac.name, mac.is_function_like ? lsCompletionItemKind::Function
                                                         : lsCompletionItemKind::Constant);
    if (mac.is_function_like && !mac.params.empty()) {
        std::string snip = mac.name + "(";
        for (size_t i = 0; i < mac.params.size(); ++i) {
            if (i) snip += ", ";
            snip += "${" + std::to_string(i + 1) + ":" + mac.params[i] + "}";
        }
        snip += ")";
        item.insertText = optional<std::string>(std::move(snip));
        item.insertTextFormat = optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
    }
    return item;
}

// MacroProvider: `define macro names (Macro trigger context).
class MacroProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::Macro;
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& ctx,
                                           const SyntaxIndex& index,
                                           const CancellationToken& /*tok*/) const override {
        std::vector<lsCompletionItem> items;
        std::unordered_set<std::string> seen_macros;
        for (const auto& mac : index.macros) {
            if (!ctx.visible_macros.count(mac.name))
                continue;
            if (!seen_macros.insert(mac.name).second)
                continue;
            items.push_back(macro_item(mac));
        }
        return items;
    }
};

class NewExpressionProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::NewExpression;
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& /*ctx*/,
                                           const SyntaxIndex& index,
                                           const CancellationToken& tok) const override {
        std::vector<lsCompletionItem> items;
        for (const auto& c : index.classes) {
            if (tok.cancelled) throw CompletionCancelled{};
            auto item = make_item(c.name, lsCompletionItemKind::Class);
            item.detail = optional<std::string>("class constructor");
            item.insertText = optional<std::string>(c.name + "::new($0)");
            item.insertTextFormat = optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
            items.push_back(std::move(item));
        }
        return items;
    }
};

// BaseClassProvider: class names for an `extends`/`implements` clause.
//
// Unlike NewExpressionProvider this emits the bare name: the text being
// completed is a type reference, not a constructor call, so a `::new()`
// snippet would be wrong here.
class BaseClassProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::BaseClass;
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& /*ctx*/,
                                           const SyntaxIndex& index,
                                           const CancellationToken& tok) const override {
        std::vector<lsCompletionItem> items;
        for (const auto& c : index.classes) {
            if (tok.cancelled) throw CompletionCancelled{};
            auto item = make_item(c.name, lsCompletionItemKind::Class);
            item.detail = optional<std::string>(c.parent_scope.empty()
                                                    ? std::string("class")
                                                    : "class in " + c.parent_scope);
            items.push_back(std::move(item));
        }
        return items;
    }
};

class EventControlProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::EventControl;
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& ctx,
                                           const SyntaxIndex& index,
                                           const CancellationToken& tok) const override {
        std::vector<lsCompletionItem> items;
        for (const auto& v : index.values) {
            if (tok.cancelled) throw CompletionCancelled{};
            if (!ctx.current_scope_name.empty() && !v.parent_scope.empty() &&
                v.parent_scope != ctx.current_scope_name &&
                !index.package_names.count(v.parent_scope))
                continue;
            auto item = make_item(v.name, lsCompletionItemKind::Variable);
            std::string detail = v.kind;
            if (!v.type.empty())
                detail += (detail.empty() ? "" : " ") + v.type;
            if (!detail.empty())
                item.detail = optional<std::string>(std::move(detail));
            items.push_back(std::move(item));
        }
        return items;
    }
};

// SnippetProvider: structural snippets for common SV constructs.
class SnippetProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::Identifier ||
               ctx.kind == CompletionContextKind::Unknown;
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& ctx,
                                           const SyntaxIndex& /*index*/,
                                           const CancellationToken& /*tok*/) const override {
        struct S {
            const char* label;
            const char* body;
        };
        // clang-format off
        static const S kGeneralSnips[] = {
            {"module",       "module ${1:name} (\n    $0\n);\n\nendmodule"},
            {"interface",    "interface ${1:name} (\n    $0\n);\n\nendinterface"},
            {"package",      "package ${1:name};\n    $0\nendpackage"},
            {"class",        "class ${1:name};\n    $0\nendclass"},
            {"function",     "function ${1:void} ${2:name}($3);\n    $0\nendfunction"},
            {"task",         "task ${1:name}($2);\n    $0\nendtask"},
            {nullptr, nullptr}
        };
        static const S kModuleItemSnips[] = {
            {"class",        "class ${1:name};\n    $0\nendclass"},
            {"always_ff",    "always_ff @(posedge ${1:clk} or negedge ${2:rst_n}) begin\n    $0\nend"},
            {"always_comb",  "always_comb begin\n    $0\nend"},
            {"always_latch", "always_latch begin\n    $0\nend"},
            {"function",     "function ${1:void} ${2:name}($3);\n    $0\nendfunction"},
            {"task",         "task ${1:name}($2);\n    $0\nendtask"},
            {"covergroup",   "covergroup ${1:name};\n    $0\nendgroup"},
            {"generate",     "generate\n    $0\nendgenerate"},
            {nullptr, nullptr}
        };
        static const S kProceduralSnips[] = {
            {"case",         "case (${1:expr})\n    default: $0\nendcase"},
            {"for",          "for (int ${1:i} = 0; ${1:i} < ${2:N}; ++${1:i}) begin\n    $0\nend"},
            {"foreach",      "foreach (${1:arr}[${2:i}]) begin\n    $0\nend"},
            {nullptr, nullptr}
        };
        static const S kClassSnips[] = {
            {"class",        "class ${1:name};\n    $0\nendclass"},
            {"function",     "function ${1:void} ${2:name}($3);\n    $0\nendfunction"},
            {"task",         "task ${1:name}($2);\n    $0\nendtask"},
            {"covergroup",   "covergroup ${1:name};\n    $0\nendgroup"},
            {nullptr, nullptr}
        };
        static const S kCovergroupSnips[] = {
            {nullptr, nullptr}
        };
        // clang-format on

        const S* snippets = kGeneralSnips;
        switch (ctx.keyword_context) {
        case KeywordContextKind::ModuleItem:
            snippets = kModuleItemSnips;
            break;
        case KeywordContextKind::Procedural:
            snippets = kProceduralSnips;
            break;
        case KeywordContextKind::Class:
            snippets = kClassSnips;
            break;
        case KeywordContextKind::Covergroup:
            snippets = kCovergroupSnips;
            break;
        case KeywordContextKind::General:
            snippets = kGeneralSnips;
            break;
        }

        std::vector<lsCompletionItem> items;
        for (int i = 0; snippets[i].label; ++i) {
            lsCompletionItem item;
            item.label = snippets[i].label;
            item.kind = optional<lsCompletionItemKind>(lsCompletionItemKind::Snippet);
            item.detail = optional<std::string>("snippet");
            item.insertText = optional<std::string>(snippets[i].body);
            item.insertTextFormat =
                optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
            items.push_back(std::move(item));
        }
        return items;
    }
};

// ── `include "…" files (#214) ──────────────────────────────────────────────────
//
// clang's CodeCompleteIncludedFile: the including file's own directory, then
// its project's +incdir+ directories, each listed one level deep, then headers
// the filelist names.  Typing "sub/" lists that subdirectory of each of them.

namespace {

struct IncludeDirListing {
    std::vector<std::string> files;
    std::vector<std::string> dirs;
    bool over_cap = false; // skipped whole: see kIncludeDirEntryCap
};

/// A directory with more entries than this is skipped whole, not truncated:
/// clang's cap, and a partial listing would look complete.
constexpr size_t kIncludeDirEntryCap = 2500;

// Listings by directory.  Filled by the first `include completion that asks for
// a directory and dropped only by a watcher create/delete in it or a config
// reload -- never by a file change, so typing never costs a directory scan.
//
// shortcut: the watcher globs are by extension, so a new subdirectory (or a file
// no project's extensions match) is not reported and its parent's listing misses
// it until a config reload; upgrade by also watching directories if that bites.
//
// Windows: the key is the spelling, so a typed "Sub/" for an on-disk "sub" lists
// fine (the filesystem ignores case) but is keyed apart from the watcher's
// canonical "sub" and misses its invalidation until a config reload.
struct IncludeDirCache {
    /// Above this many directories (missing ones included) the map is dropped
    /// rather than grown, as NormalizedPathCache::kMaxEntries.
    static constexpr size_t kMaxEntries = 1u << 14;

    using Key = std::filesystem::path::string_type;
    /// Lets note_include_dir_file() look a parent up by string_view, unallocated.
    struct KeyHash {
        using is_transparent = void;
        size_t operator()(std::basic_string_view<Key::value_type> s) const {
            return std::hash<std::basic_string_view<Key::value_type>>{}(s);
        }
    };

    std::mutex mutex;
    // Keyed by the native spelling: no UTF-16 -> UTF-8 conversion per lookup.
    std::unordered_map<Key, std::shared_ptr<const IncludeDirListing>, KeyHash, std::equal_to<>>
        by_dir;
    // Bumped by every invalidation, so a listing that raced one is not stored.
    uint64_t generation = 0;
    size_t listings = 0;
};

IncludeDirCache& include_dir_cache() {
    static IncludeDirCache cache;
    return cache;
}

/// @p base (normalized, as the parse inputs and the watcher handler hold it)
/// joined with the typed @p dir_part ("sub/" or empty) by string, not by
/// std::filesystem::path: a warm request does this per +incdir+, and with
/// path's operator/, lexically_normal() and string() 256 of them took ~6 ms on
/// Windows against ~1 ms this way.
std::filesystem::path::string_type include_dir_key(const std::filesystem::path& base,
                                                   std::string_view dir_part) {
    auto key = base.native();
    bool dots = false;
    // Segment by segment, so "sub/", "sub" and "sub//" are one directory.
    for (size_t start = 0; start < dir_part.size();) {
        size_t end = dir_part.find_first_of("/\\", start);
        if (end == std::string_view::npos)
            end = dir_part.size();
        if (end > start) {
            const auto segment = dir_part.substr(start, end - start);
            dots = dots || segment == "." || segment == "..";
            key.push_back(std::filesystem::path::preferred_separator);
            key += std::filesystem::path(segment).native();
        }
        start = end + 1;
    }
    // "../common/" must key as the watcher's normalized parent does; only then
    // is the path API worth paying for.
    if (dots) {
        key = std::filesystem::path(key).lexically_normal().native();
        if (key.size() > 1 && (key.back() == '/' || key.back() == '\\'))
            key.pop_back();
    }
    return key;
}

/// One directory_iterator pass over @p key: no recursion, and nothing but what
/// each entry itself reports.  A missing directory lists empty.
std::shared_ptr<const IncludeDirListing>
list_include_dir(const std::filesystem::path::string_type& key) {
    auto listing = std::make_shared<IncludeDirListing>();
    std::error_code ec;
    size_t entries = 0;
    for (std::filesystem::directory_iterator
             it(key, std::filesystem::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        if (++entries > kIncludeDirEntryCap) {
            std::cerr << "[lazyverilog] `include completion skips "
                      << std::filesystem::path(key).string() << ": over "
                      << kIncludeDirEntryCap << " entries\n";
            auto skipped = std::make_shared<IncludeDirListing>();
            skipped->over_cap = true;
            return skipped;
        }
        std::string name = it->path().filename().string();
        if (name.empty() || name.front() == '.') // .git, .cache
            continue;
        std::error_code type_ec;
        (it->is_directory(type_ec) ? listing->dirs : listing->files).push_back(std::move(name));
    }
    std::sort(listing->files.begin(), listing->files.end());
    std::sort(listing->dirs.begin(), listing->dirs.end());
    return listing;
}

/// The listing of each of @p keys, in order.  One lock for all hits, since a
/// warm request asks for every +incdir+; misses are listed outside it.
std::vector<std::shared_ptr<const IncludeDirListing>>
include_dir_listings(const std::vector<std::filesystem::path::string_type>& keys,
                     const CancellationToken& tok) {
    auto& cache = include_dir_cache();
    std::vector<std::shared_ptr<const IncludeDirListing>> listings(keys.size());
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        for (size_t i = 0; i < keys.size(); ++i)
            if (const auto it = cache.by_dir.find(keys[i]); it != cache.by_dir.end())
                listings[i] = it->second;
        generation = cache.generation;
    }
    for (size_t i = 0; i < keys.size(); ++i) {
        if (listings[i])
            continue;
        if (tok.cancelled)
            throw CompletionCancelled{};
        listings[i] = list_include_dir(keys[i]);
        std::lock_guard<std::mutex> lock(cache.mutex);
        ++cache.listings;
        // Not stored when an invalidation ran meanwhile: it may be about this one.
        if (cache.generation != generation)
            continue;
        if (cache.by_dir.size() >= IncludeDirCache::kMaxEntries)
            cache.by_dir.clear();
        listings[i] = cache.by_dir.try_emplace(keys[i], listings[i]).first->second;
    }
    return listings;
}

/// `include "…" items for the cursor.  Reads no index, AST or snapshot: only
/// the cached listings, the file's parse inputs and the filelist.
std::vector<lsCompletionItem> include_file_items(const DocumentState& state,
                                                 const CompletionContext& ctx,
                                                 const Analyzer& analyzer,
                                                 const DesignConfig& design,
                                                 const CancellationToken& tok) {
    const std::string_view typed = ctx.prefix;
#ifdef _WIN32
    const size_t slash = typed.find_last_of("/\\");
#else
    const size_t slash = typed.rfind('/');
#endif
    const std::string dir_part(slash == std::string_view::npos ? std::string_view{}
                                                               : typed.substr(0, slash + 1));
    const std::string_view name_part =
        slash == std::string_view::npos ? typed : typed.substr(slash + 1);

    // Replaces everything typed inside the quotes, so "sub/x" becomes
    // "sub/x.svh" rather than "sub/sub/x.svh".  A file also replaces what
    // follows the cursor through the closing quote -- an editor's auto-closed
    // one, or the rest of a path being changed -- so it does not end up doubled;
    // a folder keeps that quote, since completion goes on inside it.
    lsRange range;
    range.start = lsPosition(ctx.line, ctx.col - lsp_column_width(typed));
    range.end = lsPosition(ctx.line, ctx.col);
    lsRange folder_range = range;
    if (ctx.include_closing_quote) {
        folder_range.end.character += *ctx.include_closing_quote;
        range.end.character = folder_range.end.character + 1;
    }

    std::vector<lsCompletionItem> items;
    std::unordered_set<std::string> seen; // the inserted text: the first source wins
    // Sort bands: headers, then directories, then sources (UVM includes .sv).
    const auto add = [&](std::string_view name, bool folder, char band) {
        if (prefix_score(name, name_part) == 0)
            return;
        std::string text = dir_part;
        text += name;
        lsTextEdit edit;
        edit.range = folder ? folder_range : range;
        edit.newText = text + (folder ? "/" : "\"");
        if (!seen.insert(edit.newText).second)
            return;
        lsCompletionItem item;
        item.label = folder ? std::string(name) + "/" : std::string(name);
        item.kind = optional<lsCompletionItemKind>(folder ? lsCompletionItemKind::Folder
                                                          : lsCompletionItemKind::File);
        item.sortText = optional<std::string>(band + item.label);
        item.filterText = optional<std::string>(std::move(text));
        item.textEdit = optional<lsTextEdit>(std::move(edit));
        if (folder) {
            // Accepting "sub/" opens the menu again for what is inside it; "/" is
            // not a trigger character because it also starts every comment.
            lsCommandWithAny next;
            next.title = "Suggest";
            next.command = "editor.action.triggerSuggest";
            item.command = optional<lsCommandWithAny>(std::move(next));
        }
        items.push_back(std::move(item));
    };

    const auto inputs = analyzer.parse_inputs();
    std::vector<std::filesystem::path> bases;
    if (!state.normalized_path.empty())
        bases.push_back(std::filesystem::path(state.normalized_path).parent_path());
    if (inputs) {
        const auto& dirs = inputs->for_path(state.normalized_path).include_dir_paths;
        bases.insert(bases.end(), dirs.begin(), dirs.end());
    }
    std::vector<std::filesystem::path::string_type> keys;
    keys.reserve(bases.size());
    for (const auto& base : bases)
        keys.push_back(include_dir_key(base, dir_part));
    for (const auto& listing : include_dir_listings(keys, tok)) {
        if (tok.cancelled)
            throw CompletionCancelled{};
        for (const auto& name : listing->files) {
            const auto kind = classify_hdl_path(std::string_view(name), design);
            if (kind == HdlFileKind::Header || kind == HdlFileKind::Source)
                add(name, false, kind == HdlFileKind::Header ? '0' : '2');
        }
        for (const auto& name : listing->dirs)
            add(name, true, '1');
    }

    // Headers the filelist names, by file name as before: only the file's own
    // project's, and those under no project, the rule references use.  Asked
    // per directory, never by path prefix: a nested project's headers sit under
    // the outer root and are not its own.  The resolver answers by directory,
    // so headers sharing one ask it once.
    if (dir_part.empty()) {
        const auto root =
            inputs ? inputs->project_root_for(state.normalized_path) : std::filesystem::path{};
        const auto files = analyzer.extra_files();
        std::unordered_map<std::string_view, bool> admitted; // views into files
        for (const auto& path : files) {
            if (classify_hdl_path(std::string_view(path), design) != HdlFileKind::Header)
                continue;
            if (!root.empty()) {
                const std::string_view view(path);
                const auto [it, fresh] =
                    admitted.try_emplace(view.substr(0, view.find_last_of("/\\")), true);
                if (fresh) {
                    const auto owner = inputs->project_root_for(path);
                    it->second = owner.empty() || owner == root;
                }
                if (!it->second)
                    continue;
            }
            add(std::filesystem::path(path).filename().string(), false, '0');
        }
    }

    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        return *a.sortText < *b.sortText;
    });
    return items;
}

} // namespace

void invalidate_include_dir_listing(const std::filesystem::path& dir) {
    auto& cache = include_dir_cache();
    const auto key = include_dir_key(dir, {});
    std::lock_guard<std::mutex> lock(cache.mutex);
    ++cache.generation;
    cache.by_dir.erase(key);
}

void note_include_dir_file(const std::string& uri) {
    auto& cache = include_dir_cache();
    {
        // The usual answer, and it costs one uncontended lock: no listing yet.
        std::lock_guard<std::mutex> lock(cache.mutex);
        if (cache.by_dir.empty())
            return;
    }
    // As the watcher handler spells the parent (memoized).
    const auto file = normalize_filesystem_path(path_from_file_uri(uri));
    const auto& native = file.native();
#ifdef _WIN32
    const size_t sep = native.find_last_of(L"/\\");
#else
    const size_t sep = native.rfind('/');
#endif
    if (sep == std::filesystem::path::string_type::npos || sep + 1 >= native.size() ||
        native[sep + 1] == '.') // dot files are never listed
        return;
    // Looked up by view: nothing is allocated for a directory never listed.
    const std::basic_string_view<std::filesystem::path::value_type> dir(native.data(), sep);
    std::lock_guard<std::mutex> lock(cache.mutex);
    const auto it = cache.by_dir.find(dir);
    if (it == cache.by_dir.end() || it->second->over_cap)
        return;
    const auto& files = it->second->files;
    if (std::binary_search(files.begin(), files.end(), file.filename().string()))
        return;
    ++cache.generation;
    cache.by_dir.erase(it);
}

void invalidate_include_dir_listings() {
    auto& cache = include_dir_cache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    ++cache.generation;
    cache.by_dir.clear();
}

size_t include_dir_listing_count() {
    auto& cache = include_dir_cache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    return cache.listings;
}

std::shared_ptr<const DocumentState>
completion_document_state(const Analyzer& analyzer, const lsTextDocumentPositionParams& params,
                          std::chrono::milliseconds budget) {
    const auto& uri = params.textDocument.uri.raw_uri_;
    auto latest = analyzer.get_state(uri);
    if (!latest || latest->tree)
        return latest;
    // Plain identifier typing answers from the placeholder, as it always did:
    // only a `.`, `::` or `` ` `` context reads the tree, and nvim-cmp asks on
    // every identifier keystroke while the request thread serves one at a time.
    size_t pos = position_to_offset(latest->text, params.position.line, params.position.character);
    while (pos > 0 && is_identifier_char(latest->text[pos - 1]))
        --pos;
    const char before = pos > 0 ? latest->text[pos - 1] : '\0';
    if (before != '.' && before != ':' && before != '`')
        return latest;
    // `include "defs. -- a path, answered without the tree.
    if (before == '.' && include_path_start(latest->text, pos))
        return latest;
    // Waiting only pays when the parse can land inside the budget, counted
    // from the oldest edit still unparsed: a file whose last parse took longer,
    // or a worker already that far behind, would only add the budget to the
    // keystroke.
    const auto behind = std::chrono::steady_clock::now() - latest->enqueued_at;
    if (latest->enqueued_at != std::chrono::steady_clock::time_point{} && behind >= budget)
        return latest;
    if (latest->previous_parsed && latest->previous_parsed->parse_time > budget)
        return latest;
    const auto remaining = latest->enqueued_at != std::chrono::steady_clock::time_point{}
                               ? std::chrono::duration_cast<std::chrono::milliseconds>(budget - behind)
                               : budget;
    auto parsed = analyzer.get_parsed_state(uri, remaining);
    latest = analyzer.get_state(uri);
    return parsed && latest && parsed->text == latest->text ? parsed : latest;
}

// ── Class scope and project layers ────────────────────────────────────────────

/// A bare identifier in a uvm_component method inherits hundreds of names, and
/// a project can define thousands of macros: those contexts send the best this
/// many with `isIncomplete`, and the client asks again as the prefix grows.
static constexpr size_t kMaxCompletionItems = 200;

/// Every macro the asking file's project defines, in any of its files.  A file
/// in no project gets none: it keeps only what its own includes reach, which
/// the AST pass already offers.
///
/// At most @p limit are offered, best prefix match first; returns whether any
/// were left out.
static bool append_project_macro_items(const DocumentState& state, const CompletionContext& ctx,
                                       const Analyzer& analyzer, size_t limit,
                                       std::vector<lsCompletionItem>& items) {
    const auto inputs = analyzer.parse_inputs();
    if (!inputs || state.normalized_path.empty())
        return false;
    const std::string root = inputs->project_root_for(state.normalized_path).string();
    const auto snapshot = analyzer.project_index_snapshot();
    if (root.empty() || !snapshot)
        return false;
    // An edit to a listed file republishes the snapshot, and with it the macro
    // list, per keystroke.  Which project a directory is in does not change
    // with it -- only with the project inputs, replaced on any config change,
    // or the resolver's generation -- so remember it across snapshots: the
    // resolver re-stats every ancestor of a directory with no config every few
    // seconds, and on a network filesystem those are round trips.
    //
    // shortcut: a config written where no request or parse looks, with no
    // watcher event, is seen only once something re-stats that directory (the
    // resolver's own backstop is per lookup, and the memo makes none); upgrade
    // to an expiring memo if clients without file watching matter.
    static std::mutex memo_mutex;
    static std::shared_ptr<const ProjectParseInputs> memo_inputs;
    static uint64_t memo_generation = 0;
    static std::unordered_map<std::string, std::string> memo_roots; // directory -> root
    // root -> its last macros, which the next snapshot reuses if its shards
    // hold the same ones.  Dropped with memo_roots, so a vanished root's shards
    // are not kept.
    static std::unordered_map<std::string, std::shared_ptr<const ProjectMacros>> memo_macros;
    const uint64_t generation = inputs->root_generation();
    const auto refresh_memo_locked = [&] {
        if (memo_inputs != inputs || memo_generation != generation) {
            memo_inputs = inputs;
            memo_generation = generation;
            memo_roots.clear();
            memo_macros.clear();
        }
    };
    std::shared_ptr<const ProjectMacros> previous;
    {
        std::lock_guard<std::mutex> lock(memo_mutex);
        refresh_memo_locked();
        if (const auto it = memo_macros.find(root); it != memo_macros.end())
            previous = it->second;
    }
    const auto macros = snapshot->project_macros(root, generation, [&](const std::string& path) {
        const std::string dir = std::filesystem::path(path).parent_path().string();
        {
            std::lock_guard<std::mutex> lock(memo_mutex);
            refresh_memo_locked();
            if (const auto it = memo_roots.find(dir); it != memo_roots.end())
                return it->second;
        }
        std::string found = inputs->project_root_for(path).string();
        std::lock_guard<std::mutex> lock(memo_mutex);
        if (memo_inputs == inputs && memo_generation == generation)
            memo_roots.emplace(dir, found);
        return found;
    }, previous);
    if (macros != previous) {
        std::lock_guard<std::mutex> lock(memo_mutex);
        if (memo_inputs == inputs && memo_generation == generation)
            memo_macros[root] = macros;
    }
    std::vector<std::pair<int, const MacroEntry*>> matches;
    // Every prefix match outscores every fuzzy one (prefix_score()), so when
    // more than @p limit names start with the prefix the answer is the best of
    // those: a binary search, not a scan.  Otherwise fuzzy matches may fill the
    // rest, and only a scan finds them.
    const auto prefixed = macros->prefix_range(ctx.prefix);
    if (prefixed.size() > limit && ctx.prefix.empty()) {
        // All score alike; the tie-break is the name.
        for (size_t i = 0; i < limit; ++i)
            items.push_back(macro_item(*macros->in_order[macros->order->by_name[i]]));
        return true;
    }
    if (prefixed.size() > limit) {
        for (const uint32_t i : prefixed) {
            const auto* mac = macros->in_order[i];
            matches.emplace_back(prefix_score(mac->name, ctx.prefix), mac);
        }
    } else {
        for (const auto* mac : macros->in_order)
            if (const int score = prefix_score(mac->name, ctx.prefix); score > 0)
                matches.emplace_back(score, mac);
    }
    const bool truncated = matches.size() > limit;
    if (truncated) {
        std::partial_sort(matches.begin(), matches.begin() + limit, matches.end(),
                          [](const auto& a, const auto& b) {
                              return a.first != b.first ? a.first > b.first
                                                        : a.second->name < b.second->name;
                          });
        matches.resize(limit);
    }
    for (const auto& match : matches)
        items.push_back(macro_item(*match.second));
    return truncated;
}

// ── CompletionEngine ──────────────────────────────────────────────────────────

CompletionEngine::CompletionEngine() {
    // Semantic providers first (they have narrower accepts() and higher
    // relevance); structural providers last.
    providers_.push_back(std::make_unique<MacroProvider>());
    providers_.push_back(std::make_unique<NewExpressionProvider>());
    providers_.push_back(std::make_unique<BaseClassProvider>());
    providers_.push_back(std::make_unique<EventControlProvider>());
    providers_.push_back(std::make_unique<IdentifierProvider>());
    providers_.push_back(std::make_unique<SnippetProvider>());
    providers_.push_back(std::make_unique<KeywordProvider>());
}

static bool completion_context_needs_project_index(CompletionContextKind kind) {
    switch (kind) {
    case CompletionContextKind::MemberAccess:
        // A variable in the current file can have a class/interface/typedef
        // type declared in a filelist library file.
        return true;
    case CompletionContextKind::PackageScope:
        // Explicit `pkg::` / `class::` asks for symbols from that scope, which
        // commonly lives in a package library listed in .f.
        return true;
    case CompletionContextKind::NewExpression:
        // Class construction is an explicit class-oriented context.  Project
        // classes are useful here, but this context is much less frequent than
        // generic identifier completion.
        return true;
    case CompletionContextKind::BaseClass:
        // `extends`/`implements` names a class, and a base class living in a
        // different file is the normal case, not the exception: a child in a
        // live buffer extending a base in a closed project file is exactly the
        // shape UVM and any layered testbench has.  Like NewExpression this is
        // an explicit, rare, class-only position, so consulting the project
        // index here does not put a project-wide scan on ordinary typing.
        return true;
    case CompletionContextKind::Identifier:
    case CompletionContextKind::Macro:
    case CompletionContextKind::IncludeFile:
    case CompletionContextKind::EventControl:
    case CompletionContextKind::Unknown:
        return false;
    }
    return false;
}

/// What an assignment assigns to: a name, 0-based, and how many `[i]` stand behind it.
struct Assigned {
    std::pair<int, int> name;
    int selects{0};
};

/// Of the assignment whose value, or a branch of `c ? a : b` that is its value, starts
/// behind the token that ends at @p behind.
static std::optional<Assigned> assigned_before(const DocumentState& state, size_t behind) {
    using namespace slang::syntax;
    if (!state.tree || behind == 0 || std::string_view("=?:").find(state.text[behind - 1]) ==
                                          std::string_view::npos)
        return std::nullopt;
    struct Visitor : SyntaxVisitor<Visitor> {
        const slang::SourceManager& sm;
        slang::BufferID buffer;
        size_t behind;
        const ExpressionSyntax* target{nullptr};
        Visitor(const slang::SourceManager& sm, slang::BufferID buffer, size_t behind)
            : sm(sm), buffer(buffer), behind(behind) {}

        bool ends_there(const slang::parsing::Token& token) const {
            return token && !token.isMissing() &&
                   completion_original_offset(sm, buffer, token.location()) ==
                       behind - token.rawText().size();
        }
        bool branch_starts_there(const ExpressionSyntax& value) const {
            const auto* choice = value.as_if<ConditionalExpressionSyntax>();
            return choice && (ends_there(choice->question) || ends_there(choice->colon) ||
                              branch_starts_there(*choice->left) ||
                              branch_starts_there(*choice->right));
        }
        void handle(const BinaryExpressionSyntax& node) {
            if (is_assignment_expression_kind(node.kind) &&
                (ends_there(node.operatorToken) || branch_starts_there(*node.right)))
                target = node.left;
            visitDefault(node);
        }
    } visitor(state.tree->sourceManager(), completion_document_buffer(*state.tree), behind);
    state.tree->root().visit(visitor);

    Assigned assigned;
    const auto selected = [&](const ElementSelectSyntax& select) {
        ++assigned.selects;
        return select.selector && select.selector->kind == SyntaxKind::BitSelect;
    };
    slang::parsing::Token name;
    for (const SyntaxNode* at = visitor.target; at && !name;) {
        if (const auto* select = at->as_if<ElementSelectExpressionSyntax>()) {
            if (!selected(*select->select))
                return std::nullopt;
            at = select->left;
        } else if (const auto* scoped = at->as_if<ScopedNameSyntax>()) {
            at = scoped->right;
        } else if (const auto* indexed = at->as_if<IdentifierSelectNameSyntax>()) {
            for (const auto* select : indexed->selectors)
                if (!selected(*select))
                    return std::nullopt;
            name = indexed->identifier;
        } else if (const auto* member = at->as_if<MemberAccessExpressionSyntax>()) {
            name = member->name;
        } else if (const auto* plain = at->as_if<IdentifierNameSyntax>()) {
            name = plain->identifier;
        } else {
            return std::nullopt;
        }
    }
    if (!name || name.isMissing())
        return std::nullopt;
    const auto offset = completion_original_offset(visitor.sm, visitor.buffer, name.location());
    if (!offset)
        return std::nullopt;
    assigned.name = place_in(state.text, *offset);
    return assigned;
}

/// What stands behind the `.` or `::` the word at @p pos follows, when a value or a
/// scope does.
static std::optional<Analyzer::Members> members_before(const std::shared_ptr<const DocumentState>& state,
                                                       const Analyzer& analyzer, size_t offset) {
    const std::string& text = state->text;
    size_t behind = offset;
    backward_read_word(text, behind);
    backward_skip_ws(text, behind);
    if (behind == 0 || (text[behind - 1] != '.' &&
                        (behind < 2 || text.compare(behind - 2, 2, "::") != 0)))
        return std::nullopt;
    return analyzer.members_after(state, place_in(text, behind));
}

static lsCompletionItem member_item(const Analyzer::Members::Member& member, bool scope) {
    using enum names::DeclKind;
    auto kind = lsCompletionItemKind::Field;
    switch (member.kind) {
    case Class:
        kind = lsCompletionItemKind::Class;
        break;
    case Typedef:
    case ForwardTypedef:
    case TypeParameter:
        kind = lsCompletionItemKind::TypeParameter;
        break;
    case Subroutine:
    case Prototype:
        kind = scope ? lsCompletionItemKind::Function : lsCompletionItemKind::Method;
        break;
    case EnumMember:
        kind = lsCompletionItemKind::EnumMember;
        break;
    case Interface:
    case Modport:
        kind = lsCompletionItemKind::Interface;
        break;
    case Module:
    case Instance:
        kind = lsCompletionItemKind::Module;
        break;
    case Variable:
    case Parameter:
        if (scope)
            kind = lsCompletionItemKind::Variable;
        break;
    default:
        break;
    }
    auto item = make_item(member.name, kind);
    if (!member.detail.empty())
        item.detail = optional<std::string>(member.detail);
    else if (member.kind == Modport)
        item.detail = optional<std::string>("modport");
    return item;
}

/// Whether @p member can stand after the dot or `::`.
static bool can_follow(const Analyzer::Members::Member& member, const Analyzer::Members& after) {
    using enum names::DeclKind;
    if (member.name == "new")
        return after.super;
    switch (member.kind) {
    case Formal:
        return false;
    case Class:
    case Typedef:
    case ForwardTypedef:
    case TypeParameter:
    case EnumMember:
        return after.scope;
    default:
        return true;
    }
}

/// Whether @p member of the class around can be named with nothing before it.
static bool can_stand_alone(const Analyzer::Members::Member& member) {
    return member.name != "new" && member.kind != names::DeclKind::Formal &&
           member.kind != names::DeclKind::Constraint;
}

/// The methods of arrays and queues (LRM 7.9, 7.10, 7.12).
static void append_array_methods(std::vector<lsCompletionItem>& items) {
    for (const auto name : names::array_methods())
        items.push_back(make_item(std::string(name), lsCompletionItemKind::Method));
}

CompletionContext CompletionEngine::detect_context(const DocumentState& state, int line, int col,
                                                    const SyntaxIndex& index) const {
    const std::string& text = state.text;
    CompletionContext ctx;
    ctx.line = line;
    ctx.col = col;

    const size_t offset = position_to_offset(text, line, col);

    // --- `include "dir/na| ------------------------------------------------
    // First: a path holds '/' and '.', which end the identifier prefix below.
    if (const auto start = include_path_start(text, offset)) {
        ctx.kind = CompletionContextKind::IncludeFile;
        ctx.prefix = text.substr(*start, offset - *start);
        const size_t limit = std::min(text.size(), offset + kIncludePathScanBytes);
        for (size_t end = offset; end < limit && text[end] != '\n'; ++end)
            if (text[end] == '"') {
                ctx.include_closing_quote =
                    lsp_column_width(std::string_view(text).substr(offset, end - offset));
                break;
            }
        return ctx;
    }

    ctx.current_scope_name = infer_current_scope(state, index, offset, line);
    ctx.keyword_context = infer_keyword_context(state, offset);

    // Step 1: read the prefix (identifier chars already typed after trigger)
    size_t pos = offset;
    ctx.prefix = backward_read_word(text, pos);
    // pos now at start of prefix

    if (pos == 0) {
        ctx.kind = CompletionContextKind::Identifier;
        return ctx;
    }

    // Step 2: examine what stands immediately before the prefix.
    const char c1 = text[pos - 1];

    // --- .port | / .param | or value.member | -----------------------------
    //
    // members_before() has answered what follows a value.  Nothing but a member or a
    // named connection stands behind a dot, so without an answer there is none.
    if (c1 == '.') {
        ctx.kind = CompletionContextKind::MemberAccess;
        if (auto named = state.tree ? syntax_named_argument_context_at_dot(*state.tree, pos - 1)
                                    : std::nullopt) {
            ctx.kind = named->kind;
            ctx.scope_name = std::move(named->scope_name);
            ctx.connected_ports = std::move(named->connected_names);
        }
        return ctx;
    }

    // --- pkg::sym | / class#(...)::sym | : likewise -----------------------
    if (pos >= 2 && text.compare(pos - 2, 2, "::") == 0) {
        ctx.kind = CompletionContextKind::PackageScope;
        return ctx;
    }

    // --- `macro_name | ----------------------------------------------------
    if (c1 == '`') {
        ctx.kind = CompletionContextKind::Macro;
        return ctx;
    }

    // --- "string | (an `include path was taken first) -----------------------
    if (c1 == '"') {
        ctx.kind = CompletionContextKind::Identifier;
        return ctx;
    }

    // --- keywords that admit only a class name ----------------------------
    //
    //   new |                    -> construction
    //   extends | / implements | -> base class
    //
    // A qualified base (`extends pkg::base_`) has already been classified as
    // PackageScope above, which is the more precise answer, so only the
    // unqualified spelling reaches here.
    {
        size_t tmp = pos;
        backward_skip_ws(text, tmp);
        const std::string kw = backward_read_word(text, tmp);
        if (kw == "new") {
            ctx.kind = CompletionContextKind::NewExpression;
            return ctx;
        }
        if (kw == "extends" || kw == "implements") {
            ctx.kind = CompletionContextKind::BaseClass;
            return ctx;
        }
    }

    // --- event control @( ... | ) -----------------------------------------
    {
        const size_t open = find_opening_paren(text, pos);
        if (open < text.size() && paren_is_event_control(text, open)) {
            ctx.kind = CompletionContextKind::EventControl;
            return ctx;
        }
    }

    ctx.kind = CompletionContextKind::Identifier;
    return ctx;
}

void CompletionEngine::rank_and_sort(std::vector<lsCompletionItem>& items,
                                      const CompletionContext& ctx,
                                      const std::unordered_set<std::string>& local_names,
                                      const std::unordered_set<std::string>& expected_names,
                                      const std::unordered_set<std::string>& same_type_names,
                                      const std::unordered_map<std::string, int>& member_depth) const {
    // Compute scores using a parallel index array — items stay in place during
    // scoring and sorting so each item is moved only once into the output.
    std::vector<std::pair<int, size_t>> scored; // (score, original index)
    scored.reserve(items.size());

    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        const std::string_view candidate =
            item.filterText ? std::string_view(*item.filterText)
                            : std::string_view(item.label);
        const int s = prefix_score(candidate, ctx.prefix);
        if (s > 0 || ctx.prefix.empty()) {
            // Scope score: +30 if declared in the current document's index.
            const int scope     = local_names.count(item.label)      ? 30   : 0;
            const int expected  = expected_names.count(item.label)   ? 1000 : 0;
            const int same_type = same_type_names.count(item.label)  ? 500  : 0;
            int score = s + scope + expected + same_type;
            if (!member_depth.empty()) {
                // In a class method: a real prefix match first, then the class's
                // own names and locals, then each base level nearest first.
                const auto it = member_depth.find(item.label);
                const int depth_rank = it == member_depth.end() ? 0 : 9 - std::min(it->second, 8);
                // Each band outweighs everything below it (s + scope <= 130).
                score = (expected + same_type) * 10 + (s >= 50 ? 3000 : 0) + depth_rank * 150 +
                        s + scope;
            }
            scored.push_back({score, i});
        }
    }

    std::stable_sort(scored.begin(), scored.end(), [&](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return items[a.second].label < items[b.second].label;
    });

    std::vector<lsCompletionItem> sorted;
    sorted.reserve(scored.size());
    char buf[8];
    for (size_t i = 0; i < scored.size(); ++i) {
        std::snprintf(buf, sizeof(buf), "%05zu", i);
        auto& item = items[scored[i].second];
        item.sortText = optional<std::string>(std::string(buf));
        sorted.push_back(std::move(item));
    }
    items = std::move(sorted);
}

CompletionList CompletionEngine::complete(const lsTextDocumentPositionParams& params,
                                           const std::shared_ptr<const DocumentState>& snapshot,
                                           const Analyzer& analyzer,
                                           const CancellationToken& tok,
                                           const DesignConfig& design) const {
    const DocumentState& state = *snapshot;
    CompletionList result;
    result.isIncomplete = false;

    const int line = params.position.line;
    const int col  = params.position.character;
    SyntaxIndex context_index;

    CompletionContext ctx;
    std::optional<Analyzer::Members> members;
    try {
        // Context detection should stay cheap for ordinary typing.  The current
        // buffer index has enough information to decide whether the cursor is
        // in a generic identifier, member access, named-port, parameter, macro,
        // include, or explicit scope context.  Do not touch the .f project
        // cache until after we know this request actually needs project-wide
        // symbols.
        //
        // The index stays empty here on purpose.  Detection scans whatever it is
        // given, and handing it the current file's full dynamic index measured
        // ~18ms -> ~37ms per member-access completion on a UVM buffer for no
        // change in results; the AST-based detection below already answers the
        // questions detection actually asks.
        members = members_before(snapshot, analyzer, position_to_offset(state.text, line, col));
        ctx = detect_context(state, line, col, context_index);
        if (members)
            ctx.kind = members->scope ? CompletionContextKind::PackageScope
                                      : CompletionContextKind::MemberAccess;
    } catch (...) {
        ctx.kind = CompletionContextKind::Identifier;
    }
    // A path, not a symbol: nothing below applies, and none of it should run.
    if (ctx.kind == CompletionContextKind::IncludeFile) {
        result.items = include_file_items(state, ctx, analyzer, design, tok);
        return result;
    }
    // Imports and macros are the current file's only: an import written in another
    // buffer must not make its package visible here, while the values the imports
    // gate come from the other buffers' shards.
    for (const auto& mac : get_dynamic_index(state).macros)
        ctx.visible_macros.insert(mac.name);
    ctx.imports = imports_at(state, line, col);

    // clangd-style index layering:
    //
    //   1. current file AST query    — exact unsaved text
    //   2. dynamic/opened-file shard — other buffers parsed in this session
    //   3. background project shard  — .f files parsed asynchronously
    //
    // The expensive/background layer is still context-gated.  Generic typing
    // should not pull the whole .f project into the completion menu, but it is
    // Other open buffers are consumed as per-file shards, not merged into the
    // current file index.  This avoids rebuilding a full "all open files except
    // current" SyntaxIndex on every edit-driven cache miss while still reusing
    // each immutable DocumentState's cached dynamic SyntaxIndex.
    // Deliberately empty: the current file contributes through the AST paths
    // below, not through a provider index.  Copying the cached dynamic index
    // here would add a full per-keystroke index copy for items that are already
    // being emitted from the live AST.
    SyntaxIndex completion_index;
    auto opened_shards = analyzer.opened_file_index_shards(params.textDocument.uri.raw_uri_);
    // The snapshot owns the only guaranteed reference to these shards: a
    // concurrent didOpen/didChange replaces the per-file shard in the analyzer
    // cache and the background publish replaces the snapshot itself.  Keep the
    // snapshot alive for as long as the raw shard pointers are used.
    std::shared_ptr<const ProjectIndexSnapshot> project_index;
    std::vector<const SyntaxIndex*> project_shards;
    if (completion_context_needs_project_index(ctx.kind)) {
        project_index = analyzer.project_index_snapshot();
        if (project_index) {
            project_shards.reserve(project_index->shards.size());
            for (const auto& shard : project_index->shards) {
                if (shard.index)
                    project_shards.push_back(shard.index.get());
            }
        }
    }

    // Collect symbol names declared in the current document for scope scoring.
    // Include AST-derived block locals so live current-file symbols rank as
    // local even though they are no longer stored in DocumentState::index by
    // didChange.
    std::unordered_set<std::string> local_names;
    auto add_local_names = [&](const SyntaxIndex& index) {
        for (const auto& m : index.modules)  local_names.insert(m.name);
        for (const auto& c : index.classes)  local_names.insert(c.name);
        for (const auto& t : index.typedefs) local_names.insert(t.name);
        for (const auto& mac : index.macros) local_names.insert(mac.name);
        for (const auto& v : index.values) {
            if (v.parent_scope.empty() || v.parent_scope == ctx.current_scope_name)
                local_names.insert(v.name);
        }
    };
    add_local_names(completion_index);
    for (const auto& shard : *opened_shards)
        if (shard.index)
            add_local_names(*shard.index);

    std::vector<lsCompletionItem> all_items;
    std::optional<Assigned> assigned; // where the value of an assignment is typed
    std::shared_ptr<const DocumentState> assigned_in;
    std::unordered_set<std::string> expected_names, same_type_names;
    // Inside a class method: each offered name's distance from that class.
    std::unordered_map<std::string, int> member_depth;

    switch (ctx.kind) {
    case CompletionContextKind::Identifier:
    case CompletionContextKind::Unknown:
    case CompletionContextKind::EventControl: {
        // Identifier typing answers from the text-only placeholder
        // (completion_document_state()); the last parse of this buffer still
        // knows its declarations and which class the cursor is in.  Only the
        // declarations: the context was detected on the current text.  Reading
        // them walks that tree, which costs a fraction of its parse, so a file
        // that parses slowly keeps the placeholder's instant answer.
        constexpr auto kPreviousParseWalkBudget = std::chrono::milliseconds(50);
        const DocumentState& parsed =
            !state.tree && state.previous_parsed && state.previous_parsed->tree &&
                    state.previous_parsed->parse_time <= kPreviousParseWalkBudget
                ? *state.previous_parsed
                : state;
        std::vector<std::string> in_class;
        ctx.current_scope_name =
            infer_current_scope(parsed, context_index,
                                position_to_offset(parsed.text, line, col), line, &in_class);
        auto items = current_file_identifier_items_from_ast(parsed, ctx);
        auto macros = current_file_macro_items_from_ast(state, true);
        if (!in_class.empty()) {
            const auto of_class = analyzer.members_of_class(
                &parsed == &state ? snapshot : state.previous_parsed, in_class);
            for (const auto& item : items)
                member_depth.emplace(item.label, 0);
            for (const auto& member : of_class.members)
                if ((ctx.prefix.empty() || prefix_score(member.name, ctx.prefix) != 0) &&
                    can_stand_alone(member) &&
                    member_depth.try_emplace(member.name, member.level).second)
                    items.push_back(member_item(member, false));
        }
        all_items.insert(all_items.end(), std::make_move_iterator(items.begin()),
                         std::make_move_iterator(items.end()));
        all_items.insert(all_items.end(), std::make_move_iterator(macros.begin()),
                         std::make_move_iterator(macros.end()));
        append_current_file_imported_package_items(state, ctx, all_items);
        // The previous parse has the assignment too when only its value was typed since.
        size_t behind = position_to_offset(state.text, line, col);
        backward_read_word(state.text, behind);
        backward_skip_ws(state.text, behind);
        if (parsed.text.compare(0, behind, state.text, 0, behind) == 0)
            assigned = assigned_before(parsed, behind);
        assigned_in = &parsed == &state ? snapshot : state.previous_parsed;
        break;
    }
    case CompletionContextKind::MemberAccess:
    case CompletionContextKind::PackageScope:
        if (members) {
            for (const auto& member : members->members)
                if (can_follow(member, *members))
                    all_items.push_back(member_item(member, members->scope));
            if (members->array)
                append_array_methods(all_items);
        }
        break;
    case CompletionContextKind::NamedPort:
    case CompletionContextKind::Parameter: {
        DesignUnits units(analyzer, snapshot);
        auto items = named_argument_items(units, ctx);
        all_items.insert(all_items.end(), std::make_move_iterator(items.begin()),
                         std::make_move_iterator(items.end()));
        break;
    }
    case CompletionContextKind::Macro: {
        auto items = current_file_macro_items_from_ast(state, false);
        all_items.insert(all_items.end(), std::make_move_iterator(items.begin()),
                         std::make_move_iterator(items.end()));
        if (append_project_macro_items(state, ctx, analyzer, kMaxCompletionItems, all_items))
            result.isIncomplete = true;
        break;
    }
    case CompletionContextKind::NewExpression:
    case CompletionContextKind::BaseClass: {
        auto items = current_file_class_name_items_from_ast(state);
        all_items.insert(all_items.end(), std::make_move_iterator(items.begin()),
                         std::make_move_iterator(items.end()));
        break;
    }
    default:
        break;
    }

    try {
        for (const auto& provider : providers_) {
            if (tok.cancelled) throw CompletionCancelled{};
            if (!provider->accepts(ctx)) continue;
            const auto add = [&](const SyntaxIndex& index) {
                auto items = provider->provide(ctx, index, tok);
                all_items.insert(all_items.end(), std::make_move_iterator(items.begin()),
                                 std::make_move_iterator(items.end()));
            };
            add(completion_index);
            for (const auto& shard : *opened_shards)
                if (shard.index)
                    add(*shard.index);
            for (const auto* shard : project_shards)
                if (shard)
                    add(*shard);
        }
    } catch (const CompletionCancelled&) {
        return result; // return empty on cancellation
    }

    // Degradation: never return empty for Identifier/Unknown context
    if (all_items.empty() && ctx.kind != CompletionContextKind::MemberAccess &&
        ctx.kind != CompletionContextKind::PackageScope &&
        ctx.kind != CompletionContextKind::NamedPort &&
        ctx.kind != CompletionContextKind::Parameter &&
        // Only a class name is legal after `extends`/`implements`; offering the
        // keyword list when the project has no matching class would be noise.
        ctx.kind != CompletionContextKind::BaseClass) {
        KeywordProvider fallback;
        CancellationToken dummy;
        all_items = fallback.provide(ctx, completion_index, dummy);
    }

    if (assigned) {
        std::vector<std::string_view> names;
        for (const auto& item : all_items)
            names.push_back(item.label);
        const auto fitting =
            analyzer.fitting(assigned_in, assigned->name, assigned->selects, names);
        expected_names.insert(fitting.literals.begin(), fitting.literals.end());
        same_type_names.insert(fitting.values.begin(), fitting.values.end());
        for (const auto& literal : fitting.literals)
            all_items.push_back(make_item(literal, lsCompletionItemKind::EnumMember));
    }
    dedupe_completion_items(all_items);
    rank_and_sort(all_items, ctx, local_names, expected_names, same_type_names, member_depth);
    if (all_items.size() > kMaxCompletionItems &&
        (!member_depth.empty() || ctx.kind == CompletionContextKind::Macro)) {
        all_items.erase(all_items.begin() + kMaxCompletionItems, all_items.end());
        result.isIncomplete = true;
    }
    result.items = std::move(all_items);
    return result;
}
