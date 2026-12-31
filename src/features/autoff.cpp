#include "autoff.hpp"
#include "../lsp_position.hpp"
#include "../user_pattern.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxFacts.h>
#include <slang/syntax/SyntaxTree.h>
#include <slang/syntax/SyntaxVisitor.h>
#include <slang/text/SourceManager.h>

using namespace slang;
using namespace slang::syntax;
using syntax_edit::ByteRange;
using syntax_edit::Document;
using syntax_edit::Refusal;

namespace {

constexpr auto kDefaultRegisterPattern = "^r_";

// ── Scopes ───────────────────────────────────────────────────────────────────

/// What a module, or one generate block of it, declares and drives.  The locals
/// of functions, classes and procedural blocks are no registers of the design.
struct Scope {
    std::vector<const DataDeclarationSyntax*> declarations;
    std::vector<const ProceduralBlockSyntax*> registers; // its always_ff blocks
    std::vector<const SyntaxNode*> drivers;              // whatever else assigns signals
    std::vector<Scope> children;                         // generate blocks
};

struct ScopeReader {
    std::vector<Scope>& modules;

    void module(const ModuleDeclarationSyntax& node) {
        Scope scope;
        for (const auto* member : node.members)
            read(scope, *member);
        modules.push_back(std::move(scope));
    }

    void block(Scope& parent, const SyntaxNode* node) {
        if (!node)
            return;
        Scope scope;
        if (const auto* generate = node->as_if<GenerateBlockSyntax>()) {
            for (const auto* member : generate->members)
                read(scope, *member);
        } else {
            read(scope, *node);
        }
        parent.children.push_back(std::move(scope));
    }

