#include "autoff.hpp"
#include "../lsp_position.hpp"
#include "../user_pattern.hpp"
#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>
#include <memory>
#include <algorithm>

using namespace slang;
using namespace slang::syntax;

static const std::string DEFAULT_REGISTER_PATTERN = "^r_";

// ── Parse declaration signals at a given line ─────────────────────────────────

struct DeclAtLineVisitor : public SyntaxVisitor<DeclAtLineVisitor> {
    const SourceManager& sm;
    int target_line; // 0-based
    std::vector<std::string> names;
    bool matched{false};

    DeclAtLineVisitor(const SourceManager& s, int tl) : sm(s), target_line(tl) {}

    bool on_target_line(const SyntaxNode& node) {
        auto tok = node.getFirstToken();
        if (!tok.valid() || !tok.location().valid()) return false;
        size_t ln = sm.getFileLineNumber(tok.location());
        return (int)(ln > 0 ? ln - 1 : 0) == target_line;
    }

    void handle(const DataDeclarationSyntax& node) {
        if (on_target_line(node)) {
            matched = true;
            for (uint32_t i = 0; i < node.declarators.size(); ++i) {
                if (node.declarators[i]) {
                    std::string n = std::string(node.declarators[i]->name.valueText());
                    if (!n.empty()) names.push_back(n);
                }
            }
        }
        visitDefault(node);
    }
    void handle(const NetDeclarationSyntax& node) {
        if (on_target_line(node)) {
            matched = true;
            for (uint32_t i = 0; i < node.declarators.size(); ++i) {
                if (node.declarators[i]) {
                    std::string n = std::string(node.declarators[i]->name.valueText());
                    if (!n.empty()) names.push_back(n);
                }
            }
        }
        visitDefault(node);
    }
};

static std::vector<std::string> parse_declaration_signals(const DocumentState& state, int line) {
    if (!state.tree)
        throw std::runtime_error("AutoFF: document could not be parsed");

    auto& sm = state.tree->sourceManager();
    DeclAtLineVisitor v(sm, line);
    state.tree->root().visit(v);

    if (!v.matched)
        throw std::runtime_error("AutoFF: cursor line is not a variable declaration");
    if (v.names.size() != 2)
        throw std::runtime_error("AutoFF: declaration must have exactly 2 signals, found " +
                                 std::to_string(v.names.size()));
    return v.names;
}

// ── Pair signals using register pattern ──────────────────────────────────────

/// The pattern that tells the register of a pair, or null with the error set.
static std::shared_ptr<const UserPattern> compile_register_pattern(const std::string& option,
                                                                   AutoffResult& result) {
    const std::string pattern = option.empty() ? DEFAULT_REGISTER_PATTERN : option;
    auto compiled = UserPattern::compile(pattern);
    if (!compiled) {
        result.has_error = true;
        result.error = "AutoFF: invalid register_pattern '" + pattern + "'";
    }
    return compiled;
}

// Throws if a name takes the pattern too long: guessing could pair the wrong way.
static std::optional<std::pair<std::string, std::string>> pair_signals(
    const std::vector<std::string>& names, const UserPattern& reg_re)
{
    std::vector<std::string> regs, srcs;
    for (const auto& n : names) {
        const auto found = reg_re.search(n);
        if (found == UserPattern::Answer::TooExpensive)
            throw std::runtime_error("AutoFF: register_pattern takes too long to match a name");
        (found == UserPattern::Answer::Yes ? regs : srcs).push_back(n);
    }

    // AutoFF intentionally refuses to guess direction from declaration order.
    // A two-signal declaration is actionable only when the naming rule gives an
    // unambiguous pair: exactly one register destination and exactly one source.
    if (regs.size() == 1 && srcs.size() == 1)
        return std::make_pair(srcs[0], regs[0]);
    return std::nullopt;
}

// ── Parse always_ff if/else structure ────────────────────────────────────────

struct FfBlock {
    int if_begin_line{-1};
    int if_insert_line{-1};
    std::string if_indent;
    int else_begin_line{-1};
    int else_insert_line{-1};
    std::string else_indent;
    const BlockStatementSyntax* if_block{nullptr};
    const BlockStatementSyntax* else_block{nullptr};
};

