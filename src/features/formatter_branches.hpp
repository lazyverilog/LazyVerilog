#pragma once

// Formatting a file with conditional directives one branch selection at a
// time.  See docs/superpowers/specs/2026-12-20-formatter-branch-runs-design.md.

#include "formatter_renderer.hpp"

#include <algorithm>
#include <vector>

namespace svfmt {

namespace branch_detail {

inline bool opens_chain(const Tok& t) {
    using SK = slang::syntax::SyntaxKind;
    return t.lex.is_directive &&
           (t.lex.directive_kind == SK::IfDefDirective || t.lex.directive_kind == SK::IfNDefDirective);
}
inline bool next_branch(const Tok& t) {
    using SK = slang::syntax::SyntaxKind;
    return t.lex.is_directive &&
           (t.lex.directive_kind == SK::ElsIfDirective || t.lex.directive_kind == SK::ElseDirective);
}
inline bool closes_chain(const Tok& t) {
    return t.lex.is_directive && t.lex.directive_kind == slang::syntax::SyntaxKind::EndIfDirective;
}

} // namespace branch_detail

// The runs a file needs: one presence mask per branch selection (mask[i]:
// token i is in the run), in run order, duplicates dropped.  Empty when the
// file takes one run: no conditional directive, improper nesting, a
// format-off region inside a chain (it can swallow a directive), or more than
// `max_runs` selections.
//
// A chain is one `ifdef/`ifndef ... `endif; its branches are numbered from 0
// at each `elsif/`else, and a chain without `else has one more, empty,
// branch.  A chain's level is its nesting depth.  A run picks one index per
// level and every chain at that level takes that branch (none if it has
// fewer), so N chains side by side take as many runs as the widest of them,
// not the product (clang-format's order).  A chain's directives are in every
// run its chain is in.
inline std::vector<std::vector<bool>> branch_runs(const TokenStream& tokens, size_t max_runs = 16) {
    using namespace branch_detail;
    struct Open { size_t branch; bool has_else; };
    std::vector<Open> stack;
    std::vector<size_t> count; // per level: the most branches a chain there has
    bool any = false;
    for (const Tok& t : tokens) {
        if (opens_chain(t)) {
            stack.push_back({0, false});
            any = true;
        } else if (next_branch(t)) {
            if (stack.empty() || stack.back().has_else)
                return {};
            ++stack.back().branch;
            stack.back().has_else = t.lex.directive_kind == slang::syntax::SyntaxKind::ElseDirective;
        } else if (closes_chain(t)) {
            if (stack.empty())
                return {};
            const size_t level = stack.size() - 1;
            const size_t branches = stack.back().branch + 1 + (stack.back().has_else ? 0 : 1);
            if (count.size() <= level)
                count.resize(level + 1, 0);
            count[level] = std::max(count[level], branches);
            stack.pop_back();
        } else if (!stack.empty() && t.lex.is_format_off_marker) {
            return {};
        }
    }
    if (!any || !stack.empty())
        return {};
    size_t total = 1;
    for (size_t c : count) {
        total *= c;
        if (total > max_runs)
            return {};
    }

    std::vector<std::vector<bool>> runs;
    std::vector<size_t> idx(count.size(), 0);
    for (size_t r = 0; r < total; ++r) {
        // Mixed radix, level 0 most significant.
        size_t rest = r;
        for (size_t l = count.size(); l-- > 0;) {
            idx[l] = rest % count[l];
            rest /= count[l];
        }
        std::vector<bool> mask(tokens.size(), false);
        // live[l]: the chain open at level l is present and in its selected
        // branch, so the tokens at depth l + 1 are present.
        std::vector<size_t> branch;     // current branch of each open chain
        std::vector<bool> chain_present; // each open chain is present
        auto inside_live = [&] {
            for (size_t l = 0; l < branch.size(); ++l)
                if (!chain_present[l] || branch[l] != idx[l])
                    return false;
            return true;
        };
        for (size_t i = 0; i < tokens.size(); ++i) {
            const Tok& t = tokens[i];
            if (opens_chain(t)) {
                const bool present = inside_live();
                branch.push_back(0);
                chain_present.push_back(present);
                mask[i] = present;
            } else if (next_branch(t)) {
                ++branch.back();
                mask[i] = chain_present.back();
            } else if (closes_chain(t)) {
                mask[i] = chain_present.back();
                branch.pop_back();
                chain_present.pop_back();
            } else {
                mask[i] = inside_live();
            }
        }
        if (std::find(runs.begin(), runs.end(), mask) == runs.end())
            runs.push_back(std::move(mask));
    }
    return runs;
}

// Every formatting caller enters here: format_source() and the test
// harnesses, so they all test what a user gets.
inline void format_tokens(TokenStream& tokens, const FormatOptions& opts) {
    run_format_passes(tokens, opts);
}

} // namespace svfmt