    void read(Scope& scope, const SyntaxNode& node) {
        if (const auto* declaration = node.as_if<DataDeclarationSyntax>()) {
            scope.declarations.push_back(declaration);
        } else if (const auto* procedure = node.as_if<ProceduralBlockSyntax>()) {
            if (procedure->kind == SyntaxKind::AlwaysFFBlock)
                scope.registers.push_back(procedure);
            else if (procedure->kind != SyntaxKind::InitialBlock &&
                     procedure->kind != SyntaxKind::FinalBlock)
                scope.drivers.push_back(procedure);
        } else if (node.as_if<ContinuousAssignSyntax>()) {
            scope.drivers.push_back(&node);
        } else if (const auto* region = node.as_if<GenerateRegionSyntax>()) {
            for (const auto* member : region->members)
                read(scope, *member);
        } else if (node.as_if<GenerateBlockSyntax>()) {
            block(scope, &node);
        } else if (const auto* loop = node.as_if<LoopGenerateSyntax>()) {
            block(scope, loop->block);
        } else if (const auto* conditional = node.as_if<IfGenerateSyntax>()) {
            block(scope, conditional->block);
            if (conditional->elseClause)
                block(scope, conditional->elseClause->clause);
        } else if (const auto* choice = node.as_if<CaseGenerateSyntax>()) {
            for (const auto* item : choice->items) {
                if (const auto* standard = item->as_if<StandardCaseItemSyntax>())
                    block(scope, standard->clause);
                else if (const auto* fallback = item->as_if<DefaultCaseItemSyntax>())
                    block(scope, fallback->clause);
            }
        } else if (const auto* nested = node.as_if<ModuleDeclarationSyntax>()) {
            module(*nested);
        }
    }
};

std::vector<Scope> read_scopes(const SyntaxNode& root) {
    std::vector<Scope> modules;
    ScopeReader reader{modules};
    auto visitor = makeSyntaxVisitor(
        [&](auto&, const ModuleDeclarationSyntax& node) { reader.module(node); });
    root.visit(visitor);
    return modules;
}

// ── Assignments ──────────────────────────────────────────────────────────────

/// Whether the left side @p target assigns @p signal, or a part of it.
bool is_target(const SyntaxNode& target, std::string_view signal) {
    if (const auto* name = target.as_if<IdentifierNameSyntax>())
        return name->identifier.valueText() == signal;
    if (const auto* select = target.as_if<IdentifierSelectNameSyntax>())
        return select->identifier.valueText() == signal;
    if (const auto* scoped = target.as_if<ScopedNameSyntax>())
        return is_target(*scoped->left, signal);
    if (const auto* element = target.as_if<ElementSelectExpressionSyntax>())
        return is_target(*element->left, signal);
    if (const auto* access = target.as_if<MemberAccessExpressionSyntax>())
        return is_target(*access->left, signal);
    if (const auto* nested = target.as_if<ParenthesizedExpressionSyntax>())
        return is_target(*nested->expression, signal);
    if (const auto* list = target.as_if<ConcatenationExpressionSyntax>())
        return std::ranges::any_of(list->expressions, [&](const ExpressionSyntax* expression) {
            return is_target(*expression, signal);
        });
    return false;
}

bool assigns(const SyntaxNode& node, std::string_view signal) {
    bool found = false;
    auto visitor = makeSyntaxVisitor([&](auto& self, const BinaryExpressionSyntax& expression) {
        found = found || (SyntaxFacts::isAssignmentOperator(expression.kind) &&
                          is_target(*expression.left, signal));
        if (!found)
            self.visitDefault(expression);
    });
    node.visit(visitor);
    return found;
}

/// The code that assigns @p signal in @p scope or a generate block of it.
const SyntaxNode* driver_of(const Scope& scope, std::string_view signal) {
    for (const auto* node : scope.registers)
        if (assigns(*node, signal))
            return node;
    for (const auto* node : scope.drivers)
        if (assigns(*node, signal))
            return node;
    for (const auto& child : scope.children)
        if (const auto* found = driver_of(child, signal))
            return found;
    return nullptr;
}

/// The two branches of `always_ff @(..) begin if (..) begin .. end else begin .. end end`.
struct Branches {
    const BlockStatementSyntax* outer;
    const ConditionalStatementSyntax* conditional;
    const BlockStatementSyntax* reset;
    const BlockStatementSyntax* capture;
};

Branches branches_of(const ProceduralBlockSyntax& always_ff) {
    const StatementSyntax* body = always_ff.statement;
    while (const auto* timed = body->as_if<TimingControlStatementSyntax>())
        body = timed->statement;
    const auto* outer = body->as_if<BlockStatementSyntax>();
    if (!outer)
        throw Refusal{"always_ff block missing 'begin'"};

    const ConditionalStatementSyntax* conditional = nullptr;
    for (const auto* item : outer->items)
        if (!conditional)
            conditional = item->as_if<ConditionalStatementSyntax>();
    if (!conditional)
        throw Refusal{"no 'if' statement found inside always_ff block"};

    const auto* reset = conditional->statement->as_if<BlockStatementSyntax>();
    if (!reset)
        throw Refusal{"if-block inside always_ff is missing 'begin'"};
    const auto* capture =
        conditional->elseClause ? conditional->elseClause->clause->as_if<BlockStatementSyntax>()
                                : nullptr;
    if (!capture)
        throw Refusal{"always_ff block has no 'else begin' after the if-block"};
    return {outer, conditional, reset, capture};
}

// ── The plan ─────────────────────────────────────────────────────────────────

struct Pair {
    std::string src;
    std::string dst;
    bool unpacked{false}; // whether dst has unpacked dimensions
    const DataDeclarationSyntax* declaration{nullptr};
};

/// The pair @p declaration declares.  AutoFF does not guess a direction from the
/// order: it takes exactly one register and one source, told by @p pattern.
std::optional<Pair> pair_of(const DataDeclarationSyntax& declaration, const UserPattern& pattern) {
    std::vector<const DeclaratorSyntax*> registers, sources;
    for (const auto* declarator : declaration.declarators) {
        const auto found = pattern.search(std::string(declarator->name.valueText()));
        // Guessing could pair them the wrong way.
        if (found == UserPattern::Answer::TooExpensive)
            throw Refusal{"register_pattern takes too long to match a name"};
        (found == UserPattern::Answer::Yes ? registers : sources).push_back(declarator);
    }
    if (registers.size() != 1 || sources.size() != 1)
        return std::nullopt;
    return Pair{std::string(sources[0]->name.valueText()),
                std::string(registers[0]->name.valueText()), !registers[0]->dimensions.empty(), &declaration};
}

class Plan {
  public:
    explicit Plan(const Document& doc) : doc_(doc) {}