static const StatementSyntax* unwrap_procedural_body(const StatementSyntax* statement) {
    // A normal sequential block appears in source as:
    //
    //     always_ff @(posedge clk or negedge rst_n) begin
    //         ...
    //     end
    //
    // In slang's concrete syntax tree, the event control is represented as a
    // TimingControlStatementSyntax whose child statement is the actual body.
    // AutoFF does not care about the clock/reset names or edge directions; it
    // only needs to find the outer begin/end block that contains the reset/capture
    // if/else.  Unwrap timing controls so both of these shapes are accepted:
    //
    //     always_ff begin ... end
    //     always_ff @(...) begin ... end
    while (statement) {
        if (const auto* timed = statement->as_if<TimingControlStatementSyntax>()) {
            statement = timed->statement;
            continue;
        }
        break;
    }
    return statement;
}

// Deliberately a byte column, not a UTF-16 one: the result is used to size an
// indent string for generated text, never as an LSP Position.character.  Leading
// whitespace is ASCII, so the two agree here anyway.
static int token_col(const SourceManager& sm, const slang::parsing::Token& tok) {
    if (!tok || !tok.location().valid()) return 0;
    auto col = sm.getColumnNumber(tok.location());
    return col > 0 ? (int)col - 1 : 0;
}

struct FfFinder : public SyntaxVisitor<FfFinder> {
    const SourceManager& sm;
    std::optional<FfBlock> block;
    std::string error;

    explicit FfFinder(const SourceManager& sm) : sm(sm) {}

    void handle(const ProceduralBlockSyntax& node) {
        if (block || node.kind != SyntaxKind::AlwaysFFBlock) {
            visitDefault(node);
            return;
        }

        const auto* body = unwrap_procedural_body(node.statement);
        const auto* outer = body ? body->as_if<BlockStatementSyntax>() : nullptr;
        if (!outer) {
            error = "AutoFF: always_ff block missing 'begin'";
            visitDefault(node);
            return;
        }

        const ConditionalStatementSyntax* conditional = nullptr;
        for (const auto* item : outer->items) {
            if (!item) continue;
            if (const auto* stmt = item->as_if<ConditionalStatementSyntax>()) {
                conditional = stmt;
                break;
            }
        }
        if (!conditional) {
            error = "AutoFF: no 'if' statement found inside always_ff block";
            visitDefault(node);
            return;
        }

        const auto* if_block = conditional->statement->as_if<BlockStatementSyntax>();
        if (!if_block) {
            error = "AutoFF: if-block inside always_ff is missing 'begin'";
            visitDefault(node);
            return;
        }
        if (!conditional->elseClause) {
            error = "AutoFF: always_ff block has no 'else begin' after the if-block";
            visitDefault(node);
            return;
        }
        const auto* else_block = conditional->elseClause->clause->as_if<BlockStatementSyntax>();
        if (!else_block) {
            error = "AutoFF: always_ff block has no 'else begin' after the if-block";
            visitDefault(node);
            return;
        }

        // Infer one indent level from how deep 'if' is relative to the outer
        // 'end'.  Example: outer end at col 0, 'if' at col 2 → indent_size 2.
        const int outer_end_col = token_col(sm, outer->end);
        const int if_col = token_col(sm, conditional->ifKeyword);
        const int indent_size = std::max(if_col - outer_end_col, 2);

        FfBlock ff;
        ff.if_begin_line = token_line(sm, if_block->begin);
        ff.if_insert_line = token_line(sm, if_block->end);
        ff.if_indent = std::string((size_t)(token_col(sm, if_block->end) + indent_size), ' ');
        ff.else_begin_line = token_line(sm, else_block->begin);
        ff.else_insert_line = token_line(sm, else_block->end);
        ff.else_indent = std::string((size_t)(token_col(sm, else_block->end) + indent_size), ' ');
        ff.if_block = if_block;
        ff.else_block = else_block;
        block = ff;
        visitDefault(node);
    }
};

static std::pair<FfBlock, bool> find_always_ff_if_else(const DocumentState& state) {
    if (!state.tree)
        return {{}, false};
    FfFinder finder(state.tree->sourceManager());
    state.tree->root().visit(finder);
    if (finder.block)
        return {*finder.block, true};
    if (!finder.error.empty())
        throw std::runtime_error(finder.error);
    return {{}, false};
}

struct AssignmentFinder : public SyntaxVisitor<AssignmentFinder> {
    std::string signal;
    bool found{false};

    explicit AssignmentFinder(std::string signal) : signal(std::move(signal)) {}

    void handle(const BinaryExpressionSyntax& node) {
        if (found)
            return;
        if (node.kind == SyntaxKind::NonblockingAssignmentExpression ||
            node.kind == SyntaxKind::AssignmentExpression) {
            if (const auto* id = node.left->as_if<IdentifierNameSyntax>())
                found = std::string(id->identifier.valueText()) == signal;
        }
        visitDefault(node);
    }
};

