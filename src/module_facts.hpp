#pragma once

#include "syntax_index.hpp"

#include <slang/syntax/SyntaxFwd.h>
#include <slang/syntax/SyntaxNode.h>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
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
    /// What runs outside reset: `body`, or the last `else` behind the resets.
    const slang::syntax::SyntaxNode* running{nullptr};
};

/// Reads `always @(posedge clk or negedge rst_n) if (!rst_n) ... else ...`.
/// With several edges, the resets are the ones the leading `if`s test and the
/// clock is the one left over; any other shape has edges but no clock.
Clocking read_clocking(const slang::syntax::ProceduralBlockSyntax& block);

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

/// The tokens of @p node without comments or line breaks, a space only where
/// two words would run together.
std::string compact_text(const slang::syntax::SyntaxNode& node);