    /// Adds what @p pair, declared in @p scope, lacks; nothing for a register
    /// that is assigned already.
    void add(const Scope& scope, const Pair& pair) {
        const auto dst = syntax_edit::written_name(pair.dst);
        AutoffPair missing{pair.src, pair.dst, true, true};
        const SyntaxNode* driver = driver_of(scope, pair.dst);
        const auto branches = driver ? branches_with(*driver, missing) : first_usable(scope, *pair.declaration);
        if (!branches)
            return;
        if (missing.missing_if)
            insert(*branches, *branches->reset,
                   dst + " <= " + (pair.unpacked ? "'{default: '0}" : "'0") + ";");
        if (missing.missing_else)
            insert(*branches, *branches->capture,
                   dst + " <= " + syntax_edit::written_name(pair.src) + ";");
        pairs_.push_back(std::move(missing));
    }

    std::vector<AutoffPair> pairs() const { return pairs_; }

    std::vector<syntax_edit::Edit> edits() const {
        std::vector<syntax_edit::Edit> out;
        for (const auto& [end, insertion] : insertions_) {
            std::string text;
            if (doc_.starts_line(end)) {
                for (const auto& line : insertion.lines)
                    text += insertion.indent + line + "\n";
                const auto begin = end - doc_.indent_at(end).size();
                out.push_back({{begin, begin}, text});
                continue;
            }
            // `begin r_a <= '0; end` on one line.
            size_t begin = end;
            while (begin > 0 && (doc_.text[begin - 1] == ' ' || doc_.text[begin - 1] == '\t'))
                --begin;
            for (const auto& line : insertion.lines)
                text += "\n" + insertion.indent + line;
            out.push_back({{begin, end}, text + "\n" + doc_.indent_at(end)});
        }
        return out;
    }

  private:
    struct Insertion {
        std::string indent;
        std::vector<std::string> lines;
    };

    /// The branches of the always_ff that assigns one of them already, and what
    /// is missing there.  Nullopt when nothing is, or when the register is
    /// assigned some other way, which one more assignment would clash with.
    static std::optional<Branches> branches_with(const SyntaxNode& driver, AutoffPair& missing) {
        const auto* always_ff = driver.as_if<ProceduralBlockSyntax>();
        if (!always_ff || always_ff->kind != SyntaxKind::AlwaysFFBlock)
            return std::nullopt;
        try {
            const auto branches = branches_of(*always_ff);
            missing.missing_if = !assigns(*branches.reset, missing.dst);
            missing.missing_else = !assigns(*branches.capture, missing.dst);
            return missing.missing_if != missing.missing_else ? std::optional(branches)
                                                              : std::nullopt;
        } catch (const Refusal&) {
            return std::nullopt;
        }
    }

    /// Of an always_ff below the declaration, where the register is known.
    std::optional<Branches> first_usable(const Scope& scope,
                                         const DataDeclarationSyntax& declaration) const {
        const auto declared = doc_.find(declaration);
        std::optional<Refusal> refusal;
        for (const auto* always_ff : scope.registers) {
            const auto range = doc_.find(*always_ff);
            if (!declared || !range || range->begin < declared->end)
                continue;
            try {
                return branches_of(*always_ff);
            } catch (const Refusal& reason) {
                refusal = refusal ? refusal : reason;
            }
        }
        throw refusal ? *refusal : Refusal{"no always_ff block found below the declaration in its module"};
    }

    void insert(const Branches& in, const BlockStatementSyntax& block, std::string line) {
        const auto end = doc_.typed(block.end).begin;
        auto& insertion = insertions_[end];
        if (insertion.lines.empty())
            insertion.indent = indent_in(in, block, end);
        insertion.lines.push_back(std::move(line));
    }

    /// As the statements of @p block are; one level deeper than its `end` when
    /// it has none on a line of their own.
    std::string indent_in(const Branches& in, const BlockStatementSyntax& block, size_t end) const {
        for (const auto* item : block.items)
            if (const auto range = doc_.find(*item); range && doc_.starts_line(range->begin))
                return doc_.indent_at(range->begin);
        const auto outer = doc_.indent_at(doc_.typed(in.outer->end).begin);
        const auto inner = doc_.indent_at(doc_.typed(in.conditional->ifKeyword).begin);
        const bool deeper = inner.size() > outer.size() && inner.starts_with(outer);
        return doc_.indent_at(end) + (deeper ? inner.substr(outer.size()) : "  ");
    }