static bool check_assigned_in_block(const BlockStatementSyntax* block, const std::string& signal) {
    if (!block)
        return false;
    AssignmentFinder finder(signal);
    block->visit(finder);
    return finder.found;
}

// ── Find all (src, dst) pairs in AST ─────────────────────────────────────────

struct PairCollector : public SyntaxVisitor<PairCollector> {
    const SourceManager& sm;
    const UserPattern& reg_re;
    std::vector<std::pair<std::string, std::string>> pairs;

    PairCollector(const SourceManager& s, const UserPattern& r) : sm(s), reg_re(r) {}

    template <typename T>
    void collect(const T& node) {
        std::vector<std::string> names;
        for (uint32_t i = 0; i < node.declarators.size(); ++i) {
            if (node.declarators[i]) {
                std::string n = std::string(node.declarators[i]->name.valueText());
                if (!n.empty()) names.push_back(n);
            }
        }
        if (names.size() != 2) return;
        if (auto pair = pair_signals(names, reg_re))
            pairs.push_back(std::move(*pair));
    }

    void handle(const DataDeclarationSyntax& node) {
        collect(node);
        visitDefault(node);
    }
    void handle(const NetDeclarationSyntax& node) {
        collect(node);
        visitDefault(node);
    }
};

// ── Build ff edits ────────────────────────────────────────────────────────────

static std::pair<std::vector<AutoffEdit>, int> build_ff_edits(
    const std::vector<std::pair<std::string, std::string>>& pairs,
    const FfBlock& ff)
{
    std::string reset_text, capture_text;
    int pending_count = 0;

    for (const auto& [src, dst] : pairs) {
        bool in_if = check_assigned_in_block(ff.if_block, dst);
        bool in_else = check_assigned_in_block(ff.else_block, dst);
        if (in_if && in_else) continue;
        ++pending_count;
        if (!in_if)
            reset_text += ff.if_indent + dst + " <= '0;\n";
        if (!in_else)
            capture_text += ff.else_indent + dst + " <= " + src + ";\n";
    }

    std::vector<AutoffEdit> edits;
    if (!capture_text.empty())
        edits.push_back({ff.else_insert_line, 0, capture_text});
    if (!reset_text.empty())
        edits.push_back({ff.if_insert_line, 0, reset_text});
    // Sort in reverse line order
    std::sort(edits.begin(), edits.end(), [](const AutoffEdit& a, const AutoffEdit& b) {
        return a.line > b.line;
    });
    return {edits, pending_count};
}

// ── Public API ────────────────────────────────────────────────────────────────

AutoffResult autoff(const DocumentState& state, int cursor_line, const std::string& register_pattern) {
    AutoffResult result;
    if (state.text.empty()) {
        result.has_error = true;
        result.error = "AutoFF: document is empty";
        return result;
    }
    const auto reg_re = compile_register_pattern(register_pattern, result);
    if (!reg_re)
        return result;

    std::optional<std::pair<std::string, std::string>> signal_pair;
    try {
        signal_pair = pair_signals(parse_declaration_signals(state, cursor_line), *reg_re);
    } catch (const std::exception& e) {
        result.has_error = true;
        result.error = e.what();
        return result;
    }

    if (!signal_pair) {
        result.has_error = false;
        result.warn = true;
        result.error =
            "AutoFF: declaration must contain exactly one signal matching register_pattern";
        return result;
    }
    auto [src, dst] = *signal_pair;

    FfBlock ff;
    bool found;
    try {
        auto [block, f] = find_always_ff_if_else(state);
        ff = block; found = f;
    } catch (const std::exception& e) {
        result.has_error = true;
        result.error = e.what();
        return result;
    }
    if (!found) {
        result.has_error = true;
        result.error = "AutoFF: no always_ff block found in file";
        return result;
    }

    auto [edits, _pending] = build_ff_edits({{src, dst}}, ff);

    if (edits.empty()) {
        result.has_error = false;
        result.warn = true;
        result.error = "AutoFF: '" + dst + "' is already assigned in both blocks — skipped";
        return result;
    }
    result.edits = std::move(edits);
    return result;
}

