#include "completion.hpp"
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

static std::optional<std::string> type_of_value(const SyntaxIndex& index,
                                                 const std::string& scope,
                                                 const std::string& name);
static bool range_contains_offset(const slang::SourceRange& range, size_t offset);

// Read the symbol that appears immediately before a SystemVerilog scope
// operator (`::`).
//
// The simple case is package scope:
//   uvm_pkg::|
//          ^^ pos points just before the first ':', so the answer is uvm_pkg.
//
// A class scope expression can be parameterized:
//   uvm_config_db#(uvm_object)::|
//                            ^^ skip the balanced #( ... ) suffix first,
//                               then read the base class name.
//
// We intentionally return only the base identifier.  The current syntax index
// stores class declarations by un-specialized name (`uvm_config_db`) rather
// than by every possible parameter specialization, which is exactly what LSP
// completion needs for static members.
static std::string syntax_scope_base_name(const slang::syntax::NameSyntax& name) {
    using namespace slang::syntax;

    // Package names and ordinary class names:
    //   uvm_pkg::
    //   my_class::
    if (const auto* id = name.as_if<IdentifierNameSyntax>())
        return std::string(id->identifier.valueText());

    // Parameterized class names:
    //   uvm_config_db#(uvm_object)::
    //
    // Slang parses the whole left side as ClassNameSyntax, so extracting the
    // `identifier` token gives the unspecialized class declaration name that
    // our SyntaxIndex stores (`uvm_config_db`).
    if (const auto* cls = name.as_if<ClassNameSyntax>())
        return std::string(cls->identifier.valueText());

    // System / keyword / selected names are not the primary target here, but
    // they are real NameSyntax forms. Returning their syntax-owned token text
    // keeps this helper syntactic instead of re-parsing the source string.
    if (const auto* sys = name.as_if<SystemNameSyntax>())
        return std::string(sys->systemIdentifier.valueText());
    if (const auto* kw = name.as_if<KeywordNameSyntax>())
        return std::string(kw->keyword.valueText());
    if (const auto* sel = name.as_if<IdentifierSelectNameSyntax>())
        return std::string(sel->identifier.valueText());

    // For nested scope forms, e.g. pkg::cls::, the current completion provider
    // can only consume one scope key. The useful base for static member lookup
    // is the right-most name of the already-parsed left side (`cls`).
    if (const auto* scoped = name.as_if<ScopedNameSyntax>())
        return syntax_scope_base_name(*scoped->right);

    return {};
}

// Split a dotted receiver into the name that has a declaration and the field
// hops that follow it:
//
//   reg2hw          -> base "reg2hw", hops {}
//   reg2hw.ctrl     -> base "reg2hw", hops {"ctrl"}
//   pkg::cfg.ctrl   -> base "cfg",    hops {"ctrl"}
//
// Only `.` extends a chain.  `::` is scope qualification, not member access, so
// it restarts the base instead of contributing a hop -- otherwise `pkg::cfg.`
// would try to read `cfg` as a field of `pkg`.
static bool syntax_dot_chain(const slang::syntax::NameSyntax& name, std::string& base,
                             std::vector<std::string>& hops) {
    using namespace slang::syntax;

    if (const auto* scoped = name.as_if<ScopedNameSyntax>()) {
        if (scoped->separator.kind == slang::parsing::TokenKind::Dot && scoped->left &&
            scoped->right) {
            if (!syntax_dot_chain(*scoped->left, base, hops))
                return false;
            auto hop = syntax_scope_base_name(*scoped->right);
            if (hop.empty())
                return false;
            hops.push_back(std::move(hop));
            return true;
        }
    }

    base = syntax_scope_base_name(name);
    hops.clear();
    return !base.empty();
}

static std::optional<std::string>
syntax_scope_base_before_double_colon(const slang::syntax::SyntaxTree& tree,
                                      size_t cursor_offset) {
    using namespace slang;
    using namespace slang::syntax;

    struct SeparatorVisitor : public SyntaxVisitor<SeparatorVisitor> {
        size_t cursor_offset;
        size_t best_start{0};
        size_t best_end{0};

        explicit SeparatorVisitor(size_t cursor_offset) : cursor_offset(cursor_offset) {}

        void visitToken(slang::parsing::Token token) {
            if (token && !token.isMissing() &&
                token.kind == parsing::TokenKind::DoubleColon &&
                token.location().valid()) {
                const size_t start = token.location().offset();
                const size_t end = start + token.rawText().size();
                if (end == cursor_offset && end >= best_end) {
                    best_start = start;
                    best_end = end;
                }
            }
        }
    };

    SeparatorVisitor separator(cursor_offset);
    tree.root().visit(separator);
    if (separator.best_end == 0)
        return std::nullopt;

    struct NameVisitor : public SyntaxVisitor<NameVisitor> {
        size_t separator_start;
        size_t best_name_end{0};
        std::optional<std::string> result;

        explicit NameVisitor(size_t separator_start) : separator_start(separator_start) {}

        void consider(const NameSyntax& node) {
            const auto range = node.sourceRange();
            if (!range.start().valid() || !range.end().valid())
                return;

            const size_t end = range.end().offset();
            if (end <= separator_start && end >= best_name_end) {
                auto base = syntax_scope_base_name(node);
                if (!base.empty()) {
                    best_name_end = end;
                    result = std::move(base);
                }
            }
        }

        void handle(const IdentifierNameSyntax& node) {
            consider(node);
            visitDefault(node);
        }

        void handle(const ClassNameSyntax& node) {
            consider(node);
            visitDefault(node);
        }

        void handle(const ScopedNameSyntax& node) {
            // ScopedNameSyntax handles ordinary pkg::name expressions.  The
            // generic nearest-name pass is still useful because incomplete
            // parameterized static scopes can be parsed as a ClassNameSyntax
            // followed by a DoubleColon token rather than as a ScopedNameSyntax.
            consider(node);

            const auto sep = node.separator;
            if (sep && !sep.isMissing() &&
                sep.kind == parsing::TokenKind::DoubleColon &&
                sep.location().valid()) {
                const size_t start = sep.location().offset();
                if (start == separator_start) {
                    auto base = syntax_scope_base_name(*node.left);
                    if (!base.empty()) {
                        best_name_end = separator_start;
                        result = std::move(base);
                    }
                }
            }

            visitDefault(node);
        }

        void handle(const SystemNameSyntax& node) {
            consider(node);
            visitDefault(node);
        }

        void handle(const KeywordNameSyntax& node) {
            consider(node);
            visitDefault(node);
        }

        void handle(const IdentifierSelectNameSyntax& node) {
            consider(node);
            visitDefault(node);
        }
    };

    NameVisitor names(separator.best_start);
    tree.root().visit(names);
    return names.result;
}

static std::optional<std::string> text_scope_base_before_double_colon(const std::string& text,
                                                                      size_t pos) {
    // Slang can fail to build a useful ScopedNameSyntax for edit snapshots like
    // `uvm_pkg::|` where the right-hand name is still missing.  Completion is
    // allowed to use a narrow textual fallback here because `::` is itself the
    // explicit user request for package/static scope completion; unlike generic
    // identifier completion, this does not guess a project-wide context from
    // ordinary typing.
    if (pos < 2 || text[pos - 1] != ':' || text[pos - 2] != ':')
        return std::nullopt;

    size_t lhs_end = pos - 2;
    while (lhs_end > 0 && std::isspace(static_cast<unsigned char>(text[lhs_end - 1])))
        --lhs_end;
    if (lhs_end == 0)
        return std::nullopt;

    size_t scan = lhs_end;

    // Parameterized class static scope:
    //
    //     uvm_config_db#(uvm_object)::|
    //
    // The project index stores the unspecialized class declaration, so skip a
    // balanced #( ... ) suffix and return only `uvm_config_db`.
    if (scan > 0 && text[scan - 1] == ')') {
        int depth = 0;
        while (scan > 0) {
            const char ch = text[scan - 1];
            --scan;
            if (ch == ')') {
                ++depth;
            } else if (ch == '(') {
                --depth;
                if (depth == 0) {
                    size_t before_paren = scan;
                    while (before_paren > 0 &&
                           std::isspace(static_cast<unsigned char>(text[before_paren - 1])))
                        --before_paren;
                    if (before_paren > 0 && text[before_paren - 1] == '#') {
                        scan = before_paren - 1;
                    } else {
                        scan = lhs_end;
                    }
                    break;
                }
            }
        }
    }

    while (scan > 0 && std::isspace(static_cast<unsigned char>(text[scan - 1])))
        --scan;

    const size_t ident_end = scan;
    while (scan > 0 && is_identifier_char(text[scan - 1]))
        --scan;
    if (scan == ident_end)
        return std::nullopt;
    return text.substr(scan, ident_end - scan);
}

// Segment left of the scope base: `my_item` in `my_item::type_id::|`.
//
// The base alone is ambiguous whenever a name is declared once per class, which
// is exactly the shape `type_id` has.  Read textually for the same reason the
// base fallback above does: `::` is the user's explicit request for scope
// completion, so this guesses no context from ordinary typing.
static std::string text_scope_qualifier_before_double_colon(const std::string& text, size_t pos) {
    if (pos < 2 || text[pos - 1] != ':' || text[pos - 2] != ':')
        return {};

    size_t scan = pos - 2;
    while (scan > 0 && std::isspace(static_cast<unsigned char>(text[scan - 1])))
        --scan;
    const size_t base_end = scan;
    while (scan > 0 && is_identifier_char(text[scan - 1]))
        --scan;
    if (scan == base_end)
        return {};

    while (scan > 0 && std::isspace(static_cast<unsigned char>(text[scan - 1])))
        --scan;
    if (scan < 2 || text[scan - 1] != ':' || text[scan - 2] != ':')
        return {};
    scan -= 2;
    while (scan > 0 && std::isspace(static_cast<unsigned char>(text[scan - 1])))
        --scan;

    const size_t qualifier_end = scan;
    while (scan > 0 && is_identifier_char(text[scan - 1]))
        --scan;
    if (scan == qualifier_end)
        return {};
    return text.substr(scan, qualifier_end - scan);
}

struct DotCompletionSyntaxContext {
    size_t dot_offset{0};
    std::string base_name;
    // Field hops written between base_name and the cursor's dot, in order.
    //
    //   reg2hw.            -> base_name "reg2hw", member_chain {}
    //   reg2hw.ctrl.       -> base_name "reg2hw", member_chain {"ctrl"}
    //
    // Only the base names a declaration; every hop is a field of the type
    // resolved so far, so the two cannot be looked up the same way.
    std::vector<std::string> member_chain;
    // Set when the receiver is an implicit handle rather than a named value,
    // i.e. SyntaxKind::ThisHandle or SyntaxKind::SuperHandle.  Those carry no
    // identifier to look up -- their type comes from the enclosing class -- so
    // base_name stays empty and the caller resolves the type directly.
    slang::syntax::SyntaxKind base_handle{slang::syntax::SyntaxKind::Unknown};
};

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
    const auto start = tree.root().sourceRange().start();
    if (!start.valid())
        return slang::BufferID{};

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