    const Document& doc_;
    std::vector<AutoffPair> pairs_;
    std::map<size_t, Insertion> insertions_; // by the offset of the block's `end`
};

template <typename F>
void for_each_declaration(const std::vector<Scope>& scopes, F&& on) {
    for (const auto& scope : scopes) {
        for (const auto* declaration : scope.declarations)
            on(scope, *declaration);
        for_each_declaration(scope.children, on);
    }
}

/// Runs @p body with what it needs, and makes a refusal the result's error.
template <typename F>
AutoffResult run(const DocumentState& state, const std::string& option, F&& body) {
    AutoffResult result;
    try {
        const std::string pattern = option.empty() ? kDefaultRegisterPattern : option;
        const auto compiled = UserPattern::compile(pattern);
        if (!compiled)
            throw Refusal{"invalid register_pattern '" + pattern + "'"};
        const auto doc = Document::of(state);
        if (!doc)
            throw Refusal{"document could not be parsed"};
        Plan plan(*doc);
        if (const std::string warning =
                body(*doc, read_scopes(state.tree->root()), *compiled, plan);
            !warning.empty()) {
            result.warn = true;
            result.error = "AutoFF: " + warning;
            return result;
        }
        result.edits = plan.edits();
        result.pairs = plan.pairs();
    } catch (const Refusal& refusal) {
        result.has_error = true;
        result.error = "AutoFF: " + refusal.reason;
    }
    return result;
}

} // namespace

AutoffResult autoff(const DocumentState& state, int cursor_line,
                    const std::string& register_pattern) {
    return run(state, register_pattern,
               [&](const Document& doc, const std::vector<Scope>& scopes,
                   const UserPattern& pattern, Plan& plan) -> std::string {
                   const ByteRange line{lsp_position_to_byte_offset(doc.text, cursor_line, 0),
                                        lsp_position_to_byte_offset(doc.text, cursor_line + 1, 0)};
                   const Scope* scope = nullptr;
                   const DataDeclarationSyntax* declaration = nullptr;
                   for_each_declaration(scopes, [&](const Scope& in, const auto& node) {
                       const auto range = doc.find(node);
                       if (!declaration && range && line.contains(range->begin)) {
                           scope = &in;
                           declaration = &node;
                       }
                   });
                   if (!declaration)
                       throw Refusal{"cursor line is not a variable declaration of a module"};
                   if (declaration->declarators.size() != 2)
                       throw Refusal{"declaration must have exactly 2 signals, found " +
                                     std::to_string(declaration->declarators.size())};
                   const auto pair = pair_of(*declaration, pattern);
                   if (!pair)
                       return "declaration must contain exactly one signal matching "
                              "register_pattern";
                   plan.add(*scope, *pair);
                   return plan.pairs().empty() ? "'" + pair->dst + "' is already assigned" : "";
               });
}

AutoffResult autoff_all(const DocumentState& state, const std::string& register_pattern) {
    return run(state, register_pattern,
               [&](const Document&, const std::vector<Scope>& scopes, const UserPattern& pattern,
                   Plan& plan) -> std::string {
                   bool any = false;
                   std::optional<Refusal> refusal;
                   for_each_declaration(scopes, [&](const Scope& scope, const auto& declaration) {
                       if (declaration.declarators.size() != 2)
                           return;
                       const auto pair = pair_of(declaration, pattern);
                       if (!pair)
                           return;
                       any = true;
                       // One register that has no place does not stop the others.
                       try {
                           plan.add(scope, *pair);
                       } catch (const Refusal& reason) {
                           refusal = refusal ? refusal : reason;
                       }
                   });
                   if (!any)
                       return "no two-signal declarations matching register pattern found";
                   if (plan.pairs().empty() && refusal)
                       throw *refusal;
                   return plan.pairs().empty() ? "all matching signals are already assigned" : "";
               });
}