AutoffResult autoff_all(const DocumentState& state, const std::string& register_pattern) {
    AutoffResult result;
    if (state.text.empty()) {
        result.has_error = true;
        result.error = "AutoFF: document is empty";
        return result;
    }
    const auto reg_re = compile_register_pattern(register_pattern, result);
    if (!reg_re)
        return result;

    if (!state.tree) {
        result.has_error = true;
        result.error = "AutoFF: document could not be parsed";
        return result;
    }

    PairCollector pc(state.tree->sourceManager(), *reg_re);
    try {
        state.tree->root().visit(pc);
    } catch (const std::exception& e) {
        result.has_error = true;
        result.error = e.what();
        return result;
    }
    if (pc.pairs.empty()) {
        result.has_error = false;
        result.warn = true;
        result.error = "AutoFF: no two-signal declarations matching register pattern found";
        return result;
    }

    FfBlock ff;
    bool found;
    try {
        auto [block, f] = find_always_ff_if_else(state);
        ff = block; found = f;
    } catch (const std::exception& e) {
        result.has_error = true;
        result.error = e.what();
        return result;
    }
    if (!found) {
        result.has_error = true;
        result.error = "AutoFF: no always_ff block found in file";
        return result;
    }

    auto [edits, pending_count] = build_ff_edits(pc.pairs, ff);

    if (edits.empty()) {
        result.has_error = false;
        result.warn = true;
        result.error = "AutoFF: all matching signals already assigned in both blocks";
        return result;
    }
    result.edits = std::move(edits);
    result.pending_count = pending_count;
    return result;
}

AutoffResult preview_autoff(const DocumentState& state, int cursor_line, const std::string& register_pattern) {
    AutoffResult result;
    if (state.text.empty()) {
        result.has_error = true;
        result.error = "AutoFF: document is empty";
        return result;
    }
    const auto reg_re = compile_register_pattern(register_pattern, result);
    if (!reg_re)
        return result;

    std::optional<std::pair<std::string, std::string>> signal_pair;
    try {
        signal_pair = pair_signals(parse_declaration_signals(state, cursor_line), *reg_re);
    } catch (const std::exception& e) {
        result.has_error = true;
        result.error = e.what();
        return result;
    }

    if (!signal_pair) {
        result.has_error = false;
        result.warn = true;
        result.error =
            "AutoFF: declaration must contain exactly one signal matching register_pattern";
        return result;
    }
    auto [src, dst] = *signal_pair;

    FfBlock ff;
    bool found;
    try {
        auto [block, f] = find_always_ff_if_else(state);
        ff = block; found = f;
    } catch (const std::exception& e) {
        result.has_error = true;
        result.error = e.what();
        return result;
    }
    if (!found) {
        result.has_error = true;
        result.error = "AutoFF: no always_ff block found in file";
        return result;
    }

    bool in_if = check_assigned_in_block(ff.if_block, dst);
    bool in_else = check_assigned_in_block(ff.else_block, dst);

    if (in_if && in_else) {
        result.warn = true;
        result.error = "AutoFF: '" + dst + "' already assigned in both blocks";
        return result;
    }

    AutoffPair pair;
    pair.src = src;
    pair.dst = dst;
    pair.missing_if = !in_if;
    pair.missing_else = !in_else;
    result.pairs.push_back(pair);
    return result;
}

AutoffResult preview_autoff_all(const DocumentState& state, const std::string& register_pattern) {
    AutoffResult result;
    if (state.text.empty()) {
        result.has_error = true;
        result.error = "AutoFF: document is empty";
        return result;
    }
    const auto reg_re = compile_register_pattern(register_pattern, result);
    if (!reg_re)
        return result;

    if (!state.tree) {
        result.has_error = true;
        result.error = "AutoFF: document could not be parsed";
        return result;
    }

    PairCollector pc(state.tree->sourceManager(), *reg_re);
    try {
        state.tree->root().visit(pc);
    } catch (const std::exception& e) {
        result.has_error = true;
        result.error = e.what();
        return result;
    }
    if (pc.pairs.empty()) {
        result.warn = true;
        result.error = "AutoFF: no matching two-signal declarations found";
        return result;
    }

    FfBlock ff;
    bool found;
    try {
        auto [block, f] = find_always_ff_if_else(state);
        ff = block; found = f;
    } catch (const std::exception& e) {
        result.has_error = true;
        result.error = e.what();
        return result;
    }
    if (!found) {
        result.has_error = true;
        result.error = "AutoFF: no always_ff block found in file";
        return result;
    }

    for (const auto& [src, dst] : pc.pairs) {
        bool in_if = check_assigned_in_block(ff.if_block, dst);
        bool in_else = check_assigned_in_block(ff.else_block, dst);
        if (!in_if || !in_else) {
            AutoffPair pair;
            pair.src = src;
            pair.dst = dst;
            pair.missing_if = !in_if;
            pair.missing_else = !in_else;
            result.pairs.push_back(pair);
        }
    }

    if (result.pairs.empty()) {
        result.warn = true;
        result.error = "AutoFF: all signals already assigned in both blocks";
    }
    return result;
}
