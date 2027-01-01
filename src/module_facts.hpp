#pragma once

#include "syntax_index.hpp"

#include <slang/syntax/AllSyntax.h>
#include <slang/syntax/SyntaxFwd.h>
#include <slang/syntax/SyntaxNode.h>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

/// What the diagram may claim about a piece of RTL beyond its wires: clocks,
/// asynchronous resets, FIFOs and chains of flops.
///
/// Every claim here follows from statements, never from a name, and anything
/// that does not fit the pattern exactly is not claimed.

/// @p expr without parentheses around it, or null.
const slang::syntax::ExpressionSyntax*
strip_parens(const slang::syntax::ExpressionSyntax* expr);

/// The identifier @p expr is, or empty when it is anything else.
std::string_view plain_identifier(const slang::syntax::ExpressionSyntax* expr);

/// The plain expression of a port connection, or null for a property.
const slang::syntax::ExpressionSyntax*
connection_expression(const slang::syntax::PropertyExprSyntax* expr);

/// One `posedge x`, `negedge x` or `edge x` of an event list.
struct EdgeEvent {
    const slang::syntax::ExpressionSyntax* expr{nullptr};
    bool posedge{true};
    bool negedge{false};
    // Of a reset only.
    bool loads{false};       ///< its branch takes a signal: `if (load) q <= d;`
    bool contradicts{false}; ///< `negedge rst` where the code tests `if (rst)`
};

/// The parameters of a module by the scope that declares them, each scope read
/// once.  Not to outlive the tree.
class ScopeNames {
  public:
    /// The parameter that @p name is where @p from stands, or null: it is
    /// something else there, or not declared in the module.
    const slang::syntax::DeclaratorSyntax* parameter(const slang::syntax::SyntaxNode& from,
                                                     std::string_view name);

  private:
    /// Null for what is no parameter.
    using Names = std::unordered_map<std::string_view, const slang::syntax::DeclaratorSyntax*>;
    static Names names_in(const slang::syntax::SyntaxNode& scope);
    std::unordered_map<const slang::syntax::SyntaxNode*, Names> declared_;
};

/// The event list of a procedural block, told apart into clock and resets.
struct Clocking {
    std::vector<EdgeEvent> edges; ///< as written; empty: not an edge-triggered block
    std::optional<EdgeEvent> clock;
    std::vector<EdgeEvent> resets;
    /// The `iff` conditions of the edges.
    std::vector<const slang::syntax::ExpressionSyntax*> conditions;
    /// The statement under the event control.
    const slang::syntax::StatementSyntax* body{nullptr};
    /// The `if` conditions that test the resets; reading a reset there is what
    /// makes it one and is not a use of its own.
    std::vector<const slang::syntax::SyntaxNode*> reset_tests;
    /// What runs outside reset: `body`, or the branch the resets leave.
    const slang::syntax::SyntaxNode* running{nullptr};
};

/// Reads `always @(posedge clk or negedge rst_n) if (!rst_n) ... else ...`.
/// With several edges, the resets are the ones the leading `if`s test and the
/// clock is the one left over; any other shape has edges but no clock.
/// @p is_signal tells a signal from a constant, by name.  @p scopes is of the
/// module, for all of its blocks.
Clocking read_clocking(const slang::syntax::ProceduralBlockSyntax& block,
                       const std::function<bool(std::string_view)>& is_signal,
                       ScopeNames& scopes);

/// Calls @p fn for each member of @p members and of the generate blocks in
/// them, with whether it is inside one.  Does not enter nested modules.
void for_each_module_item(
    const slang::syntax::SyntaxList<slang::syntax::MemberSyntax>& members,
    const std::function<void(const slang::syntax::MemberSyntax&, bool in_generate)>& fn);

/// Flops in a row that do nothing but pass a signal on:
/// `s1 <= d; s2 <= s1;`, `{s2, s1} <= {s1, d};` or `r <= {r[N-2:0], d};`.
struct FlopChainFact {
    std::string in;
    std::string out;
    std::string depth;
    std::string clock;
    std::string last; ///< the last register; `out` may be an assign of its last bit
};

/// The chains of two flops and more in @p module.
std::vector<FlopChainFact> read_flop_chains(const slang::syntax::ModuleDeclarationSyntax& module);

ModuleFacts read_module_facts(const slang::syntax::ModuleDeclarationSyntax& module);

bool is_assignment(slang::syntax::SyntaxKind kind);

/// The operators of `a ^ b ^ c ..`, the last one first; none for an assignment.
/// The parser limits every other nesting, but such a chain is as deep as it is
/// long: walk it with this and never by recursion.
std::vector<const slang::syntax::BinaryExpressionSyntax*>
operator_chain(const slang::syntax::ExpressionSyntax& expr);

/// Visits the operands of @p node in the order of the source.
template <typename Visitor>
void visit_operands(const slang::syntax::BinaryExpressionSyntax& node, Visitor& visitor) {
    const auto chain = operator_chain(node);
    if (chain.empty()) {
        node.left->visit(visitor);
        node.right->visit(visitor);
        return;
    }
    chain.back()->left->visit(visitor);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        (*it)->right->visit(visitor);
}

/// The tokens of @p node without comments or line breaks, a space only where
/// two words would run together.
std::string compact_text(const slang::syntax::SyntaxNode& node);

/// The same of the dimensions of a declaration, or of its type.
template <typename Dims> std::string compact_dimensions(const Dims& dims) {
    std::string out;
    for (const auto* dim : dims)
        out += compact_text(*dim);
    return out;
}

/// `logic`, `reg` or `bit`, which are one bit without dimensions.
bool is_bit_type(slang::syntax::SyntaxKind kind);

/// The value of a number as written, such as `3` or `4'd6`; none for one with
/// `x` or `z`, or that does not fit.
std::optional<int64_t> number_value(const slang::syntax::ExpressionSyntax& expr);
