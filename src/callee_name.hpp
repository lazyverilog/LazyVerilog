#pragma once

#include <slang/syntax/AllSyntax.h>

/// The token that names what a call calls, or an empty one.
inline slang::parsing::Token callee_name(const slang::syntax::ExpressionSyntax& callee) {
    using namespace slang::syntax;
    if (const auto* name = callee.as_if<IdentifierNameSyntax>())
        return name->identifier;
    if (const auto* member = callee.as_if<MemberAccessExpressionSyntax>())
        return member->name;
    if (const auto* scoped = callee.as_if<ScopedNameSyntax>())
        return scoped->right ? callee_name(*scoped->right) : slang::parsing::Token{};
    if (callee.kind == SyntaxKind::ConstructorName)
        return callee.as<KeywordNameSyntax>().keyword;
    return {};
}