static std::optional<DotCompletionSyntaxContext>
syntax_dot_context_before_cursor(const slang::syntax::SyntaxTree& tree, size_t cursor_offset) {
    using namespace slang;
    using namespace slang::syntax;

    const auto& sm = tree.sourceManager();
    const auto document_buffer = completion_document_buffer(tree);

    struct DotVisitor : public SyntaxVisitor<DotVisitor> {
        const slang::SourceManager& sm;
        slang::BufferID document_buffer;
        size_t cursor_offset;
        size_t best_start{0};
        size_t best_end{0};

        DotVisitor(const slang::SourceManager& sm, slang::BufferID document_buffer,
                   size_t cursor_offset)
            : sm(sm), document_buffer(document_buffer), cursor_offset(cursor_offset) {}

        void visitToken(slang::parsing::Token token) {
            if (token && !token.isMissing() && token.kind == parsing::TokenKind::Dot) {
                const auto start = completion_original_offset(sm, document_buffer, token.location());
                if (!start)
                    return;
                const size_t end = *start + token.rawText().size();
                if (end == cursor_offset && end >= best_end) {
                    best_start = *start;
                    best_end = end;
                }
            }
        }
    };

    DotVisitor dots(sm, document_buffer, cursor_offset);
    tree.root().visit(dots);
    if (dots.best_end == 0)
        return std::nullopt;

    struct NameVisitor : public SyntaxVisitor<NameVisitor> {
        const slang::SourceManager& sm;
        slang::BufferID document_buffer;
        size_t dot_start;
        size_t best_end{0};
        std::string result;
        std::vector<std::string> chain;
        SyntaxKind handle_kind{SyntaxKind::Unknown};

        NameVisitor(const slang::SourceManager& sm, slang::BufferID document_buffer,
                    size_t dot_start)
            : sm(sm), document_buffer(document_buffer), dot_start(dot_start) {}

        void consider(const slang::syntax::NameSyntax& node) {
            // Take the end from the last token rather than from the node range:
            // an expansion range end cannot be mapped back to the document, but
            // a token start can, and its raw text gives the width.
            const auto last = node.getLastToken();
            if (!last)
                return;
            const auto start = completion_original_offset(sm, document_buffer, last.location());
            if (!start)
                return;
            const size_t end = *start + last.rawText().size();
            if (end != dot_start || end < best_end)
                return;
            std::string base;
            std::vector<std::string> hops;
            if (!syntax_dot_chain(node, base, hops))
                return;
            // `reg2hw.ctrl` and its own `ctrl` child both end at the cursor's
            // dot.  Keep the outermost match, which is the one that still
            // carries the hops -- the child alone would look like a receiver
            // named `ctrl` that no declaration can explain.
            if (end == best_end && hops.size() < chain.size())
                return;
            best_end = end;
            result = std::move(base);
            chain = std::move(hops);
        }

        void handle(const IdentifierNameSyntax& node) {
            consider(node);
            visitDefault(node);
        }

        void handle(const IdentifierSelectNameSyntax& node) {
            consider(node);
            visitDefault(node);
        }

        void handle(const ScopedNameSyntax& node) {
            consider(node);
            visitDefault(node);
        }

        // `this` and `super` parse as KeywordNameSyntax, so they reach the
        // visitor as names but have no identifier for syntax_scope_base_name()
        // to return.  Record which handle it is instead; the type comes from
        // the enclosing class, not from a declaration lookup.
        void handle(const KeywordNameSyntax& node) {
            if (node.kind != SyntaxKind::ThisHandle && node.kind != SyntaxKind::SuperHandle) {
                visitDefault(node);
                return;
            }
            const auto start = completion_original_offset(sm, document_buffer, node.keyword.location());
            if (start) {
                const size_t end = *start + node.keyword.rawText().size();
                if (end == dot_start && end >= best_end) {
                    best_end = end;
                    result.clear();
                    chain.clear();
                    handle_kind = node.kind;
                }
            }
            visitDefault(node);
        }
    };

    NameVisitor names(sm, document_buffer, dots.best_start);
    tree.root().visit(names);
    return DotCompletionSyntaxContext{.dot_offset = dots.best_start,
                                      .base_name = names.result,
                                      .member_chain = std::move(names.chain),
                                      .base_handle = names.handle_kind};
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

static std::optional<std::string>
simple_lhs_name_from_expression(const slang::syntax::ExpressionSyntax& expr) {
    using namespace slang::syntax;

    if (const auto* id = expr.as_if<IdentifierNameSyntax>())
        return std::string(id->identifier.valueText());

    // Common assignment LHS forms still have the assigned object as the left
    // side of the expression:
    //
    //   arr[i] = |
    //
    // We return `arr`, letting the existing SyntaxIndex value-type lookup infer
    // the element-compatible base type best-effort.
    if (const auto* sel = expr.as_if<ElementSelectExpressionSyntax>())
        return simple_lhs_name_from_expression(*sel->left);

    return std::nullopt;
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

static std::string infer_assignment_lhs_type_from_syntax(
    const slang::syntax::SyntaxTree& tree, size_t cursor_offset, const SyntaxIndex& index,
    const std::string& current_scope) {
    using namespace slang::syntax;

    struct AssignmentVisitor : public SyntaxVisitor<AssignmentVisitor> {
        size_t cursor_offset;
        const SyntaxIndex& index;
        const std::string& current_scope;
        size_t best_operator_start{0};
        std::string result;

        AssignmentVisitor(size_t cursor_offset, const SyntaxIndex& index,
                          const std::string& current_scope) :
            cursor_offset(cursor_offset), index(index), current_scope(current_scope) {}

        void handle(const BinaryExpressionSyntax& node) {
            if (!is_assignment_expression_kind(node.kind)) {
                visitDefault(node);
                return;
            }

            const size_t op_start = token_start_offset(node.operatorToken);
            const size_t op_end = token_end_offset(node.operatorToken);
            if (op_start == SIZE_MAX || op_end == SIZE_MAX || op_end > cursor_offset) {
                visitDefault(node);
                return;
            }

            // Use token/node facts rather than scanning source text.  The
            // cursor can be after a missing RHS (`state = |`), so we do not
            // require the assignment expression's sourceRange to contain the
            // cursor.  Instead, choose the nearest assignment operator before
            // the cursor in the current SyntaxTree.
            if (op_start < best_operator_start) {
                visitDefault(node);
                return;
            }

            if (auto lhs_name = simple_lhs_name_from_expression(*node.left)) {
                if (auto lhs_type = type_of_value(index, current_scope, *lhs_name)) {
                    best_operator_start = op_start;
                    result = trim_copy(*lhs_type);
                }
            }

            visitDefault(node);
        }
    };

    AssignmentVisitor visitor(cursor_offset, index, current_scope);
    tree.root().visit(visitor);
    return visitor.result;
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

static std::string infer_current_scope(const DocumentState& state, const SyntaxIndex& index,
                                       size_t offset, int line) {
    if (!state.tree)
        return infer_current_scope_from_index(index, line);

    using namespace slang::syntax;

    struct Visitor : public SyntaxVisitor<Visitor> {
        size_t offset;
        std::string result;
        size_t best_width{SIZE_MAX};

        explicit Visitor(size_t offset) : offset(offset) {}

        void consider(const SyntaxNode& node, std::string name) {
            if (name.empty())
                return;
            const auto range = node.sourceRange();
            if (!range_contains_offset(range, offset))
                return;
            const size_t width = range.end().offset() - range.start().offset();
            if (width <= best_width) {
                best_width = width;
                result = std::move(name);
            }
        }

        void handle(const ModuleDeclarationSyntax& node) {
            consider(node, std::string(node.header->name.valueText()));
            visitDefault(node);
        }

        void handle(const ClassDeclarationSyntax& node) {
            consider(node, std::string(node.name.valueText()));
            visitDefault(node);
        }

        // `function void C::m(...)` outside the class: its body is C's scope.
        void handle(const FunctionDeclarationSyntax& node) {
            const auto* scoped = node.prototype && node.prototype->name
                                     ? node.prototype->name->as_if<ScopedNameSyntax>()
                                     : nullptr;
            if (scoped && scoped->left && scoped->left->getLastToken())
                consider(node, std::string(scoped->left->getLastToken().valueText()));
        }
    };

    Visitor visitor(offset);
    state.tree->root().visit(visitor);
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

static std::optional<std::string> type_of_value(const SyntaxIndex& index,
                                                 const std::string& scope,
                                                 const std::string& name) {
    // Single pass: prefer scoped match, keep first unscoped hit as fallback.
    std::optional<std::string> fallback_value;
    for (const auto& v : index.values) {
        if (v.name != name || v.type.empty()) continue;
        if (!scope.empty() && v.parent_scope == scope) return v.type;
        if (!fallback_value) fallback_value = v.type;
    }
    if (fallback_value) return fallback_value;

    // A field declared on the enclosing class (or one of its base classes)
    // isn't in index.values -- process_class() files it under
    // ClassEntry.fields instead. Walk the inheritance chain so a field used
    // from an inherited method (a common UVM pattern, e.g. `vif` accessed
    // from a subclass's build_phase) resolves too.
    if (!scope.empty()) {
        std::unordered_set<std::string> visited_classes;
        std::string cls_name = scope;
        while (!cls_name.empty() && visited_classes.insert(cls_name).second) {
            const auto it = index.class_by_name.find(cls_name);
            if (it == index.class_by_name.end())
                break;
            const auto& cls = index.classes[it->second];
            for (const auto& f : cls.fields) {
                if (f.name == name && !f.type.empty())
                    return f.type;
            }
            cls_name = base_class_lookup_name(cls.base_class);
        }
    }

    std::optional<std::string> fallback_inst;
    for (const auto& inst : index.instances) {
        if (inst.instance_name != name) continue;
        if (!scope.empty() && inst.parent_module == scope) return inst.module_name;
        if (!fallback_inst) fallback_inst = inst.module_name;
    }
    return fallback_inst;
}

static std::string completion_base_type_name(std::string type) {
    type = trim_copy(std::move(type));
    if (type.empty())
        return {};
    const size_t paren = type.find("#(");
    if (paren != std::string::npos)
        type.erase(paren);
    // A package qualifier has to go before the leading-identifier scan below,
    // which would otherwise reduce `cfg_pkg::base_cfg` to the package name and
    // make every class lookup on that type miss.  The scan itself must stay
    // leading-component so ordinary declarations such as `logic [7:0]` still
    // reduce to `logic`.
    if (const size_t scope = type.rfind("::"); scope != std::string::npos)
        type.erase(0, scope + 2);
    type = trim_copy(std::move(type));
    // A virtual interface handle's DataTypeSyntax node text includes the
    // `virtual` (and optional `interface`) keyword ahead of the interface
    // name, e.g. `virtual lv_full_if` or `virtual interface lv_full_if`.
    // Strip those keywords so the identifier scan below lands on the actual
    // interface name instead of returning "virtual" as the type.
    for (const std::string_view kw : {"virtual", "interface"}) {
        if (type.size() > kw.size() && type.compare(0, kw.size(), kw) == 0 &&
            std::isspace(static_cast<unsigned char>(type[kw.size()]))) {
            type.erase(0, kw.size());
            type = trim_copy(std::move(type));
        }
    }
    size_t end = 0;
    while (end < type.size() && is_identifier_char(type[end]))
        ++end;
    return type.substr(0, end);
}

static std::unordered_set<std::string> enum_members_for_type(const SyntaxIndex& index,
                                                             const std::string& type) {
    std::unordered_set<std::string> members;
    if (type.empty())
        return members;
    for (const auto& t : index.typedefs) {
        if (t.name == type && t.is_enum) {
            for (const auto& em : t.enum_members)
                members.insert(em.name);
            break;
        }
    }
    return members;
}

static std::unordered_set<std::string> value_names_for_type(const SyntaxIndex& index,
                                                            const CompletionContext& ctx) {
    std::unordered_set<std::string> names;
    if (ctx.expected_type.empty())
        return names;

    const std::string expected = completion_base_type_name(ctx.expected_type);
    if (expected.empty())
        return names;

    for (const auto& v : index.values) {
        if (v.name.empty() || v.type.empty())
            continue;
        if (!ctx.current_scope_name.empty() && !v.parent_scope.empty() &&
            v.parent_scope != ctx.current_scope_name &&
            !index.package_names.count(v.parent_scope))
            continue;

        if (completion_base_type_name(v.type) == expected)
            names.insert(v.name);
    }
    return names;
}

static void append_set(std::unordered_set<std::string>& dst,
                       std::unordered_set<std::string> src) {
    dst.insert(std::make_move_iterator(src.begin()), std::make_move_iterator(src.end()));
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

// Whether @p imp's design unit holds the cursor.  current_scope_name is the
// innermost scope (a class, `C` for `C::m`), not the module or package the
// import sits in; an import that knows its end is placed by its position range,
// which the callers check next.
static bool import_scope_reaches(const ImportEntry& imp, const CompletionContext& ctx) {
    return imp.parent_scope.empty() || imp.end_line > 0 ||
           imp.parent_scope == ctx.current_scope_name;
}

static bool value_visible_in_context(const SyntaxIndex& index, const CompletionContext& ctx,
                                     const ValueEntry& value) {
    if (!ctx.current_scope_name.empty() && !value.parent_scope.empty() &&
        value.parent_scope != ctx.current_scope_name) {
        if (!index.package_names.count(value.parent_scope))
            return false;

        bool imported = false;
        for (const auto& imp : ctx.visible_imports) {
            if (imp.package_name != value.parent_scope)
                continue;
            if (!import_scope_reaches(imp, ctx))
                continue;
            if (!import_in_effect_at(imp, ctx.line + 1, ctx.col))
                continue;
            if (imp.wildcard || imp.symbol_name == value.name) {
                imported = true;
                break;
            }
        }
        if (!imported)
            return false;
    }

    if (value.scope_start_line > 0 && value.scope_end_line > 0) {
        const int one_based_line = ctx.line + 1;
        if (one_based_line < value.scope_start_line || one_based_line > value.scope_end_line)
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

    for (const auto& imp : ctx.visible_imports) {
        if (imp.package_name != package_name)
            continue;
        if (!import_scope_reaches(imp, ctx))
            continue;
        if (!import_in_effect_at(imp, ctx.line + 1, ctx.col))
            continue;
        if (imp.wildcard || imp.symbol_name == symbol_name)
            return true;
    }
    return false;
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
        const CompletionContext& ctx;
        size_t offset;
        std::vector<lsCompletionItem>& items;
        std::unordered_set<std::string>& seen;
        bool in_current_module{false};
        bool in_subroutine{false};
        int package_depth{0};
        std::vector<bool> block_contains_cursor;

        Visitor(const slang::SourceManager& sm, const CompletionContext& ctx, size_t offset,
                std::vector<lsCompletionItem>& items, std::unordered_set<std::string>& seen)
            : sm(sm), ctx(ctx), offset(offset), items(items), seen(seen) {}

        bool contains(const SyntaxNode& node) const {
            const auto r = node.sourceRange();
            return r.start().valid() && r.end().valid() &&
                   r.start().offset() <= offset && offset <= r.end().offset();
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

    Visitor visitor(state.tree->sourceManager(), ctx, offset, items, seen);
    state.tree->root().visit(visitor);
    return items;
}

static std::string current_ast_decl_text(const slang::syntax::SyntaxNode& node) {
    return trim_copy(node.toString());
}

static bool current_ast_token_before(const slang::parsing::Token& token, size_t offset) {
    return token && token.location().valid() && token.location().offset() <= offset;
}

static void current_ast_add_port_item(std::vector<lsCompletionItem>& items,
                                      std::unordered_set<std::string>& seen,
                                      const PortEntry& p,
                                      bool parameter_context) {
    if (!seen.insert(p.name).second)
        return;
    lsCompletionItem item;
    item.label = "." + p.name;
    item.filterText = optional<std::string>(p.name);
    item.kind = optional<lsCompletionItemKind>(parameter_context
                                                  ? lsCompletionItemKind::Constant
                                                  : lsCompletionItemKind::Field);
    std::string detail = p.direction + (p.type.empty() ? "" : " " + p.type);
    if (parameter_context && !p.default_value.empty())
        detail += (detail.empty() ? "" : " ") + std::string("= ") + p.default_value;
    if (!detail.empty())
        item.detail = optional<std::string>(std::move(detail));
    item.insertText = optional<std::string>(parameter_context ? p.name + "(${1:})"
                                                              : p.name + "(${1:" + p.name + "})");
    item.insertTextFormat = optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
    items.push_back(std::move(item));
}

static std::string current_ast_port_type(const slang::syntax::PortHeaderSyntax& header) {
    using namespace slang::syntax;
    if (const auto* variable = header.as_if<VariablePortHeaderSyntax>())
        return current_ast_decl_text(*variable->dataType);
    if (const auto* net = header.as_if<NetPortHeaderSyntax>())
        return current_ast_decl_text(*net->dataType);
    return {};
}

static std::vector<lsCompletionItem>
current_file_named_argument_items_from_ast(const DocumentState& state, const CompletionContext& ctx) {
    std::vector<lsCompletionItem> items;
    if (!state.tree || ctx.scope_name.empty())
        return items;

    using namespace slang::syntax;
    struct Visitor : SyntaxVisitor<Visitor> {
        const CompletionContext& ctx;
        std::vector<lsCompletionItem>& items;
        std::unordered_set<std::string> seen;

        Visitor(const CompletionContext& ctx, std::vector<lsCompletionItem>& items)
            : ctx(ctx), items(items) {}

        void handle(const ModuleDeclarationSyntax& node) {
            if (std::string(node.header->name.valueText()) != ctx.scope_name)
                return;

            auto add = [&](const slang::parsing::Token& name, std::string direction,
                           std::string type, std::string default_value = {}) {
                if (!name)
                    return;
                const bool is_param = direction == "parameter" || direction == "localparam";
                if (ctx.kind == CompletionContextKind::NamedPort && is_param)
                    return;
                if (ctx.kind == CompletionContextKind::Parameter && !is_param)
                    return;
                if (ctx.connected_ports.count(std::string(name.valueText())))
                    return;
                current_ast_add_port_item(items, seen,
                                          PortEntry{.name = std::string(name.valueText()),
                                                    .direction = std::move(direction),
                                                    .type = std::move(type),
                                                    .default_value = std::move(default_value)},
                                          ctx.kind == CompletionContextKind::Parameter);
            };

            if (node.header->parameters) {
                for (const auto* base : node.header->parameters->declarations) {
                    const auto* param = base ? base->as_if<ParameterDeclarationSyntax>() : nullptr;
                    if (!param)
                        continue;
                    const auto type = current_ast_decl_text(*param->type);
                    for (const auto* decl : param->declarators) {
                        if (!decl)
                            continue;
                        std::string def;
                        if (decl->initializer)
                            def = current_ast_decl_text(*decl->initializer->expr);
                        add(decl->name, std::string(param->keyword.valueText()), type, def);
                    }
                }
            }

            if (node.header->ports) {
                if (const auto* ansi = node.header->ports->as_if<AnsiPortListSyntax>()) {
                    for (const auto* port : ansi->ports) {
                        if (const auto* implicit = port ? port->as_if<ImplicitAnsiPortSyntax>() : nullptr) {
                            add(implicit->declarator->name,
                                port_direction(*implicit->header),
                                current_ast_port_type(*implicit->header));
                        } else if (const auto* explicit_port =
                                       port ? port->as_if<ExplicitAnsiPortSyntax>() : nullptr) {
                            add(explicit_port->name, std::string(explicit_port->direction.valueText()),
                                {});
                        }
                    }
                }
            }

            for (const auto* member : node.members) {
                const auto* port_decl = member ? member->as_if<PortDeclarationSyntax>() : nullptr;
                if (!port_decl)
                    continue;
                const auto direction = port_direction(*port_decl->header);
                const auto type = current_ast_port_type(*port_decl->header);
                for (const auto* decl : port_decl->declarators) {
                    if (decl)
                        add(decl->name, direction, type);
                }
            }
        }
    };

    Visitor visitor(ctx, items);
    state.tree->root().visit(visitor);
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

static std::vector<lsCompletionItem>
current_file_package_scope_items_from_ast(const DocumentState& state, std::string_view scope) {
    std::vector<lsCompletionItem> items;
    if (!state.tree || scope.empty())
        return items;
    std::unordered_set<std::string> seen;
    using namespace slang::syntax;
    struct Visitor : SyntaxVisitor<Visitor> {
        std::string_view scope;
        std::vector<lsCompletionItem>& items;
        std::unordered_set<std::string>& seen;
        Visitor(std::string_view scope, std::vector<lsCompletionItem>& items,
                std::unordered_set<std::string>& seen)
            : scope(scope), items(items), seen(seen) {}
        void handle(const ModuleDeclarationSyntax& node) {
            if (node.kind == SyntaxKind::PackageDeclaration &&
                std::string_view(node.header->name.valueText()) == scope) {
                for (const auto* member : node.members) {
                    if (member)
                        current_ast_emit_package_member(*member, items, seen);
                }
                return;
            }
            visitDefault(node);
        }
        void handle(const ClassDeclarationSyntax& node) {
            if (std::string_view(node.name.valueText()) != scope)
                return;
            for (const auto* item : node.items) {
                if (!item)
                    continue;
                if (const auto* method = item->as_if<ClassMethodDeclarationSyntax>()) {
                    push_unique_item(
                        items, seen, completion_ast_text(*method->declaration->prototype->name),
                        method->declaration->kind == SyntaxKind::TaskDeclaration
                            ? lsCompletionItemKind::Method
                            : lsCompletionItemKind::Function);
                    continue;
                }
                // A typedef in a class body is reached through `::` just like a
                // static method.  `uvm_object_utils(T)` declares `type_id` this
                // way, and `T::type_id::create(...)` is the most-typed line in
                // a UVM testbench, so omitting nested types hides it.
                const auto* prop = item->as_if<ClassPropertyDeclarationSyntax>();
                const auto* td = prop ? prop->declaration->as_if<TypedefDeclarationSyntax>()
                                      : item->as_if<TypedefDeclarationSyntax>();
                if (td)
                    push_unique_item(items, seen, std::string(td->name.valueText()),
                                     td->type->kind == SyntaxKind::EnumType
                                         ? lsCompletionItemKind::Enum
                                         : lsCompletionItemKind::TypeParameter);
            }
        }
    } visitor(scope, items, seen);
    state.tree->root().visit(visitor);
    return items;
}

// Type a typedef declared anywhere in the current file names, or empty.
//
// This deliberately looks inside class bodies and through macro expansions:
// `uvm_object_utils(T)` expands to `typedef uvm_object_registry #(T, "T")
// type_id;`, and `T::type_id::create(...)` is the most-typed line in a UVM
// testbench.  Without resolving the typedef, that scope has no members at all.
///
/// `named_only` admits only a typedef of a named type (a class handle alias),
/// so a `typedef struct {...} t;` keeps `t` as the scope its fields live in.
static std::string current_file_typedef_target_from_ast(const DocumentState& state,
                                                        std::string_view name,
                                                        bool named_only = false) {
    if (!state.tree || name.empty())
        return {};
    // One walk per snapshot: a member-access request asks several times.
    std::call_once(state.typedef_targets_once_, [&] {
        using namespace slang::syntax;
        struct Visitor : SyntaxVisitor<Visitor> {
            std::unordered_map<std::string, std::pair<std::string, std::string>>& out;
            explicit Visitor(decltype(out) out) : out(out) {}
            void handle(const TypedefDeclarationSyntax& node) {
                auto target = completion_base_type_name(current_ast_decl_text(*node.type));
                if (!target.empty()) {
                    auto& [any, named] = out[std::string(node.name.valueText())];
                    if (named.empty() && node.type->kind == SyntaxKind::NamedType)
                        named = target;
                    if (any.empty())
                        any = std::move(target);
                }
                visitDefault(node);
            }
        } visitor(state.typedef_targets_cache_);
        state.tree->root().visit(visitor);
    });
    const auto it = state.typedef_targets_cache_.find(std::string(name));
    if (it == state.typedef_targets_cache_.end())
        return {};
    return named_only ? it->second.second : it->second.first;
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

static std::optional<std::string> field_type_in_shard_hierarchy(const SyntaxIndex& index,
                                                                std::string class_name,
                                                                const std::string& field_name,
                                                                std::string* declarer = nullptr);

// Type of `field_name` inside `type_name`, as declared in the buffer being
// edited.  The current file contributes to completion only through its AST --
// completion_index is deliberately empty -- so a type declared here is
// invisible to the shard lookup used for everything else.
//
// Both aggregate forms are accepted: a `a.b.c` chain does not care whether a
// hop lands on a struct field or a class property.
static std::optional<std::string>
current_file_field_type_from_ast(const DocumentState& state, const std::string& type_name,
                                 const std::string& field_name) {
    if (!state.tree || type_name.empty() || field_name.empty())
        return std::nullopt;
    using namespace slang::syntax;
    std::optional<std::string> result;
    struct Visitor : SyntaxVisitor<Visitor> {
        const std::string& type_name;
        const std::string& field_name;
        std::optional<std::string>& result;
        Visitor(const std::string& type_name, const std::string& field_name,
                std::optional<std::string>& result)
            : type_name(type_name), field_name(field_name), result(result) {}
        void handle(const TypedefDeclarationSyntax& node) {
            if (result || std::string(node.name.valueText()) != type_name)
                return;
            const auto* st = node.type->as_if<StructUnionTypeSyntax>();
            if (!st)
                return;
            for (const auto* member : st->members) {
                if (!member)
                    continue;
                for (const auto* decl : member->declarators) {
                    if (decl && std::string(decl->name.valueText()) == field_name) {
                        result = current_ast_decl_text(*member->type);
                        return;
                    }
                }
            }
        }
        void handle(const ClassDeclarationSyntax& node) {
            if (result || std::string(node.name.valueText()) != type_name) {
                visitDefault(node);
                return;
            }
            for (const auto* item : node.items) {
                const auto* prop = item ? item->as_if<ClassPropertyDeclarationSyntax>() : nullptr;
                const auto* data =
                    prop ? prop->declaration->as_if<DataDeclarationSyntax>() : nullptr;
                if (!data)
                    continue;
                for (const auto* decl : data->declarators) {
                    if (decl && std::string(decl->name.valueText()) == field_name) {
                        result = current_ast_decl_text(*data->type);
                        return;
                    }
                }
            }
        }
    } visitor(type_name, field_name, result);
    state.tree->root().visit(visitor);
    return result;
}

// Same lookup against one shard.  Struct typedefs first, then classes, which
// also walks the base-class chain.
static std::optional<std::string> field_type_in_shard(const SyntaxIndex& index,
                                                      const std::string& type_name,
                                                      const std::string& field_name) {
    if (const auto it = index.typedef_by_name.find(type_name);
        it != index.typedef_by_name.end() && it->second < index.typedefs.size()) {
        for (const auto& field : index.typedefs[it->second].fields) {
            if (field.name == field_name && !field.type.empty())
                return field.type;
        }
    }
    return field_type_in_shard_hierarchy(index, type_name, field_name);
}

static std::string current_file_type_of_name_from_ast(const DocumentState& state,
                                                      const CompletionContext& ctx,
                                                      std::string* declared_text = nullptr) {
    if (!state.tree || ctx.scope_name.empty())
        return ctx.scope_name;
    const size_t offset = position_to_offset(state.text, ctx.line, ctx.col);
    std::string result;
    std::string text; // as declared, `drv_base #(item_c)` with its arguments
    using namespace slang::syntax;
    struct Visitor : SyntaxVisitor<Visitor> {
        const CompletionContext& ctx;
        size_t offset;
        std::string& result;
        std::string& text;
        Visitor(const CompletionContext& ctx, size_t offset, std::string& result,
                std::string& text)
            : ctx(ctx), offset(offset), result(result), text(text) {}
        bool before(const slang::parsing::Token& t) const {
            return current_ast_token_before(t, offset);
        }
        void handle(const DataDeclarationSyntax& node) {
            if (!result.empty())
                return;
            for (const auto* decl : node.declarators) {
                if (decl && before(decl->name) && decl->name.valueText() == ctx.scope_name) {
                    text = current_ast_decl_text(*node.type);
                    result = completion_base_type_name(text);
                    return;
                }
            }
            visitDefault(node);
        }
        void handle(const LocalVariableDeclarationSyntax& node) {
            if (!result.empty())
                return;
            for (const auto* decl : node.declarators) {
                if (decl && before(decl->name) && decl->name.valueText() == ctx.scope_name) {
                    text = current_ast_decl_text(*node.type);
                    result = completion_base_type_name(text);
                    return;
                }
            }
            visitDefault(node);
        }
        void handle(const HierarchyInstantiationSyntax& node) {
            if (!result.empty())
                return;
            for (const auto* inst : node.instances) {
                if (inst && inst->decl && inst->decl->name.valueText() == ctx.scope_name) {
                    result = std::string(node.type.valueText());
                    return;
                }
            }
        }
        // ANSI module port, e.g. `input uart_reg_pkg::uart_reg2hw_t reg2hw`.
        // Without this, a receiver that is one of the current module's own
        // ports resolves to nothing here, and the caller falls back to a
        // same-name lookup across every other file's index instead.
        void handle(const ImplicitAnsiPortSyntax& node) {
            if (!result.empty() || !node.header || !node.declarator)
                return;
            if (before(node.declarator->name) &&
                node.declarator->name.valueText() == ctx.scope_name)
                result = completion_base_type_name(current_ast_port_type(*node.header));
        }
        // Non-ANSI port declaration, e.g. `input uart_reg_pkg::uart_reg2hw_t reg2hw;`
        // inside the module body (paired with a bare name in the port list).
        void handle(const PortDeclarationSyntax& node) {
            if (!result.empty() || !node.header)
                return;
            for (const auto* decl : node.declarators) {
                if (decl && before(decl->name) && decl->name.valueText() == ctx.scope_name) {
                    result = completion_base_type_name(current_ast_port_type(*node.header));
                    return;
                }
            }
        }
        // `task run_phase(uvm_phase phase);` — the receiver is a subroutine
        // argument, which is neither a data declaration nor an instance.
        void handle(const FunctionPortSyntax& node) {
            if (!result.empty() || !node.dataType || !node.declarator)
                return;
            if (before(node.declarator->name) &&
                node.declarator->name.valueText() == ctx.scope_name) {
                text = current_ast_decl_text(*node.dataType);
                result = completion_base_type_name(text);
            }
        }
    } visitor(ctx, offset, result, text);
    state.tree->root().visit(visitor);
    if (declared_text)
        *declared_text = std::move(text);
    return result.empty() ? ctx.scope_name : result;
}

struct CurrentFileClassBase {
    bool declared_here{false}; // the class itself is declared in this file
    std::string base;          // its extends clause, empty when it has none
    std::string written;       // the same as written, `vend::agent #(T)`
};

/// What this file's AST says about @p class_name and its immediate base.
///
/// Both facts are reported because callers need to tell "this file does not
/// declare the class" apart from "it declares it with no base"; collapsing them
/// into one empty string loses the distinction that decides whether the shard
/// layer should take over.
/// Of two classes of that name, the one around @p offset, else the last.
static CurrentFileClassBase current_file_class_base(const DocumentState& state,
                                                    std::string_view class_name,
                                                    size_t offset = std::string::npos) {
    CurrentFileClassBase info;
    if (!state.tree || class_name.empty())
        return info;
    using namespace slang::syntax;

    struct ClassBaseVisitor : SyntaxVisitor<ClassBaseVisitor> {
        std::string_view class_name;
        size_t offset;
        CurrentFileClassBase& info;
        bool around{false};
        ClassBaseVisitor(std::string_view class_name, size_t offset, CurrentFileClassBase& info)
            : class_name(class_name), offset(offset), info(info) {}
        void handle(const ClassDeclarationSyntax& node) {
            if (std::string_view(node.name.valueText()) != class_name) {
                visitDefault(node);
                return;
            }
            if (around)
                return;
            around = range_contains_offset(node.sourceRange(), offset);
            if (around)
                info = {};
            info.declared_here = true;
            if (node.extendsClause) {
                info.written = current_ast_decl_text(*node.extendsClause->baseName);
                info.base = completion_base_type_name(info.written);
            }
        }
    } visitor(class_name, offset, info);

    state.tree->root().visit(visitor);
    return info;
}

// Walk the current file's `extends` chain and return the first base class the
// file does not declare itself.
//
// Member access is layered the same way the index is: the receiver's class can
// be an open-buffer class while its base lives in a closed project shard.  The
// AST walk above can only emit members it can see, so the caller needs the name
// to continue the climb with in the shard layer.
//
// Note this deliberately answers only for bases the shard layer must resolve.
// A `super.` receiver wants the immediate base whether or not this file
// declares it, and so calls current_file_class_base() directly.
static std::string current_file_unresolved_base_class(const DocumentState& state,
                                                      std::string_view class_name) {
    if (!state.tree || class_name.empty())
        return {};

    std::string current(class_name);
    std::unordered_set<std::string> visited;
    while (visited.insert(current).second) {
        const auto info = current_file_class_base(state, current);
        if (!info.declared_here || info.base.empty())
            return {};
        current = info.base;

        if (!current_file_class_base(state, current).declared_here)
            return current; // declared elsewhere — the shard layer takes over
    }
    return {};
}

/// A base class this file does not declare, and where its name is written.
struct ClassWrittenHere {
    std::string written;             // `vend::agent #(T)`
    std::vector<std::string> scopes; // the classes and package around it, innermost first
    int line{0};                     // 1-based
    int col{0};                      // 0-based
};

/// The classes this file declares, and which of them a class extends.
///
/// A base is followed to the declaration its `extends` names, not by the bare
/// name: in `class agent extends vend::agent` that name is the class's own.
class CurrentFileClasses {
  public:
    using Class = slang::syntax::ClassDeclarationSyntax;

    explicit CurrentFileClasses(const slang::syntax::SyntaxTree& tree)
        : sm_(tree.sourceManager()) {
        using namespace slang::syntax;
        struct Collector : SyntaxVisitor<Collector> {
            std::unordered_map<std::string_view, std::vector<const Class*>>& by_name;
            explicit Collector(decltype(by_name) by_name) : by_name(by_name) {}
            void handle(const ClassDeclarationSyntax& node) {
                by_name[node.name.valueText()].push_back(&node);
                visitDefault(node); // nested classes
            }
            void handle(const FunctionDeclarationSyntax&) {} // a body declares no class
        } collector(by_name_);
        tree.root().visit(collector);
    }

    std::vector<const Class*> named(std::string_view name) const {
        const auto it = by_name_.find(name);
        return it == by_name_.end() ? std::vector<const Class*>{} : it->second;
    }

    /// The class @p name around @p offset; the last of that name for a method
    /// written outside its class.
    const Class* enclosing(std::string_view name, size_t offset) const {
        const auto candidates = named(name);
        for (const auto* cls : candidates)
            if (range_contains_offset(cls->sourceRange(), offset))
                return cls;
        return candidates.empty() ? nullptr : candidates.back();
    }

    /// @p found and the bases this file declares for them, each once, bases
    /// first.  Ends on a cycle of bases.  @p elsewhere receives the bases it
    /// does not declare.
    std::vector<const Class*> with_bases(std::vector<const Class*> found,
                                         std::vector<ClassWrittenHere>& elsewhere) const {
        std::unordered_set<const Class*> visited(found.begin(), found.end());
        for (size_t i = 0; i < found.size(); ++i)
            for (const auto* base : bases_of(*found[i], elsewhere))
                if (visited.insert(base).second)
                    found.push_back(base);
        std::reverse(found.begin(), found.end());
        return found;
    }

    /// More than one only for an unqualified name whose scope this file cannot
    /// tell: every class of that name counts.
    std::vector<const Class*> bases_of(const Class& cls,
                                       std::vector<ClassWrittenHere>& elsewhere) const {
        using namespace slang::syntax;
        if (!cls.extendsClause)
            return {};
        const NameSyntax& written = *cls.extendsClause->baseName;
        const auto candidates = named(syntax_scope_base_name(written));
        const auto in_scope = [&](auto&& matches) -> const Class* {
            for (const auto* candidate : candidates)
                if (matches(scope_of(*candidate)))
                    return candidate;
            return nullptr;
        };
        const auto in_unit = [&](std::string_view name) {
            return in_scope([&](const SyntaxNode* s) { return s && scope_name(*s) == name; });
        };
        const auto not_here = [&] {
            const auto loc = cls.name.location();
            const bool at = loc.valid() && !sm_.isMacroLoc(loc);
            elsewhere.push_back({current_ast_decl_text(written), scopes_around(cls),
                                 at ? static_cast<int>(sm_.getLineNumber(loc)) : 0,
                                 at ? static_cast<int>(sm_.getColumnNumber(loc)) - 1 : 0});
        };

        const auto* scoped = written.as_if<ScopedNameSyntax>();
        const bool in_file_scope = scoped && scoped->left->kind == SyntaxKind::UnitScope;
        if (scoped && !in_file_scope) {
            if (const auto* base = in_unit(syntax_scope_base_name(*scoped->left)))
                return {base};
            not_here();
            return {};
        }
        // Outwards, an import of a scope before the scope around it (LRM 26.3).
        // Once a scope may hold the name out of this walk's sight, a class
        // further out is only one candidate.
        bool unsure = false;
        const SyntaxNode* scope = &cls;
        do {
            scope = scope_of(*scope);
            if (in_file_scope && scope)
                continue;
            if (const auto* base = in_scope([&](const SyntaxNode* s) { return s == scope; }))
                return unsure ? candidates : std::vector{base};
            if (!scope)
                break;
            if (const auto* outer = scope->as_if<Class>())
                unsure = unsure || outer->extendsClause; // the outer class may inherit it
            for (const auto& [package, explicit_import] :
                 imports_of(*scope, cls.name, syntax_scope_base_name(written))) {
                if (const auto* base = in_unit(package))
                    return {base};
                if (explicit_import) {
                    not_here();
                    return {};
                }
                unsure = true;
            }
        } while (scope);
        not_here();
        return in_file_scope ? std::vector<const Class*>{} : candidates;
    }

    /// The classes and the package, module or block around @p node, innermost
    /// first.
    static std::vector<std::string> scopes_around(const slang::syntax::SyntaxNode& node) {
        std::vector<std::string> names;
        for (const auto* scope = scope_of(node); scope; scope = scope_of(*scope))
            if (const auto name = scope_name(*scope); !name.empty())
                names.emplace_back(name);
        return names;
    }

  private:
    /// The package, module, generate block or class @p node is declared in,
    /// null at file level.
    static const slang::syntax::SyntaxNode* scope_of(const slang::syntax::SyntaxNode& node) {
        const slang::syntax::SyntaxNode* scope = node.parent;
        while (scope && !scope->as_if<slang::syntax::ModuleDeclarationSyntax>() &&
               !scope->as_if<slang::syntax::GenerateBlockSyntax>() && !scope->as_if<Class>())
            scope = scope->parent;
        return scope;
    }

    /// Empty for a generate block: no name reaches a class in one.
    static std::string_view scope_name(const slang::syntax::SyntaxNode& scope) {
        if (const auto* mod = scope.as_if<slang::syntax::ModuleDeclarationSyntax>())
            return mod->header->name.valueText();
        const auto* cls = scope.as_if<Class>();
        return cls ? cls->name.valueText() : std::string_view{};
    }

    /// The packages the imports of @p scope written before @p before bring
    /// @p name from, an explicit import (true) before a wildcard.
    std::vector<std::pair<std::string_view, bool>>
    imports_of(const slang::syntax::SyntaxNode& scope, const slang::parsing::Token& before,
               std::string_view name) const {
        using namespace slang::syntax;
        std::vector<std::pair<std::string_view, bool>> found;
        const auto add = [&](const PackageImportDeclarationSyntax& import) {
            if (!sm_.isBeforeInCompilationUnit(import.keyword.location(), before.location())
                     .value_or(true))
                return;
            for (const auto* item : import.items) {
                const bool wildcard = item->item.kind == slang::parsing::TokenKind::Star;
                if (wildcard || item->item.valueText() == name)
                    found.emplace_back(item->package.valueText(), !wildcard);
            }
        };
        const auto add_members = [&](const SyntaxList<MemberSyntax>& members) {
            for (const auto* member : members)
                if (const auto* import =
                        member ? member->as_if<PackageImportDeclarationSyntax>() : nullptr)
                    add(*import);
        };
        if (const auto* mod = scope.as_if<ModuleDeclarationSyntax>()) {
            for (const auto* import : mod->header->imports)
                add(*import);
            add_members(mod->members);
        } else if (const auto* block = scope.as_if<GenerateBlockSyntax>()) {
            add_members(block->members);
        }
        std::stable_partition(found.begin(), found.end(),
                              [](const auto& import) { return import.second; });
        return found;
    }

    const slang::SourceManager& sm_;
    std::unordered_map<std::string_view, std::vector<const Class*>> by_name_;
};

/// What the live tree says about a member access on a class.
struct CurrentFileReceiver {
    bool is_class{false};                    // this file declares the receiver's class
    std::vector<ClassWrittenHere> elsewhere; // bases it does not declare
};

static std::vector<lsCompletionItem>
current_file_member_access_items_from_ast(const DocumentState& state, const CompletionContext& ctx,
                                          CurrentFileReceiver& receiver) {
    std::vector<lsCompletionItem> items;
    if (!state.tree || ctx.scope_name.empty())
        return items;
    std::unordered_set<std::string> seen;
    std::string target = ctx.receiver_type.empty() ? current_file_type_of_name_from_ast(state, ctx)
                                                   : completion_base_type_name(ctx.receiver_type);
    // Follow `a.b.c.` one hop at a time: each hop is a field of the type
    // resolved so far.  A hop this file cannot explain clears the target, and
    // the shard layer is asked instead.
    for (const auto& hop : ctx.member_chain) {
        auto next = current_file_field_type_from_ast(
            state, completion_base_type_name(target), hop);
        if (!next) {
            target.clear();
            break;
        }
        target = completion_base_type_name(*next);
    }
    if (auto aliased = current_file_typedef_target_from_ast(state, target, true);
        !aliased.empty())
        target = std::move(aliased);
    if (target.empty())
        return items;
    using namespace slang::syntax;

    const CurrentFileClasses classes(*state.tree);
    std::vector<const ClassDeclarationSyntax*> receivers;
    if (ctx.receiver_is_super && ctx.member_chain.empty()) {
        // The base its `extends` means, which may have the class's own name.
        if (const auto* own = classes.enclosing(
                ctx.current_scope_name, position_to_offset(state.text, ctx.line, ctx.col)))
            receivers = classes.bases_of(*own, receiver.elsewhere);
        receiver.is_class = !receivers.empty();
    } else {
        receivers = classes.named(target);
        receiver.is_class = !receivers.empty();
    }
    for (const auto* cls : classes.with_bases(std::move(receivers), receiver.elsewhere)) {
        for (const auto* item : cls->items) {
            if (const auto* prop = item ? item->as_if<ClassPropertyDeclarationSyntax>() : nullptr) {
                if (const auto* data = prop->declaration->as_if<DataDeclarationSyntax>()) {
                    const auto type = current_ast_decl_text(*data->type);
                    for (const auto* decl : data->declarators) {
                        if (decl)
                            push_unique_item(items, seen, std::string(decl->name.valueText()),
                                             lsCompletionItemKind::Field, type);
                    }
                }
            } else if (const auto* method =
                           item ? item->as_if<ClassMethodDeclarationSyntax>() : nullptr) {
                push_unique_item(items, seen,
                                 completion_ast_text(*method->declaration->prototype->name),
                                 lsCompletionItemKind::Method);
            } else if (const auto* proto =
                           item ? item->as_if<ClassMethodPrototypeSyntax>() : nullptr) {
                // `extern` methods: the body lives outside the class.
                if (proto->prototype && proto->prototype->name)
                    push_unique_item(items, seen,
                                     completion_ast_text(*proto->prototype->name),
                                     lsCompletionItemKind::Method);
            }
        }
    }

    struct OtherVisitor : SyntaxVisitor<OtherVisitor> {
        std::string_view target;
        std::vector<lsCompletionItem>& items;
        std::unordered_set<std::string>& seen;
        OtherVisitor(std::string_view target, std::vector<lsCompletionItem>& items,
                     std::unordered_set<std::string>& seen)
            : target(target), items(items), seen(seen) {}
        void handle(const TypedefDeclarationSyntax& node) {
            if (std::string_view(node.name.valueText()) != target)
                return;
            if (const auto* st = node.type->as_if<StructUnionTypeSyntax>()) {
                for (const auto* member : st->members) {
                    if (!member)
                        continue;
                    const auto type = current_ast_decl_text(*member->type);
                    for (const auto* decl : member->declarators) {
                        if (decl)
                            push_unique_item(items, seen, std::string(decl->name.valueText()),
                                             lsCompletionItemKind::Field, type);
                    }
                }
            }
        }
        void handle(const ModuleDeclarationSyntax& node) {
            if (std::string_view(node.header->name.valueText()) != target)
                return;
            for (const auto* member : node.members) {
                if (const auto* data = member ? member->as_if<DataDeclarationSyntax>() : nullptr) {
                    const auto type = current_ast_decl_text(*data->type);
                    for (const auto* decl : data->declarators) {
                        if (decl)
                            push_unique_item(items, seen, std::string(decl->name.valueText()),
                                             lsCompletionItemKind::Field, type);
                    }
                } else if (const auto* modport =
                               member ? member->as_if<ModportDeclarationSyntax>() : nullptr) {
                    for (const auto* item : modport->items) {
                        if (item)
                            push_unique_item(items, seen, std::string(item->name.valueText()),
                                             lsCompletionItemKind::Interface, "modport");
                    }
                }
            }
            if (node.header->ports) {
                if (const auto* ansi = node.header->ports->as_if<AnsiPortListSyntax>()) {
                    for (const auto* p : ansi->ports) {
                        if (const auto* implicit = p ? p->as_if<ImplicitAnsiPortSyntax>() : nullptr)
                            push_unique_item(items, seen,
                                             std::string(implicit->declarator->name.valueText()),
                                             lsCompletionItemKind::Field);
                    }
                }
            }
        }
    } other(target, items, seen);
    state.tree->root().visit(other);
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
    using namespace slang::syntax;
    struct ImportVisitor : SyntaxVisitor<ImportVisitor> {
        std::unordered_set<std::string>& pkgs;
        std::unordered_set<std::string>& wildcard_pkgs;
        std::unordered_set<std::string>& symbols;
        int cursor_line;
        const slang::SourceManager& sm;
        ImportVisitor(std::unordered_set<std::string>& pkgs,
                      std::unordered_set<std::string>& wildcard_pkgs,
                      std::unordered_set<std::string>& symbols,
                      int cursor_line,
                      const slang::SourceManager& sm)
            : pkgs(pkgs), wildcard_pkgs(wildcard_pkgs), symbols(symbols),
              cursor_line(cursor_line), sm(sm) {}
        void handle(const PackageImportDeclarationSyntax& node) {
            const int import_line =
                node.keyword.location().valid() ? (int)sm.getFileLineNumber(node.keyword.location()) - 1 : 0;
            if (import_line > cursor_line)
                return;
            for (const auto* item : node.items) {
                if (!item)
                    continue;
                const std::string pkg(item->package.valueText());
                pkgs.insert(pkg);
                if (item->item.kind == slang::parsing::TokenKind::Star)
                    wildcard_pkgs.insert(pkg);
                else
                    symbols.insert(std::string(item->item.valueText()));
            }
            visitDefault(node);
        }
    } iv(imported_pkgs, wildcard_pkgs, explicit_symbols, ctx.line, state.tree->sourceManager());
    state.tree->root().visit(iv);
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

// Type of `field_name` as declared on `class_name` or any of its ancestors
// within one shard.  Used when the receiver itself is an inherited field, e.g.
// `seq_item_port` declared by `uvm_driver` and used from a subclass.
static std::optional<std::string> field_type_in_shard_hierarchy(const SyntaxIndex& index,
                                                                std::string class_name,
                                                                const std::string& field_name,
                                                                std::string* declarer) {
    std::unordered_set<std::string> visited;
    while (!class_name.empty() && visited.insert(class_name).second) {
        const auto it = index.class_by_name.find(class_name);
        if (it == index.class_by_name.end() || it->second >= index.classes.size())
            return std::nullopt;
        const auto& cls = index.classes[it->second];
        for (const auto& f : cls.fields) {
            if (f.name == field_name && !f.type.empty()) {
                if (declarer)
                    *declarer = cls.name;
                return f.type;
            }
        }
        class_name = base_class_lookup_name(cls.base_class);
    }
    return std::nullopt;
}

// Type that the typedef `name` aliases, read from one shard.  A class-scoped
// typedef such as `my_item::type_id` lives in a file the editor may never open,
// so the current-file AST pass cannot see it and only the shard knows what it
// names.
static std::string typedef_target_in_shard(const SyntaxIndex& index, const std::string& name) {
    const auto it = index.typedef_by_name.find(name);
    if (it == index.typedef_by_name.end() || it->second >= index.typedefs.size())
        return {};
    return completion_base_type_name(index.typedefs[it->second].resolved);
}

// Same, but for `owner::name`.  `typedef_by_name` holds one entry per bare
// name, so a typedef every class declares — `type_id` above all — resolves
// there to whichever class happened to be indexed first.  The owner-scoped
// table is the only one that can tell them apart.
static std::string scoped_typedef_target_in_shard(const SyntaxIndex& index,
                                                  const std::string& owner,
                                                  const std::string& name) {
    const auto it = index.package_type_by_scoped_name.find(package_scoped_key(owner, name));
    if (it == index.package_type_by_scoped_name.end() || it->second >= index.typedefs.size())
        return {};
    return completion_base_type_name(index.typedefs[it->second].resolved);
}

/// The fields and methods @p cls declares itself; a repeated name is left to
/// dedupe_completion_items().
static void append_class_items(const ClassEntry& cls, std::vector<lsCompletionItem>& items) {
    for (const auto& f : cls.fields) {
        auto item = make_item(f.name, lsCompletionItemKind::Field);
        if (!f.type.empty())
            item.detail = optional<std::string>(f.type);
        items.push_back(std::move(item));
    }
    for (const auto& m : cls.methods) {
        auto item = make_item(m.name, lsCompletionItemKind::Method);
        if (!m.return_type.empty())
            item.detail = optional<std::string>(m.return_type);
        items.push_back(std::move(item));
    }
}

// MemberProvider: fields/methods for class, ports for module/interface.
class MemberProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::MemberAccess && !ctx.scope_name.empty();
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& ctx,
                                           const SyntaxIndex& index,
                                           const CancellationToken& /*tok*/) const override {
        std::vector<lsCompletionItem> items;
        std::string name = ctx.scope_name;

        // `<interface>.<clocking block>`, set by the member-chain walk.
        if (name.find('.') != std::string::npos) {
            for (const auto& v : index.values) {
                if (v.kind != "clockvar" || v.parent_scope != name)
                    continue;
                auto item = make_item(v.name, lsCompletionItemKind::Field);
                item.detail = optional<std::string>(v.type);
                items.push_back(std::move(item));
            }
            return items;
        }

        // Resolve "variable." through the visible variable's declared type.
        // Without this, member access only works for "ClassName." or
        // "ModuleName.", which is rarely what users type in real code.
        if (auto value_type = type_of_value(index, ctx.current_scope_name, name)) {
            const std::string base = completion_base_type_name(*value_type);
            if (!base.empty())
                name = base;
        }

        // Class → fields + methods
        if (const auto it = index.class_by_name.find(name);
            it != index.class_by_name.end()) {
            std::unordered_set<std::string> seen;
            std::unordered_set<std::string> visited_classes;
            std::function<void(const ClassEntry&)> add_class_members = [&](const ClassEntry& cls) {
                if (!visited_classes.insert(cls.name).second)
                    return; // cycle or diamond — stop
                if (!cls.base_class.empty()) {
                    // The clause is stored verbatim, so `extends pkg::base #(8)`
                    // has to be reduced to `base` before it can be looked up.
                    if (const auto base_it =
                            index.class_by_name.find(base_class_lookup_name(cls.base_class));
                        base_it != index.class_by_name.end())
                        add_class_members(index.classes[base_it->second]);
                }
                for (const auto& f : cls.fields) {
                    if (!seen.insert(f.name).second)
                        continue;
                    auto item = make_item(f.name, lsCompletionItemKind::Field);
                    if (!f.type.empty())
                        item.detail = optional<std::string>(f.type);
                    items.push_back(std::move(item));
                }
                for (const auto& m : cls.methods) {
                    if (!seen.insert(m.name).second)
                        continue;
                    auto item = make_item(m.name, lsCompletionItemKind::Method);
                    if (!m.return_type.empty())
                        item.detail = optional<std::string>(m.return_type);
                    items.push_back(std::move(item));
                }
            };
            add_class_members(index.classes[it->second]);
            return items;
        }

        // Module or interface → ports / signals
        if (const auto it = index.module_by_name.find(name);
            it != index.module_by_name.end()) {
            const auto& mod = index.modules[it->second];
            std::unordered_set<std::string> seen;
            for (const auto& p : mod.ports) {
                if (!seen.insert(p.name).second)
                    continue;
                auto item = make_item(p.name, lsCompletionItemKind::Field);
                if (!p.direction.empty() || !p.type.empty())
                    item.detail = optional<std::string>(p.direction + " " + p.type);
                items.push_back(std::move(item));
            }
            for (const auto& v : index.values) {
                if (v.parent_scope != mod.name)
                    continue;
                if (!seen.insert(v.name).second)
                    continue;
                auto item = make_item(v.name, lsCompletionItemKind::Field);
                if (!v.type.empty())
                    item.detail = optional<std::string>(v.type);
                items.push_back(std::move(item));
            }
            for (const auto& mp : mod.modports) {
                if (!seen.insert(mp.name).second)
                    continue;
                auto item = make_item(mp.name, lsCompletionItemKind::Interface);
                item.detail = optional<std::string>("modport");
                items.push_back(std::move(item));
            }
            return items;
        }

        // Typedef resolution:
        //   * typedef struct packed { ... } packet_t;  -> packet_var.<fields>
        //   * typedef some_class alias_t;              -> alias_var.<class members>
        if (const auto it = index.typedef_by_name.find(name);
            it != index.typedef_by_name.end()) {
            const auto& td = index.typedefs[it->second];
            if (td.is_struct) {
                for (const auto& f : td.fields) {
                    auto item = make_item(f.name, lsCompletionItemKind::Field);
                    if (!f.type.empty())
                        item.detail = optional<std::string>(f.type);
                    items.push_back(std::move(item));
                }
                return items;
            }
            if (!td.resolved.empty() && td.resolved != name) {
                CompletionContext inner = ctx;
                // `typedef scoreboard #(item, 8) sb_t;` names class `scoreboard`.
                inner.scope_name = completion_base_type_name(td.resolved);
                // Depth-limit prevents infinite recursion on mutually-aliased typedefs.
                // Keep the counter exception-safe even though completion providers
                // normally return errors as empty lists: a future throwing provider
                // must not leave this thread permanently closer to the recursion
                // limit.  That would make later, unrelated completions silently
                // stop resolving typedef aliases.
                static thread_local int typedef_depth = 0;
                struct TypedefDepthGuard {
                    int& depth;
                    explicit TypedefDepthGuard(int& d) : depth(d) { ++depth; }
                    ~TypedefDepthGuard() { --depth; }
                    TypedefDepthGuard(const TypedefDepthGuard&) = delete;
                    TypedefDepthGuard& operator=(const TypedefDepthGuard&) = delete;
                };
                if (typedef_depth >= 8) return items;
                TypedefDepthGuard guard(typedef_depth);
                return provide(inner, index, CancellationToken{});
            }
        }

        return items; // unresolved — return empty, don't pollute
    }
};

// NamedPortProvider: .portname( ) connections inside module instantiations.
class NamedPortProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::NamedPort;
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& ctx,
                                           const SyntaxIndex& index,
                                           const CancellationToken& /*tok*/) const override {
        if (ctx.scope_name.empty()) return {};
        const auto it = index.module_by_name.find(ctx.scope_name);
        if (it == index.module_by_name.end()) return {};

        const auto& mod = index.modules[it->second];
        std::vector<lsCompletionItem> items;
        items.reserve(mod.ports.size());

        auto make_port_item = [&](const PortEntry& p) {
            lsCompletionItem item;
            item.label = "." + p.name;
            item.filterText = optional<std::string>(p.name);
            item.kind = optional<lsCompletionItemKind>(lsCompletionItemKind::Field);
            item.detail = optional<std::string>(p.direction + " " + p.type);
            // The label keeps the SystemVerilog spelling (".port") for the
            // completion menu, but insertText intentionally omits the leading
            // dot.  The dot is already present in the editor buffer because it
            // is the trigger character.  Supplying only "port(...)" lets
            // clients use their normal word replacement for typed prefixes:
            //
            //     .|   + insert "i_clk(...)" -> .i_clk(...)
            //     .i|  + replace "i"        -> .i_clk(...)
            //
            // Keep this as a snippet so accepting the completion selects the
            // connected signal placeholder.  The Neovim plugin side sets
            // buffer-local 'completeopt' without "popup"/"preview" so moving
            // through the menu does not ask Neovim to Tree-sitter-highlight a
            // synthesized snippet preview.
            const std::string snippet = p.name + "(${1:" + p.name + "})";
            item.insertText = optional<std::string>(snippet);
            item.insertTextFormat =
                optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
            return item;
        };

        for (const auto& p : mod.ports) {
            // Parameter declarations are stored in ModuleEntry::ports for
            // historical index compatibility.  Named-port completion must only
            // offer real ports; otherwise typing `.` in an instantiation mixes
            // `.WIDTH(...)` with `.clk(...)`.
            if (p.direction == "parameter" || p.direction == "localparam")
                continue;
            if (!ctx.connected_ports.count(p.name))
                items.push_back(make_port_item(p));
        }

        return items;
    }
};

// ParameterProvider: .param( ) overrides inside #( ).
class ParameterProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::Parameter;
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& ctx,
                                           const SyntaxIndex& index,
                                           const CancellationToken& /*tok*/) const override {
        if (ctx.scope_name.empty()) return {};
        const auto it = index.module_by_name.find(ctx.scope_name);
        if (it == index.module_by_name.end()) return {};

        const auto& mod = index.modules[it->second];
        std::vector<lsCompletionItem> items;
        for (const auto& p : mod.ports) {
            // Parameter completion is the mirror image of named-port
            // completion: only parameter/localparam declarations from #( ... )
            // should be suggested here, never ordinary I/O ports.
            if (p.direction != "parameter" && p.direction != "localparam")
                continue;
            if (ctx.connected_ports.count(p.name)) continue;
            lsCompletionItem item;
            item.label = "." + p.name;
            item.filterText = optional<std::string>(p.name);
            item.kind = optional<lsCompletionItemKind>(lsCompletionItemKind::Constant);
            {
                std::string detail = p.type;
                if (!p.default_value.empty())
                    detail += (detail.empty() ? "" : " ") + std::string("= ") + p.default_value;
                if (!detail.empty())
                    item.detail = optional<std::string>(std::move(detail));
            }
            // See NamedPortProvider above: the trigger '.' already exists in
            // the buffer, so insert only the parameter call snippet.
            const std::string snippet = p.name + "(${1:})";
            item.insertText = optional<std::string>(snippet);
            item.insertTextFormat =
                optional<lsInsertTextFormat>(lsInsertTextFormat::Snippet);
            items.push_back(std::move(item));
        }
        return items;
    }
};

// PackageScopeProvider: symbols visible via pkg:: and static class scope.
class PackageScopeProvider : public CompletionProvider {
  public:
    bool accepts(const CompletionContext& ctx) const override {
        return ctx.kind == CompletionContextKind::PackageScope && !ctx.scope_name.empty();
    }

    std::vector<lsCompletionItem> provide(const CompletionContext& ctx,
                                           const SyntaxIndex& index,
                                           const CancellationToken& /*tok*/) const override {
        std::vector<lsCompletionItem> items;
        std::unordered_set<std::string> seen;

        auto add_item = [&](std::string_view label, lsCompletionItemKind kind) {
            if (label.empty())
                return;
            std::string key(label);
            if (!seen.insert(key).second)
                return;
            items.push_back(make_item(key, kind));
        };

        // Package scope: uvm_pkg::, my_pkg::, ...
        //
        // Package symbols are collected while building SyntaxIndex.  Their
        // detailed kind can be recovered from the global class/typedef/value
        // tables, but returning Value is still safe when the detailed table
        // does not have a match (for example for declarations represented
        // differently by slang).
        if (const auto it = index.package_symbols.find(ctx.scope_name);
            it != index.package_symbols.end()) {
            for (const auto& sym : it->second) {
                lsCompletionItemKind kind = lsCompletionItemKind::Value;
                if (index.class_by_name.count(sym))
                    kind = lsCompletionItemKind::Class;
                else if (index.typedef_by_name.count(sym))
                    kind = lsCompletionItemKind::TypeParameter;
                else {
                    for (const auto& v : index.values) {
                        if (v.name == sym && v.parent_scope == ctx.scope_name) {
                            kind = (v.kind == "function") ? lsCompletionItemKind::Function
                                                           : lsCompletionItemKind::Variable;
                            break;
                        }
                    }
                }
                add_item(sym, kind);
            }
        }

        // Package-membership recovery for include-heavy packages.
        //
        // Libraries such as UVM build package bodies by `include`-ing many
        // files. SyntaxIndex records package membership while walking the
        // package SyntaxTree, so this recovery remains package-filtered instead
        // of falling back to every global class/typedef in the design.
        if (index.package_names.count(ctx.scope_name)) {
            for (const auto& c : index.classes) {
                if (c.parent_scope == ctx.scope_name)
                    add_item(c.name, lsCompletionItemKind::Class);
            }
            for (const auto& t : index.typedefs) {
                if (t.parent_scope != ctx.scope_name)
                    continue;
                add_item(t.name, t.is_enum ? lsCompletionItemKind::Enum
                                            : lsCompletionItemKind::TypeParameter);
                if (t.is_enum) {
                    for (const auto& em : t.enum_members)
                        add_item(em.name, lsCompletionItemKind::EnumMember);
                }
            }
            for (const auto& v : index.values) {
                if (v.parent_scope != ctx.scope_name)
                    continue;
                const auto kind = (v.kind == "function") ? lsCompletionItemKind::Function
                                                          : lsCompletionItemKind::Variable;
                add_item(v.name, kind);
            }
            if (!items.empty())
                return items;
        }

        // Static class scope: uvm_config_db#(uvm_object)::, my_class::, ...
        //
        // Completion context detection normalizes parameterized class names to
        // their base declaration name, so `uvm_config_db#(T)::` and
        // `uvm_config_db::` both look up ClassEntry("uvm_config_db").  We offer
        // methods first because the main use case is static API calls such as
        // get/set; fields are also included for completeness and for ordinary
        // user-defined classes.
        if (const auto cit = index.class_by_name.find(ctx.scope_name);
            cit != index.class_by_name.end()) {
            const auto& cls = index.classes[cit->second];
            for (const auto& method : cls.methods) {
                auto item = make_item(method.name, method.is_task ? lsCompletionItemKind::Method
                                                                  : lsCompletionItemKind::Function);
                if (!method.return_type.empty())
                    item.detail = optional<std::string>(method.return_type);
                items.push_back(std::move(item));
            }
            for (const auto& field : cls.fields) {
                auto item = make_item(field.name, lsCompletionItemKind::Field);
                if (!field.type.empty())
                    item.detail = optional<std::string>(field.type);
                items.push_back(std::move(item));
            }
            // A typedef declared in a class body is reached through `::` just
            // like a static method.  UVM's factory macros make `type_id` the
            // most-typed member of the lot, so omitting nested types drops it
            // from every registered class.
            for (const auto& td : index.typedefs) {
                if (td.parent_scope != cls.name)
                    continue;
                auto item = make_item(td.name, td.is_enum ? lsCompletionItemKind::Enum
                                                          : lsCompletionItemKind::TypeParameter);
                if (!td.resolved.empty())
                    item.detail = optional<std::string>(td.resolved);
                items.push_back(std::move(item));
            }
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

/// Class @p name as a request sees it: the live buffer first (newer than any
/// shard), then the published snapshot ranked by proximity, then the open
/// buffers the snapshot has not caught up with.
static const ClassEntry* find_class_for_request(const std::string& name, const SyntaxIndex& here,
                                                const ProjectIndexSnapshot* snapshot,
                                                std::string_view from_path,
                                                const std::vector<OpenIndexShard>& opened) {
    // A package_scoped_key() name (`pa\nbase_c`) reads the package's table.
    const auto table_of = [&](const SyntaxIndex& index) -> const auto& {
        return name.find('\n') != std::string::npos ? index.package_class_by_scoped_name
                                                    : index.class_by_name;
    };
    const auto in = [&](const SyntaxIndex& index) -> const ClassEntry* {
        const auto& table = table_of(index);
        const auto it = table.find(name);
        return it != table.end() && it->second < index.classes.size()
                   ? &index.classes[it->second]
                   : nullptr;
    };
    if (name.empty())
        return nullptr;
    if (const auto* cls = in(here))
        return cls;
    if (const auto* cls = snapshot ? snapshot->find_class(name, from_path) : nullptr)
        return cls;
    for (const auto& shard : opened)
        if (const auto* cls = shard.index ? in(*shard.index) : nullptr)
            return cls;
    return nullptr;
}

/// Specialization typedef @p name as a request sees it, in the order
/// find_class_for_request() asks.
static const TypedefEntry* find_specialization_for_request(
    const std::string& name, const SyntaxIndex& here, const ProjectIndexSnapshot* snapshot,
    std::string_view from_path, const std::vector<OpenIndexShard>& opened) {
    const auto in = [&](const SyntaxIndex& index) -> const TypedefEntry* {
        const auto& table = name.find('\n') != std::string::npos
                                ? index.package_type_by_scoped_name
                                : index.typedef_by_name;
        const auto it = table.find(name);
        return it != table.end() && it->second < index.typedefs.size() &&
                       is_specialization_typedef(index, index.typedefs[it->second])
                   ? &index.typedefs[it->second]
                   : nullptr;
    };
    if (name.empty())
        return nullptr;
    if (const auto* td = in(here))
        return td;
    if (const auto* td = snapshot ? snapshot->find_specialization(name, from_path) : nullptr)
        return td;
    for (const auto& shard : opened)
        if (const auto* td = shard.index ? in(*shard.index) : nullptr)
            return td;
    return nullptr;
}

/// The arguments of the `#(...)` in type text @p text (`drv_base #(item_c)`,
/// `X #(.REQ(a), .RSP(b))`), in order.  An empty positional argument keeps its
/// place with an empty value.
static std::vector<ClassParamEntry> type_arguments_of(std::string_view text) {
    std::vector<ClassParamEntry> args;
    const size_t open = text.find("#(");
    if (open == std::string_view::npos)
        return args;
    const auto push = [&](std::string_view arg) {
        std::string value = trim_copy(std::string(arg));
        std::string name;
        if (!value.empty() && value.front() == '.') {
            const size_t paren = value.find('(');
            const size_t close = value.rfind(')');
            if (paren == std::string::npos || close == std::string::npos || close < paren)
                return;
            name = trim_copy(value.substr(1, paren - 1));
            value = trim_copy(value.substr(paren + 1, close - paren - 1));
        }
        args.push_back({std::move(name), std::move(value)});
    };
    int depth = 0;
    size_t start = open + 2;
    for (size_t i = open + 1; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '(' || c == '[' || c == '{') {
            ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
            if (--depth == 0) {
                push(text.substr(start, i - start));
                break;
            }
        } else if (c == ',' && depth == 1) {
            push(text.substr(start, i - start));
            start = i + 1;
        }
    }
    if (args.size() == 1 && args.front().name.empty() && args.front().value.empty())
        args.clear(); // `#()`
    return args;
}

/// Type parameter name -> the type it stands for, in one class.
using TypeBindings = std::vector<ClassParamEntry>;

/// @p text with a parameter @p bindings knows replaced by what it stands for;
/// its bare type name otherwise.
static std::string substitute_type(const TypeBindings& bindings, const std::string& text) {
    std::string name = completion_base_type_name(text);
    for (const auto& b : bindings)
        if (b.name == name)
            return b.value;
    return name;
}

/// @p cls's parameters given the arguments @p args, which are written where
/// @p outer binds names.  A parameter no argument sets takes its default,
/// which is written in @p cls and may name an earlier parameter
/// (`type RSP = REQ`).
static TypeBindings bind_class_parameters(const ClassEntry& cls,
                                          const std::vector<ClassParamEntry>& args,
                                          const TypeBindings& outer) {
    TypeBindings bound;
    bound.reserve(cls.params.size());
    for (size_t i = 0; i < cls.params.size(); ++i) {
        const auto& param = cls.params[i];
        const ClassParamEntry* arg = nullptr;
        for (size_t a = 0; a < args.size() && !arg; ++a)
            if (args[a].name.empty() ? a == i : args[a].name == param.name)
                arg = &args[a];
        std::string value = arg && !arg->value.empty() ? substitute_type(outer, arg->value)
                                                       : substitute_type(bound, param.value);
        if (!value.empty())
            bound.push_back({param.name, std::move(value)});
    }
    return bound;
}

/// How a request finds a class, or a specialization typedef, by name.
struct TypeLookup {
    std::function<const ClassEntry*(const std::string&)> class_named;
    std::function<const TypedefEntry*(const std::string&)> specialization_named;
};

/// The class type text @p written (`drv_base #(x)`, `pa::base_t`) names --
/// through a specialization typedef if it is one, whose arguments then land in
/// @p args and @p through_typedef is set.  A package-qualified name is looked
/// up in that package first; only when it finds nothing there is the bare name
/// ranked by proximity.
static const ClassEntry* class_or_specialization(const std::string& written,
                                                 const TypeLookup& lookup,
                                                 std::vector<ClassParamEntry>* args,
                                                 bool* through_typedef = nullptr) {
    const auto class_written = [&](const std::string& text) -> const ClassEntry* {
        if (const std::string scoped = package_scoped_name(text); !scoped.empty())
            if (const auto* cls = lookup.class_named(scoped))
                return cls;
        return lookup.class_named(base_class_lookup_name(text));
    };
    for (const std::string& key : {package_scoped_name(written), base_class_lookup_name(written)}) {
        if (key.empty())
            continue;
        if (const auto* cls = lookup.class_named(key))
            return cls;
        if (const auto* td = lookup.specialization_named(key)) {
            if (args)
                *args = type_arguments_of(td->resolved);
            if (through_typedef)
                *through_typedef = true;
            return class_written(td->resolved);
        }
    }
    return nullptr;
}

/// A bare identifier in a method of @p class_name: what the class declares and
/// inherits, filtered by the typed prefix.  @p depth receives each offered
/// name's distance from the class (0 = its own); a name already in it is
/// declared nearer and is skipped.  An `extends` may name a specialization
/// typedef (`typedef drv_base #(item_c) base_t;`), package-qualified or not.
///
/// Levels the live buffer declares are read from it on every keystroke; from
/// the first level it does not, the published snapshot answers the rest of the
/// chain from its per-snapshot cache.
static void append_class_member_items(const std::string& class_name, const CompletionContext& ctx,
                                      const SyntaxIndex& here, const ProjectIndexSnapshot* snapshot,
                                      std::string_view from_path,
                                      const std::vector<OpenIndexShard>& opened,
                                      std::vector<lsCompletionItem>& items,
                                      std::unordered_map<std::string, int>& depth) {
    const auto add = [&](const std::string& name, const std::string& detail, bool is_method,
                         int level) {
        if (!ctx.prefix.empty() && prefix_score(name, ctx.prefix) == 0)
            return;
        if (!depth.try_emplace(name, level).second)
            return;
        auto item = make_item(name, is_method ? lsCompletionItemKind::Method
                                              : lsCompletionItemKind::Field);
        if (!detail.empty())
            item.detail = optional<std::string>(detail);
        items.push_back(std::move(item));
    };
    const auto lookup_in = [&](const ProjectIndexSnapshot* snap,
                               const std::vector<OpenIndexShard>& shards) {
        return TypeLookup{[&, snap](const std::string& name) {
                              return find_class_for_request(name, here, snap, from_path, shards);
                          },
                          [&, snap](const std::string& name) {
                              return find_specialization_for_request(name, here, snap, from_path,
                                                                     shards);
                          }};
    };
    const std::vector<OpenIndexShard> no_shards;
    const TypeLookup here_only = lookup_in(nullptr, no_shards);
    const TypeLookup everywhere = lookup_in(snapshot, opened);
    constexpr int kMaxLevels = 16; // the member-access climb's limit
    std::unordered_set<const ClassEntry*> visited;
    std::string name = class_name;
    for (int level = 0; level <= kMaxLevels && !name.empty(); ++level) {
        const ClassEntry* cls = class_or_specialization(name, here_only, nullptr);
        if (!cls && level > 0 && snapshot && snapshot->find_class_written(name, from_path)) {
            for (const auto& m : *snapshot->inherited_members(name, from_path))
                add(m.name, m.detail, m.is_method, level - 1 + m.depth);
            return;
        }
        if (!cls)
            cls = class_or_specialization(name, everywhere, nullptr);
        if (!cls || !visited.insert(cls).second)
            return;
        for (const auto& f : cls->fields)
            add(f.name, f.type, false, level);
        for (const auto& m : cls->methods)
            add(m.name, m.return_type, true, level);
        name = cls->base_class;
    }
}

/// What the type parameter @p type of class @p declarer stands for in an
/// object of class @p start specialized by @p start_args (a handle's
/// `drv_base #(item_c) h;`, or none).
///
/// `class bus_driver extends dv_base_driver #(bus_item)` with
/// `class dv_base_driver #(type ITEM_T) extends uvm_driver #(ITEM_T)` inherits
/// uvm_driver's `REQ req;`, and REQ is bus_item there.  Each `extends X #(...)`
/// step maps its arguments, by position or name and written in the subclass's
/// scope, to X's parameters; a parameter no argument sets takes its default.
/// An `extends` may name a specialization typedef.  At most kMaxSteps steps,
/// each one lookup.  @p type itself when it is no parameter.
///
/// A chain cut before @p declarer answers empty: an argument in it may have set
/// the parameter, and the default would offer the wrong members.  A base no
/// lookup finds (a class-scoped typedef) counts as such an argument.  Only a
/// chain cut for depth with no argument at all falls back to @p declarer's
/// default.
static std::string resolve_type_parameter(const std::string& type, const ClassEntry* start,
                                          const std::vector<ClassParamEntry>& start_args,
                                          const std::string& declarer, const TypeLookup& lookup) {
    constexpr int kMaxSteps = 8;
    if (!start || type.empty())
        return type;
    bool any_argument = !start_args.empty();
    TypeBindings bindings = bind_class_parameters(*start, start_args, {});
    const ClassEntry* cls = start;
    for (int step = 0; cls && cls->name != declarer; ++step) {
        std::vector<ClassParamEntry> args = cls->base_args;
        bool through_typedef = false;
        const ClassEntry* base =
            step < kMaxSteps && !cls->base_class.empty()
                ? class_or_specialization(cls->base_class, lookup, &args, &through_typedef)
                : nullptr;
        // A base no lookup finds may hide arguments (a class-scoped typedef).
        any_argument = any_argument || !args.empty() || (!base && step < kMaxSteps);
        if (!base) {
            cls = nullptr;
            break;
        }
        // A typedef's arguments are written where it is declared.
        bindings = bind_class_parameters(*base, args, through_typedef ? TypeBindings{} : bindings);
        cls = base;
    }
    if (!cls) {
        if (any_argument)
            return {};
        const auto* own = lookup.class_named(declarer);
        return own ? substitute_type(bind_class_parameters(*own, {}, {}), type) : type;
    }
    return substitute_type(bindings, type);
}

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
    providers_.push_back(std::make_unique<MemberProvider>());
    providers_.push_back(std::make_unique<NamedPortProvider>());
    providers_.push_back(std::make_unique<ParameterProvider>());
    providers_.push_back(std::make_unique<PackageScopeProvider>());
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
    case CompletionContextKind::NamedPort:
    case CompletionContextKind::Parameter:
        // The instantiated module is often in another RTL file from the .f
        // list, so named-port / parameter completion needs the project module
        // table.  This is a narrow context, unlike generic identifier
        // completion while typing ordinary expressions.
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
    if (state.tree)
        ctx.expected_type = infer_assignment_lhs_type_from_syntax(*state.tree, pos, index,
                                                                  ctx.current_scope_name);
    // pos now at start of prefix

    if (pos == 0) {
        ctx.kind = CompletionContextKind::Identifier;
        return ctx;
    }

    // Step 2: examine the syntax immediately before the prefix.

    // --- foo.bar | or foo.| -----------------------------------------------
    if (state.tree) {
        auto dot_ctx = syntax_dot_context_before_cursor(*state.tree, pos);
        if (dot_ctx) {
            const size_t dot_offset = dot_ctx->dot_offset;
            // `this.cfg.` / `super.cfg.`: the handle, then its hops.
            if (dot_ctx->base_name == "this" || dot_ctx->base_name == "super") {
                dot_ctx->base_handle = dot_ctx->base_name == "this"
                                           ? slang::syntax::SyntaxKind::ThisHandle
                                           : slang::syntax::SyntaxKind::SuperHandle;
                dot_ctx->base_name.clear();
            }
            if (!dot_ctx->base_name.empty()) {
                // identifier.prefix → MemberAccess
                ctx.kind = CompletionContextKind::MemberAccess;
                ctx.scope_name = std::move(dot_ctx->base_name);
                ctx.member_chain = std::move(dot_ctx->member_chain);
                return ctx;
            }

            // this.prefix / super.prefix → MemberAccess on a type we already
            // know.  `this` is the enclosing class; `super` is deliberately its
            // base, so that a member the current class overrides still resolves
            // to the base declaration the user asked for by writing `super`.
            if (dot_ctx->base_handle == slang::syntax::SyntaxKind::ThisHandle ||
                dot_ctx->base_handle == slang::syntax::SyntaxKind::SuperHandle) {
                std::string type = ctx.current_scope_name;
                std::string written = type;
                ctx.receiver_is_super =
                    dot_ctx->base_handle == slang::syntax::SyntaxKind::SuperHandle;
                if (ctx.receiver_is_super && !type.empty()) {
                    auto base = current_file_class_base(state, type, offset);
                    type = std::move(base.base);
                    written = std::move(base.written);
                }
                // Empty for `super.` in a class with no base: nothing to offer.
                ctx.kind = CompletionContextKind::MemberAccess;
                ctx.scope_name = std::move(type);
                ctx.receiver_type = std::move(written);
                ctx.member_chain = std::move(dot_ctx->member_chain);
                return ctx;
            }

            // bare '.' (no preceding identifier) → NamedPort or Parameter.
            // This is recovered from slang hierarchy-instantiation nodes and
            // named connection/parameter nodes, not from a backward source
            // scanner.  If the partial edit is too incomplete for slang to put
            // the dot under an instantiation, we leave it as ordinary
            // identifier completion instead of guessing from raw text.
            if (auto named_arg_ctx = syntax_named_argument_context_at_dot(*state.tree,
                                                                          dot_offset)) {
                ctx.kind = named_arg_ctx->kind;
                ctx.scope_name = std::move(named_arg_ctx->scope_name);
                ctx.connected_ports = std::move(named_arg_ctx->connected_names);
                return ctx;
            }
        }
    }

    // Step 3: examine the character(s) just before the prefix for contexts
    // that do not yet have a robust SyntaxTree recovery path.
    const char c1 = text[pos - 1];

    // If the edit is malformed enough that slang does not surface the typed
    // dot as a Dot token, we can still use the editor trigger location together
    // with SyntaxTree hierarchy-instantiation nodes to classify named
    // port/parameter completion.  This intentionally does not scan backward for
    // module names or previous `.foo(` text; the surrounding instance and used
    // connections still come from SyntaxTree nodes/tokens.
    if (c1 == '.' && state.tree) {
        if (auto named_arg_ctx = syntax_named_argument_context_at_dot(*state.tree, pos - 1)) {
            ctx.kind = named_arg_ctx->kind;
            ctx.scope_name = std::move(named_arg_ctx->scope_name);
            ctx.connected_ports = std::move(named_arg_ctx->connected_names);
            return ctx;
        }
    }

    // --- pkg::sym | / class#(...)::sym | ---------------------------------
    //
    // Scope completion is intentionally SyntaxTree-driven.  The raw text has
    // already been used only to peel off the typed completion prefix; from this
    // point on the `::` operator and its left-hand scope are found from slang
    // tokens / NameSyntax nodes.  If slang cannot parse a scope operator at
    // this edit snapshot, we do not fall back to a backward source scanner.
    if (state.tree) {
        ctx.scope_name =
            syntax_scope_base_before_double_colon(*state.tree, pos).value_or(std::string{});
        if (ctx.scope_name.empty())
            ctx.scope_name = text_scope_base_before_double_colon(text, pos).value_or(std::string{});
        if (!ctx.scope_name.empty()) {
            ctx.kind = CompletionContextKind::PackageScope;
            ctx.scope_qualifier = text_scope_qualifier_before_double_colon(text, pos);
            return ctx;
        }
    } else {
        ctx.scope_name = text_scope_base_before_double_colon(text, pos).value_or(std::string{});
        if (!ctx.scope_name.empty()) {
            ctx.kind = CompletionContextKind::PackageScope;
            ctx.scope_qualifier = text_scope_qualifier_before_double_colon(text, pos);
            return ctx;
        }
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
                                           const DocumentState& state,
                                           const Analyzer& analyzer,
                                           const CancellationToken& tok,
                                           const DesignConfig& design) const {
    CompletionList result;
    result.isIncomplete = false;

    const int line = params.position.line;
    const int col  = params.position.character;
    SyntaxIndex context_index;

    CompletionContext ctx;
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
        ctx = detect_context(state, line, col, context_index);
    } catch (...) {
        ctx.kind = CompletionContextKind::Identifier;
    }
    // A path, not a symbol: nothing below applies, and none of it should run.
    if (ctx.kind == CompletionContextKind::IncludeFile) {
        result.items = include_file_items(state, ctx, analyzer, design, tok);
        return result;
    }
    // Imports and macros do come from the current file's cached dynamic index:
    // they gate which package members are offered, and reading them costs one
    // vector copy rather than a scan.  They describe the current file only --
    // an import written in another buffer must not make its package visible
    // here -- while the values they gate come from the other buffers' shards.
    const SyntaxIndex& current_file_index = get_dynamic_index(state);
    for (const auto& mac : current_file_index.macros)
        ctx.visible_macros.insert(mac.name);
    ctx.visible_imports = current_file_index.imports;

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
    // A second name the shard layer should also be asked about, when the typed
    // scope only aliases the type that actually owns the members.
    std::string aliased_scope_name;
    // Inside a class method: each offered name's distance from that class.
    std::unordered_map<std::string, int> member_depth;
    CurrentFileReceiver receiver;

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
        if (&parsed != &state)
            ctx.current_scope_name = infer_current_scope(
                parsed, context_index, position_to_offset(parsed.text, line, col), line);
        auto items = current_file_identifier_items_from_ast(parsed, ctx);
        auto macros = current_file_macro_items_from_ast(state, true);
        if (!ctx.current_scope_name.empty()) {
            const auto snapshot = analyzer.project_index_snapshot();
            // The previous parse's own index is built once per parse, a full
            // pass over the file: ask the published shards first, which carry
            // this file's classes as of its last publish when it is listed.
            const SyntaxIndex* here = &current_file_index;
            if (&parsed != &state &&
                !find_class_for_request(ctx.current_scope_name, *here, snapshot.get(),
                                        state.normalized_path, *opened_shards))
                here = &get_dynamic_index(parsed);
            if (find_class_for_request(ctx.current_scope_name, *here, snapshot.get(),
                                       state.normalized_path, *opened_shards)) {
                for (const auto& item : items)
                    member_depth.emplace(item.label, 0);
                append_class_member_items(ctx.current_scope_name, ctx, *here, snapshot.get(),
                                          state.normalized_path, *opened_shards, items,
                                          member_depth);
            }
        }
        all_items.insert(all_items.end(), std::make_move_iterator(items.begin()),
                         std::make_move_iterator(items.end()));
        all_items.insert(all_items.end(), std::make_move_iterator(macros.begin()),
                         std::make_move_iterator(macros.end()));
        append_current_file_imported_package_items(state, ctx, all_items);
        break;
    }
    case CompletionContextKind::MemberAccess: {
        auto items = current_file_member_access_items_from_ast(state, ctx, receiver);
        all_items.insert(all_items.end(), std::make_move_iterator(items.begin()),
                         std::make_move_iterator(items.end()));
        break;
    }
    case CompletionContextKind::NamedPort:
    case CompletionContextKind::Parameter: {
        auto items = current_file_named_argument_items_from_ast(state, ctx);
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
    case CompletionContextKind::PackageScope: {
        auto items = current_file_package_scope_items_from_ast(state, ctx.scope_name);
        if (items.empty()) {
            // `my_item::type_id::` — the scope is a typedef, so the members
            // being asked for belong to the type it names.
            const auto target = current_file_typedef_target_from_ast(state, ctx.scope_name);
            if (!target.empty() && target != ctx.scope_name) {
                aliased_scope_name = target;
                items = current_file_package_scope_items_from_ast(state, target);
            }
        }
        if (aliased_scope_name.empty()) {
            // The typedef itself may be declared in a file that is never
            // opened, leaving the shard as the only place that knows the type
            // it names.  Try the qualifier-scoped table across every shard
            // first; the bare-name table cannot distinguish two classes that
            // declare the same typedef name, so it is only a last resort.
            auto scan_shards = [&](auto&& lookup) {
                for (const auto& shard : *opened_shards) {
                    if (!shard.index)
                        continue;
                    aliased_scope_name = lookup(*shard.index);
                    if (!aliased_scope_name.empty())
                        return;
                }
                for (const auto* shard : project_shards) {
                    if (!shard)
                        continue;
                    aliased_scope_name = lookup(*shard);
                    if (!aliased_scope_name.empty())
                        return;
                }
            };

            if (!ctx.scope_qualifier.empty())
                scan_shards([&](const SyntaxIndex& index) {
                    return scoped_typedef_target_in_shard(index, ctx.scope_qualifier,
                                                          ctx.scope_name);
                });
            if (aliased_scope_name.empty())
                scan_shards([&](const SyntaxIndex& index) {
                    return typedef_target_in_shard(index, ctx.scope_name);
                });
            if (aliased_scope_name == ctx.scope_name)
                aliased_scope_name.clear();
        }
        all_items.insert(all_items.end(), std::make_move_iterator(items.begin()),
                         std::make_move_iterator(items.end()));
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
        CompletionContext indexed_ctx = ctx;
        std::vector<std::string> inherited_scopes;
        // The receiver's class and its bases as far as another file declares
        // them, each the declaration meant.
        std::vector<const ClassEntry*> followed;
        bool all_bases_found = true;
        std::optional<ClassFinder> classes; // owns what `followed` points into
        if (ctx.kind == CompletionContextKind::MemberAccess && !ctx.scope_name.empty()) {
            // Member access is inherently layered:
            //
            //   current/open layer:  my_handle is declared as some_pkg::my_class
            //   open/project shard:  my_class members are indexed in another file
            //
            // A flat merged index used to make type_of_value(current variable)
            // and class_by_name(other-file class) visible to the same provider
            // invocation.  Now that open/project shards remain separate,
            // resolve the receiver's type once from the current/open layer and
            // ask each shard for members of that type.  This keeps the
            // no-flat-merge rule without losing the common
            // "variable_of_other_file_class." completion case.
            // A `this` / `super` receiver already carries its type: there is no
            // variable of that name to look up, and asking for one would search
            // for a declaration named after the class itself.
            std::optional<std::string> value_type;
            std::string declared_text; // the receiver's, with its `#(...)`
            std::vector<ClassParamEntry> value_args; // value_type's `#(...)`
            if (!ctx.receiver_type.empty()) {
                value_type = ctx.receiver_type;
            } else {
                // didChange no longer stores current-file declarations in the
                // index, so a receiver declared in the buffer being edited is
                // only visible in its AST — check that first.  Asking the
                // merged index before the AST let its unscoped fallback match
                // a same-named symbol declared in an unrelated file (e.g. two
                // modules that both happen to have a port named `reg2hw`) win
                // over the receiver's real type in this file.
                const std::string ast_type =
                    current_file_type_of_name_from_ast(state, ctx, &declared_text);
                if (!ast_type.empty() && ast_type != ctx.scope_name)
                    value_type = ast_type;
            }
            if (!value_type)
                value_type = type_of_value(completion_index, ctx.current_scope_name,
                                           ctx.scope_name);
            if (!value_type) {
                for (const auto& shard : *opened_shards) {
                    if (!shard.index)
                        continue;
                    value_type = type_of_value(*shard.index, ctx.current_scope_name,
                                               ctx.scope_name);
                    if (value_type)
                        break;
                }
            }
            if (value_type)
                value_args =
                    type_arguments_of(declared_text.empty() ? *value_type : declared_text);
            classes.emplace(state, project_index, opened_shards);
            // The scopes around the cursor, for a type name written there.
            std::vector<std::string> scopes;
            if (!ctx.current_scope_name.empty()) {
                scopes.push_back(ctx.current_scope_name);
                if (state.tree)
                    if (const auto* own = CurrentFileClasses(*state.tree)
                                              .enclosing(ctx.current_scope_name,
                                                         position_to_offset(state.text, line, col)))
                        for (auto& name : CurrentFileClasses::scopes_around(*own))
                            scopes.push_back(std::move(name));
            }
            // The class whose body the type in hand is written in, null for the
            // cursor's own scope.
            const ClassEntry* written_in = nullptr;
            const auto class_of = [&](const std::string& type) {
                return written_in ? classes->in_class(type, *written_in)
                                  : classes->at(type, scopes, line + 1, col);
            };
            // Field @p field of @p cls or of a class it inherits.
            const auto field_of = [&](const ClassEntry* cls, const std::string& field)
                -> std::pair<const ClassEntry*, const FieldEntry*> {
                if (cls)
                    for (const auto* level : classes->with_bases(*cls))
                        for (const auto& f : level->fields)
                            if (f.name == field && !f.type.empty())
                                return {level, &f};
                return {};
            };
            // `class bus_driver extends uvm_driver #(bus_item)`: an inherited
            // `REQ req;` is a bus_item here (resolve_type_parameter()).
            const TypeLookup lookup{
                [&](const std::string& name) {
                    return find_class_for_request(name, current_file_index, project_index.get(),
                                                  state.normalized_path, *opened_shards);
                },
                [&](const std::string& name) {
                    return find_specialization_for_request(name, current_file_index,
                                                           project_index.get(),
                                                           state.normalized_path, *opened_shards);
                }};
            // Field @p field of the class @p name names (as written, so `pa::`
            // picks the package) or of a class it inherits, across files, one
            // lookup per level; @p declarer receives the class declaring it.
            const auto inherited_field = [&](std::string name, const std::string& field,
                                             std::string& declarer) -> std::optional<std::string> {
                std::unordered_set<std::string> visited;
                for (int level = 0; level < 16 && !name.empty() && visited.insert(name).second;
                     ++level) {
                    const auto* cls = class_or_specialization(name, lookup, nullptr);
                    if (!cls)
                        break;
                    for (const auto& f : cls->fields)
                        if (f.name == field && !f.type.empty()) {
                            declarer = cls->name;
                            return f.type;
                        }
                    name = cls->base_class;
                }
                return std::nullopt;
            };
            // @p type, declared by @p declarer, as a member of the enclosing
            // class; value_args follow when it is no parameter.
            const auto bind_parameter = [&](const std::string& type, const std::string& declarer) {
                const auto* owner = lookup.class_named(ctx.current_scope_name);
                const std::string name = completion_base_type_name(type);
                value_args.clear();
                if (!owner || name.empty() || lookup.class_named(name)) {
                    value_args = type_arguments_of(type);
                    return type;
                }
                return resolve_type_parameter(name, owner, {},
                                              declarer.empty() ? owner->name : declarer, lookup);
            };
            if (!value_type && !ctx.current_scope_name.empty()) {
                // The receiver can also be a field the enclosing class only
                // inherits, so its declaration is in whichever shard holds the
                // base class.
                const std::string base =
                    current_file_unresolved_base_class(state, ctx.current_scope_name);
                std::string declarer;
                const auto [level, inherited] =
                    field_of(class_of(ctx.current_scope_name), ctx.scope_name);
                if (inherited) {
                    value_type = inherited->type;
                    declarer = level->name;
                } else if (!base.empty()) {
                    // From the enclosing class's `extends` as written: a
                    // package qualifier there picks the base.
                    const auto* own = lookup.class_named(ctx.current_scope_name);
                    value_type = own ? inherited_field(own->base_class, ctx.scope_name, declarer)
                                     : inherited_field(base, ctx.scope_name, declarer);
                    for (const auto& shard : *opened_shards) {
                        if (value_type)
                            break;
                        if (shard.index)
                            value_type = field_type_in_shard_hierarchy(*shard.index, base,
                                                                       ctx.scope_name, &declarer);
                    }
                    for (const auto* shard : project_shards) {
                        if (value_type)
                            break;
                        if (shard)
                            value_type = field_type_in_shard_hierarchy(*shard, base,
                                                                       ctx.scope_name, &declarer);
                    }
                }
                if (value_type) {
                    auto bound = bind_parameter(*value_type, declarer);
                    if (completion_base_type_name(bound) == completion_base_type_name(*value_type))
                        written_in = level;
                    value_type = std::move(bound);
                }
            } else if (value_type && ctx.receiver_type.empty() && !ctx.current_scope_name.empty()) {
                // `T item;` in this class: T's default.
                value_type = bind_parameter(declared_text.empty() ? *value_type : declared_text,
                                            {});
            }
            // `mine::agent h;` keeps the package that picks the class.
            if (value_type && !declared_text.empty() &&
                *value_type == completion_base_type_name(declared_text))
                value_type = declared_text;
            // A type parameter whose chain was cut: no answer beats a wrong one.
            if (value_type && value_type->empty()) {
                value_type.reset();
            }
            // `a.b.c.` — the steps above resolved the receiver `a`.  Each
            // remaining hop is a field of the type resolved so far, and
            // FieldEntry already carries the field's syntactic type, so a hop
            // costs one map lookup per shard rather than another tree walk.
            // A hop nothing can explain leaves value_type empty, which is the
            // same state as an unresolvable receiver.
            std::string clocking_scope;
            for (const auto& hop : ctx.member_chain) {
                if (!value_type)
                    break;
                std::string owner = completion_base_type_name(*value_type);
                const ClassEntry* owner_class = class_of(*value_type);
                const auto [level, field] = field_of(owner_class, hop);
                // `base_t h;` names drv_base #(item_c) through a typedef.
                if (!field)
                    owner_class = class_or_specialization(owner, lookup, &value_args);
                if (owner_class)
                    owner = owner_class->name;
                std::string declarer = field ? level->name : owner;
                written_in = level;
                value_type = field ? std::optional(field->type)
                                   : current_file_field_type_from_ast(state, owner, hop);
                if (!value_type && owner_class)
                    value_type = inherited_field(owner, hop, declarer);
                if (!value_type)
                    value_type = field_type_in_shard(completion_index, owner, hop);
                for (const auto& shard : *opened_shards) {
                    if (value_type)
                        break;
                    if (shard.index)
                        value_type = field_type_in_shard(*shard.index, owner, hop);
                }
                for (const auto* shard : project_shards) {
                    if (value_type)
                        break;
                    if (shard)
                        value_type = field_type_in_shard(*shard, owner, hop);
                }
                // A field typed by a type parameter: what the receiver's
                // specialization (`drv_base #(item_c) h;`) makes it.
                std::vector<ClassParamEntry> next_args;
                if (value_type) {
                    const std::string declared = completion_base_type_name(*value_type);
                    const std::string bound =
                        owner_class && !lookup.class_named(declared)
                            ? resolve_type_parameter(declared, owner_class, value_args, declarer,
                                                     lookup)
                            : declared;
                    if (bound == declared)
                        next_args = type_arguments_of(*value_type);
                    else if (bound.empty())
                        value_type.reset(); // chain cut: no answer beats a wrong one
                    else
                        value_type = bound;
                    if (bound != declared)
                        written_in = nullptr;
                }
                value_args = std::move(next_args);
                // `vif.drv_cb.`: a last hop that is no field may name a clocking
                // block of the interface; its clockvars are filed under
                // `<interface>.<block>` (index_clocking_block()).
                if (!value_type && &hop == &ctx.member_chain.back()) {
                    const auto names_clocking = [&](const SyntaxIndex* index) {
                        return index &&
                               std::any_of(index->values.begin(), index->values.end(),
                                           [&](const ValueEntry& v) {
                                               return v.kind == "clocking" && v.name == hop &&
                                                      v.parent_scope == owner;
                                           });
                    };
                    bool found = names_clocking(&completion_index);
                    for (const auto& shard : *opened_shards)
                        found = found || names_clocking(shard.index);
                    for (const auto* shard : project_shards)
                        found = found || names_clocking(shard);
                    if (found)
                        clocking_scope = owner + "." + hop;
                }
            }
            // From here on by declaration, the levels this file declares apart:
            // those came from its tree.
            const auto follow = [&](const ClassEntry* cls) {
                if (cls)
                    for (const auto* level : classes->with_bases(*cls))
                        followed.push_back(level);
            };
            for (const auto& base : receiver.elsewhere) {
                const auto* cls = classes->at(base.written, base.scopes, base.line, base.col);
                all_bases_found = all_bases_found && cls;
                follow(cls);
            }
            if (value_type && !receiver.is_class && receiver.elsewhere.empty())
                follow(class_of(*value_type));
            // `this.k.`: scope_name is the class itself, whose members are no
            // answer when `k` is a constraint, a method or misspelt.
            if (!ctx.receiver_type.empty() && !ctx.member_chain.empty())
                indexed_ctx.scope_name.clear();
            if (value_type) {
                std::string base = completion_base_type_name(*value_type);
                // `bus_sb_t sb;` -- the handle's type is a typedef in this
                // buffer, which no shard layer below can see.
                if (auto target = current_file_typedef_target_from_ast(state, base, true);
                    !target.empty())
                    base = std::move(target);
                if (!base.empty())
                    indexed_ctx.scope_name = base;
            } else if (!clocking_scope.empty()) {
                indexed_ctx.scope_name = clocking_scope;
            }
            // Each shard's MemberProvider climbs only the bases that shard
            // declares, and UVM puts every level of a hierarchy in its own file
            // (`bus_item` -> `uvm_sequence_item` -> ... -> `uvm_object`), so
            // climb across the layers here and ask the shards for every level.
            // The AST pass already emitted the levels this buffer declares.
            // Two projects may each declare a class of the same name with a
            // different base: take the one nearest this file (rank, don't
            // filter); the ranked list carries header shards and unlisted
            // buffers too.  Opened shards cover a buffer not yet published.
            std::shared_ptr<const std::vector<const ExtraFileInfo*>> ranked;
            const auto shard_base_of = [&](const std::string& cls) -> std::optional<std::string> {
                const auto lookup = [&](const SyntaxIndex& index) -> std::optional<std::string> {
                    const auto it = index.class_by_name.find(cls);
                    if (it == index.class_by_name.end() || it->second >= index.classes.size())
                        return std::nullopt;
                    return base_class_lookup_name(index.classes[it->second].base_class);
                };
                if (!ranked)
                    ranked = analyzer.ranked_extra_files(state);
                if (ranked)
                    for (const auto* extra : *ranked)
                        if (extra && extra->index)
                            if (auto base = lookup(*extra->index))
                                return base;
                for (const auto& shard : *opened_shards)
                    if (shard.index)
                        if (auto base = lookup(*shard.index))
                            return base;
                return std::nullopt;
            };
            constexpr size_t kMaxInheritedScopes = 16;
            std::unordered_set<std::string> visited{indexed_ctx.scope_name};
            std::string cls = indexed_ctx.scope_name;
            bool in_this_file = true;
            while (!cls.empty() && inherited_scopes.size() < kMaxInheritedScopes) {
                std::string base;
                if (in_this_file) {
                    const auto here = current_file_class_base(state, cls);
                    in_this_file = here.declared_here;
                    base = here.base;
                }
                if (!in_this_file)
                    base = shard_base_of(cls).value_or(std::string{});
                if (base.empty() || !visited.insert(base).second)
                    break;
                inherited_scopes.push_back(base);
                cls = std::move(base);
            }
        }

        std::vector<CompletionContext> shard_contexts;
        if (ctx.kind != CompletionContextKind::MemberAccess || !indexed_ctx.scope_name.empty())
            shard_contexts.push_back(indexed_ctx);
        inherited_scopes.push_back(aliased_scope_name);
        for (const auto& alias : inherited_scopes) {
            if (alias.empty())
                continue;
            CompletionContext alias_ctx = indexed_ctx;
            alias_ctx.scope_name = alias;
            shard_contexts.push_back(std::move(alias_ctx));
        }

        // `super.` in `class agent extends vend::agent`: by name the shards would
        // answer with the class's own members, so the declarations alone do.
        const bool declarations_only =
            ctx.receiver_is_super && ctx.member_chain.empty() &&
            ctx.scope_name == ctx.current_scope_name && (receiver.is_class || !followed.empty());
        // The tree answered for this file's classes; its own shard would only
        // add others of the same names.  One of those may be the base nothing
        // above could place (`p2::base`, which p2 only exports).
        if (receiver.is_class && all_bases_found && project_index)
            for (const auto& shard : project_index->shards)
                if (shard.uri == state.uri)
                    std::erase(project_shards, shard.index.get());

        for (const auto& provider : providers_) {
            if (tok.cancelled) throw CompletionCancelled{};
            if (declarations_only || !provider->accepts(ctx)) continue;
            auto items = provider->provide(ctx, completion_index, tok);
            all_items.insert(all_items.end(),
                             std::make_move_iterator(items.begin()),
                             std::make_move_iterator(items.end()));
            for (const auto& shard_ctx : shard_contexts) {
                for (const auto& shard : *opened_shards) {
                    if (!shard.index)
                        continue;
                    auto open_items = provider->provide(shard_ctx, *shard.index, tok);
                    all_items.insert(all_items.end(),
                                     std::make_move_iterator(open_items.begin()),
                                     std::make_move_iterator(open_items.end()));
                }
                for (const auto* shard : project_shards) {
                    if (!shard)
                        continue;
                    auto project_items = provider->provide(shard_ctx, *shard, tok);
                    all_items.insert(all_items.end(),
                                     std::make_move_iterator(project_items.begin()),
                                     std::make_move_iterator(project_items.end()));
                }
            }
        }
        for (const auto* cls : followed)
            append_class_items(*cls, all_items);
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

    auto expected_names = enum_members_for_type(completion_index, ctx.expected_type);
    auto same_type_names = value_names_for_type(completion_index, ctx);
    for (const auto& shard : *opened_shards) {
        if (!shard.index)
            continue;
        append_set(expected_names, enum_members_for_type(*shard.index, ctx.expected_type));
        append_set(same_type_names, value_names_for_type(*shard.index, ctx));
    }
    for (const auto* shard : project_shards) {
        if (!shard)
            continue;
        append_set(expected_names, enum_members_for_type(*shard, ctx.expected_type));
        append_set(same_type_names, value_names_for_type(*shard, ctx));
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
