#pragma once

// Formatting a file with conditional directives one branch selection at a
// time.  See docs/superpowers/specs/2026-12-20-formatter-branch-runs-design.md.

#include "formatter_lexer.hpp"
#include "formatter_renderer.hpp"

#include <algorithm>
#include <set>
#include <vector>

namespace svfmt {

namespace branch_detail {

using SK = slang::syntax::SyntaxKind;

inline bool opens_chain(SK k) { return k == SK::IfDefDirective || k == SK::IfNDefDirective; }
inline bool next_branch(SK k) { return k == SK::ElsIfDirective || k == SK::ElseDirective; }
inline bool closes_chain(SK k) { return k == SK::EndIfDirective; }

// Calls f(kind) for each conditional directive the token stands for, in
// order: a directive token is one; a format-off region is the ones it hides.
template <class F> void for_each_directive(const Tok& t, F&& f) {
    if (!t.lex.hidden_directives.empty()) {
        for (const SK k : t.lex.hidden_directives)
            f(k);
    } else if (t.lex.is_directive) {
        const SK k = t.lex.directive_kind;
        if (opens_chain(k) || next_branch(k) || closes_chain(k))
            f(k);
    }
}

} // namespace branch_detail

// The runs a file needs: one presence mask per branch selection (mask[i]:
// token i is in the run), in run order, duplicates dropped.  Every selection
// gets its run, however many there are.  Empty when the file has no
// conditional directive.  A chain still open at the end of the file is closed
// there, as if an `endif ended it.  An `else, `elsif or `endif with no open chain is
// a stray directive: a plain line, present wherever its code is.  A second
// `else in a chain starts one more branch, like an `elsif.
//
// A format-off region is one token laid out by none of the passes.  The
// conditional directives its text hides (those of a chain that opens or closes
// outside it) act where it stands, in order, like the directives they are: a
// region hiding an `else is that chain's `else, in every run of the chain.
// A chain that opens and closes inside it is text.
//
// A chain is one `ifdef/`ifndef ... `endif; its branches are numbered from 0
// at each `elsif/`else, and a chain without `else has one more, empty,
// branch.  A chain's level is its nesting depth.  A run picks one index per
// level and every chain at that level takes that branch, or its last one if
// it has fewer (so every run is code that compiles: a chain without `else
// takes its empty branch), so N chains side by side take as many runs as the
// widest of them, not the product.  A chain's directives are in every run
// its chain is in.  A run steps only the levels a present chain reaches, and
// a level only as far as its widest present chain (a narrower one already
// takes its last branch), so each step yields a new selection.  Nested
// chains multiply selections: every one is laid out, so deep nesting with
// several multi-way chains per level costs time in proportion.
//
// `exhaustive` steps every index combination instead; tests compare the two.
inline std::vector<std::vector<bool>> branch_runs(const TokenStream& tokens, bool exhaustive = false) {
    using namespace branch_detail;
    struct Open { size_t branch; bool has_else; };
    std::vector<Open> stack;
    std::vector<size_t> count; // per level: the most branches a chain there has
    std::vector<size_t> opener;  // the opening event of each open chain
    // Directive events are numbered in token order, a region's in the order it
    // hides them; the second pass numbers them the same way.
    std::vector<size_t> branches_of; // per opening event
    bool any = false;
    auto close_chain = [&] {
        const size_t level = stack.size() - 1;
        const size_t branches = stack.back().branch + 1 + (stack.back().has_else ? 0 : 1);
        if (count.size() <= level)
            count.resize(level + 1, 0);
        count[level] = std::max(count[level], branches);
        branches_of[opener.back()] = branches;
        stack.pop_back();
        opener.pop_back();
    };
    // An `else, `elsif or `endif with no open chain is a stray directive.
    auto count_event = [&](SK dk) {
        any = true;
        const size_t event = branches_of.size();
        branches_of.push_back(0);
        if (opens_chain(dk)) {
            stack.push_back({0, false});
            opener.push_back(event);
        } else if (stack.empty()) {
            return;
        } else if (next_branch(dk)) {
            ++stack.back().branch;
            if (dk == SK::ElseDirective)
                stack.back().has_else = true;
        } else {
            close_chain();
        }
    };
    for (const Tok& t : tokens)
        for_each_directive(t, count_event);
    if (!any)
        return {};
    while (!stack.empty())
        close_chain();

    std::vector<std::vector<bool>> runs;
    std::set<std::vector<bool>> seen;
    // Mixed radix over the levels, level 0 most significant.
    std::vector<size_t> idx(count.size(), 0);
    // A chain open at the token a run is at.
    struct RunChain {
        size_t branch;   // the branch the token is in
        size_t selected; // the branch the run takes
        bool present;    // the chain is in the run
        bool dead() const { return !present || branch != selected; }
    };
    std::vector<RunChain> open;
    for (bool more = true; more;) {
        size_t used = 0; // levels below this held a present chain
        // reach[l]: the most branches a present chain at level l has.
        std::vector<size_t> reach(count.size(), 0);
        std::vector<bool> mask(tokens.size(), false);
        open.clear();
        // The open chains that are dead, kept as a count since every token
        // asks: it is present if there is none.
        size_t dead = 0;
        auto inside_live = [&] { return dead == 0; };
        // One directive event: its token's mask if it is the token's first.
        size_t event = 0;
        auto apply = [&](SK dk) {
            const size_t id = event++;
            if (opens_chain(dk)) {
                const bool present = inside_live();
                const size_t level = open.size();
                open.push_back({0, std::min(idx[level], branches_of[id] - 1), present});
                dead += open.back().dead();
                if (present) {
                    used = std::max(used, level + 1);
                    reach[level] = std::max(reach[level], branches_of[id]);
                }
                return present;
            }
            if (open.empty()) // stray: a plain line, present wherever its code is
                return inside_live();
            const bool present = open.back().present;
            dead -= open.back().dead();
            if (next_branch(dk)) {
                ++open.back().branch;
                dead += open.back().dead();
            } else {
                open.pop_back();
            }
            return present;
        };
        for (size_t i = 0; i < tokens.size(); ++i) {
            bool first = true;
            for_each_directive(tokens[i], [&](SK dk) {
                const bool m = apply(dk);
                if (first)
                    mask[i] = m;
                first = false;
            });
            if (first)
                mask[i] = inside_live();
        }
        if (seen.insert(mask).second)
            runs.push_back(std::move(mask));
        // Levels from `used` on held no present chain, and at a level an
        // index past its widest present chain's last branch selects that
        // same branch: either way the same run.  Step the deepest level that
        // can still change the selection.
        more = false;
        if (exhaustive) {
            used = count.size();
            reach = count;
        }
        for (size_t l = used; l-- > 0;) {
            std::fill(idx.begin() + static_cast<std::ptrdiff_t>(l) + 1, idx.end(), 0);
            if (idx[l] + 1 < reach[l]) {
                ++idx[l];
                more = true;
                break;
            }
            idx[l] = 0;
        }
    }
    return runs;
}

// The run that owns each token: the first run it is in.  A conditional
// directive's is the first run it is in together with the token after it,
// since the gap after it (`` `else // 32bit ``) is decided there: `` `else ``
// is in run 0 too, but followed by `` `endif ``.  The merged stream takes a
// token's layout and its non-index facts from its owner.
inline std::vector<size_t> branch_run_owners(const TokenStream& tokens, const std::vector<std::vector<bool>>& runs) {
    std::vector<size_t> owner(tokens.size(), npos);
    for (size_t i = 0; i < tokens.size(); ++i) {
        const bool directive = is_conditional_preprocessor_directive(tokens[i]) && i + 1 < tokens.size();
        for (size_t r = 0; r < runs.size() && owner[i] == npos; ++r)
            if (runs[r][i] && (!directive || runs[r][i + 1]))
                owner[i] = r;
        for (size_t r = 0; r < runs.size() && owner[i] == npos; ++r)
            if (runs[r][i])
                owner[i] = r;
    }
    return owner;
}

// Writes what each format-off region means for the blocks around it: its body is
// read as the code it is, by the passes that read all other code.  Of a
// conditional in it the first branch counts, as the code after it is written for:
// `` `ifdef A module top(input a); `else module top(input b); `endif `` opens one
// module.
inline void read_regions(TokenStream& tokens, const FormatOptions& opts) {
    for (Tok& t : tokens) {
        if (!t.lex.is_disabled_region_body)
            continue;
        TokenStream body = TokenCollector(t.lex.text, opts, TokenCollector::Regions::Read).collect();
        if (const auto runs = branch_runs(body); !runs.empty()) {
            TokenStream first;
            for (size_t i = 0; i < body.size(); ++i)
                if (runs[0][i]) {
                    first.push_back(std::move(body[i]));
                    first.back().lex.branch_resolved = is_conditional_preprocessor_directive(first.back());
                }
            body = std::move(first);
        }
        t.immutable.region_edges = SyntaxPass().run(body);
    }
}

// Every formatting caller enters here: format_source() and the test
// harnesses, so they all test what a user gets.
//
// A file with conditional directives is laid out once per branch run
// (branch_runs()): each run's copy of the stream holds one branch of every
// chain, so the layout passes see code as it compiles.  A token takes its
// layout from the first run it is in, and so do its facts that hold no token
// index (roles, bracket kinds, depths, items).  Alignment and blank lines then run
// once over the merged lines, after SyntaxPass has recomputed the facts that
// hold indices for the whole stream (the renderer and AlignPass read them).
// A run that owns no token is not laid out: nothing would read it (N nested
// chains without `else have N such runs).
// `runs_out`, if given, receives each run's laid-out stream (for --log), an
// empty one for a run that is not laid out.
inline void format_tokens(TokenStream& tokens, const FormatOptions& opts,
                          std::vector<TokenStream>* runs_out = nullptr) {
    read_regions(tokens, opts);
    const std::vector<std::vector<bool>> runs = branch_runs(tokens);
    if (runs.empty()) {
        run_format_passes(tokens, opts);
        return;
    }
    const std::vector<size_t> owner = branch_run_owners(tokens, runs);
    std::vector<bool> owns_token(runs.size(), false);
    for (const size_t r : owner)
        if (r != npos)
            owns_token[r] = true;
    // For a continuation or list line: the line above it in its owning run,
    // and that line's column there.
    std::vector<size_t> above(tokens.size(), npos);
    std::vector<int> above_column(tokens.size(), -1);
    // The facts each token's owning run gave it that hold no token index.
    struct RunFacts {
        TokenRole role;
        BracketKind bracket;
        int paren_depth, bracket_depth, brace_depth;
        ItemKind item_kind, member_kind;
        uint16_t item_level, block_level;
        ItemBody item_body;
        bool starts_item, in_clocking_block, in_property_expr, in_production, in_covergroup,
            in_modport, in_outer_unit, in_expression_bracket;
    };
    std::vector<RunFacts> facts(tokens.size());
    // Every run lays its tokens out from the input's own metadata, not from
    // what an earlier run wrote to the tokens the two share.
    std::vector<MutableData> input;
    input.reserve(tokens.size());
    for (const Tok& t : tokens)
        input.push_back(t.mutable_);
    for (size_t r = 0; r < runs.size(); ++r) {
        if (!owns_token[r]) {
            if (runs_out)
                runs_out->emplace_back();
            continue;
        }
        const std::vector<bool>& present = runs[r];
        TokenStream run;
        std::vector<size_t> full; // run index -> index in `tokens`
        for (size_t i = 0; i < tokens.size(); ++i) {
            if (!present[i])
                continue;
            run.push_back(tokens[i]);
            run.back().mutable_ = input[i];
            full.push_back(i);
            if (is_conditional_preprocessor_directive(run.back()))
                run.back().lex.branch_resolved = true;
        }
        run_layout_passes(run, opts);
        RenderTrace trace;
        render_tokens(run, &trace);
        auto remap = [&](size_t k) { return k < full.size() ? full[k] : npos; };
        for (size_t k = 0; k < run.size(); ++k) {
            const size_t i = full[k];
            if (owner[i] != r)
                continue;
            MutableData m = run[k].mutable_;
            // A continuation or list line: remember the line above it in
            // this run (directives aside) and where that line started.
            const bool starts = k > 0 && trace.line[k] >= 0 && trace.line[k] != trace.line[k - 1];
            if (starts && (m.wrap.continuation || m.wrap.line_indent >= 0)) {
                for (size_t j = k; j-- > 0;) {
                    const bool line_start = j == 0 || (trace.line[j] >= 0 && trace.line[j] != trace.line[j - 1]);
                    if (!line_start || is_conditional_preprocessor_directive(run[j]) || is_passthrough(run[j]))
                        continue;
                    above[i] = full[j];
                    above_column[i] = trace.column[j];
                    break;
                }
            }
            m.wrap.list_open = remap(m.wrap.list_open);
            m.wrap.indent_anchor = remap(m.wrap.indent_anchor);
            m.indent.anchor_token = remap(m.indent.anchor_token);
            tokens[i].mutable_ = m;
            const SyntaxFacts& s = run[k].immutable.syntax;
            facts[i] = {s.role,
                        s.bracket,
                        s.paren_depth,
                        s.bracket_depth,
                        s.brace_depth,
                        s.item_kind,
                        s.member_kind,
                        s.item_level,
                        s.block_level,
                        s.item_body,
                        s.starts_item,
                        s.in_clocking_block,
                        s.in_property_expr,
                        s.in_production,
                        s.in_covergroup,
                        s.in_modport,
                        s.in_outer_unit,
                        s.in_expression_bracket};
        }
        if (runs_out)
            runs_out->push_back(std::move(run));
    }
    // A continuation or list line is indented from the line it continues,
    // as its run placed that line.  That line can stand elsewhere in the
    // merged lines: owned by another run, or moved there (run 1 pairs a
    // chain's `else with an unrelated chain's empty branch, so `y = f(a,` is
    // not under `ifdef A's `if (x)` in run 1 but is in run 0).  Such a line
    // moves with the line above it.  A line that starts a statement does not.
    // The line above comes first, so a few rounds settle nested ones.
    std::vector<int> base(tokens.size());
    for (size_t i = 0; i < tokens.size(); ++i)
        base[i] = tokens[i].mutable_.indent.base_indent;
    for (int round = 0; round < 8; ++round) {
        RenderTrace merged;
        render_tokens(tokens, &merged);
        bool moved = false;
        for (size_t i = 0; i < tokens.size(); ++i) {
            const size_t a = above[i];
            if (a >= tokens.size() || merged.column[a] < 0)
                continue;
            const int indent = std::max(0, base[i] + merged.column[a] - above_column[i]);
            if (indent != tokens[i].mutable_.indent.base_indent) {
                tokens[i].mutable_.indent.base_indent = indent;
                moved = true;
            }
        }
        if (!moved)
            break;
    }
    // The merged SyntaxPass recomputes the facts that hold token indices
    // (matching tokens, enclosing opens, ...); every other fact is the
    // owning run's, which saw one branch of each chain -- depths too: a `{`
    // in each branch closed once after the chain would leave every later
    // token one brace deeper.  An item starts where its run started it; no
    // merged pass reads item_parent.
    SyntaxPass syntax;
    syntax.run(tokens, SyntaxPass::Items::Skip);
    size_t item_first = npos;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const RunFacts& f = facts[i];
        SyntaxFacts& s = tokens[i].immutable.syntax;
        s.role = f.role;
        s.bracket = f.bracket;
        s.paren_depth = f.paren_depth;
        s.bracket_depth = f.bracket_depth;
        s.brace_depth = f.brace_depth;
        s.item_kind = f.item_kind;
        s.member_kind = f.member_kind;
        s.item_level = f.item_level;
        s.block_level = f.block_level;
        s.item_body = f.item_body;
        s.starts_item = f.starts_item;
        s.in_clocking_block = f.in_clocking_block;
        s.in_property_expr = f.in_property_expr;
        s.in_production = f.in_production;
        s.in_covergroup = f.in_covergroup;
        s.in_modport = f.in_modport;
        s.in_outer_unit = f.in_outer_unit;
        s.in_expression_bracket = f.in_expression_bracket;
        if (f.starts_item)
            item_first = i;
        s.item_first = item_first;
        s.item_parent = npos;
    }
    SyntaxPass::mark_operand_comments(tokens); // from the roles just copied
    run_finish_passes(tokens, opts);
}

} // namespace svfmt
