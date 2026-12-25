# Review of partB2-design.md: CHANGE

The direction is right: input facts only, the search owns the break and what it does, whole statements, pinned branch runs. Six changes are needed before code, and the PR order changes.
[M] measured here (tools/reviewB2, existing binaries), [R] read, [A] argument.

## Must change
**1. PR 1 (d610480) brings back a defect until PR 9.** [M] ev/r.sv, limit 40: main and a7f7cfe lay the call out right; fmt-pc_d610480 breaks the list but leaves `x < 1;` and `}` at the statement's column. That is review 5's Important 2; 897755b fixed it, and the design folds that into PR 9. Corpus 0 does not show it. Move d610480 after PR 9 (or into it). Do not carry 897755b along: it patches the path PR 9 removes.

**2. The state limit is a wrong decision of its own, missing from the table.** At 10000 states ours goes greedy (kMaxStates, finish_greedily()). Clang does not: past 50,000 it compares states without their stack (`IgnoreStackForComparison`, UnwrappedLineFormatter.cpp:1500, LLVM main) and stays a best-first search. [R]
- st/x.sv: a call of 1000 `a + b * c + d + e` items and one long last item, limit 40. Longest line 39 at 500 items; at 1000, 42 on main and b6, 99 on b7. An instance of 3000 such items stays at 39, being searched line by line. [M]
- So PR 8 would give large instances the call's defect. Commit points at lists "broken for certain" cure instances with a forced list, not a Free list of 1000 items.
- Own PR before PR 8: replace the greedy finish by clang's cut-off, plus commit points. Test: the last item is laid out alike after 10 and after 3000 items, call and instance.

**3. dc083ae (PR 13) is wrong as written.** Its shortcut in finish_greedily(), `if (must == can) { id = from; continue; }`, takes one push for one choice. push() goes through place(), which also adds the other layouts of a list at its opener. Past the state limit every list is therefore kept Whole: the 99 above, against 42 on b6. [M; cause R] If any greedy path stays, the test is `nodes.size() == from + 1`. The commit's other lookups look independent of a+c and can go early.

**4. "One search is enough" needs a stricter premise.** The sound form [A]: the second read's layouts are a SUBSET of the first's, with equal costs, and contain the winner; then the winner wins again. Today it breaks at:
- **Feasibility.** can_break()/must_break() return true for a fixed start before they look at `no_line_break`, `no_line_break_in_operand` or the Whole layout, and `forced_` lets a list expand whatever its parent allows. The second read has layouts the first did not. Seen with prototype A: `x = g(g(a, /* c */ g(...)))` breaks after the outer `g(` in run 1 and gives `g(g(` in run 2. A chosen break after a comment must be possible exactly where a fixed one is, not only "do what a fixed one does".
- **Cost.** Do not make the fixed break 1000 cheaper: that reorders the queue and can flip ties. Charge both the same; on_new_line() already does where the position is a candidate.
- **The state limit** (item 2): fewer states in run 2 means another cut-off point.
- **Loops around the search.** break_long_lines() searches again after overflowing_blocks()/break_block(), and after joining kept breaks at no limit. These are retries like (a) and are not in the table. Whether a kept block breaks is a layout choice at its `{`; clang decides it in the state (formatChildren()). Add it as decision (h).
- [M] 1368 small expressions with comments, limit 40, prototype A: 221 unsettled; in 28 the breaks differ, not only columns. b7: 0. Use nset.py as a gate for PR 12.

**5. Without the line-by-line path, every shape needs a layout.** The design lists opaque tokens only. Also refused today [R]:
- solve() returns no plan for a fixed break inside a bracket the search does not break in: `@(posedge a, // c`, gate terminals.
- searchable() refuses fixed lines inside struct, enum and other bodies, and two items of one level on a line (statement-holding macro arguments).
Give each an owner before the fallback goes: bodies are child blocks (laid out on their own, the statement sees the `}`), as `bodies` does for constraint blocks; every other bracket takes a fixed break at its own indent.
- Opaque text needs TWO widths: the first line's (does it fit here) and the last line's (where the next token stands). "The width of their last line" misses an overflow of the first line of `a + /* long` / `x */ b`.
- Non-ANSI port rows packed to a maximum length are not "one item per line". Keep them as fixed starts, or name a layout for them.

**6. PR 10: make "no layout" impossible, not handled.** "It must then keep the first run's" is undefined for tokens the first run did not have. Clang gives up there and formats nothing (UnwrappedLineFormatter.cpp:1516). [R] Instead:
- Precedence: line ends that must be (a `//`, a directive), then the pin, then every rule (structural, `?`/`:`, operand).
- Pin a list's LAYOUT at its opener, not only single breaks; new items of a later branch follow it, and may run past the limit.
- Then each position always has one move. Assert it: must_break() implies can_break(). Without pins that is false today: a `:` that must break under `no_line_break` is a dead state.

## The seven decisions
- a, c, d, f, g: real causes, right owners. d is only half named (item 5).
- b: right owner. Clang keeps `{1, 2}` inside a lambda beside a `//` and beside a `/* c */` alike. [M]
- e: right cause. The visible fault, no break after a comment that starts its segment, goes with it.
- Missing: the state limit (item 2), the block retry (h), and this one: **a comment at the start of its line with code after it.** Clang keeps `/* a */ x = 1;`, and `/* a */ /* b */ x = 1;` too, on one line; main and b7 give each comment a line. [M] The design's "two facts" imply clang's form, but no PR says so. Ruling 1 is the same decision (own-line role plus `continues_own_line_run`): one PR for both, before PR 11.

## Ruling 2 does not hold as written
Clang does NOT join `else` / blank line / `if`. It keeps the blank line and puts `if (b)` one continuation indent in, in C++ and in Verilog; without the blank line it joins. Prototype C's output is clang's. [M: k6/else.cpp, k6/el.v] So by the ruling's own condition drop the `else if` rule from PR 6, and C's "wrong" corpus file is right.

## One path, one place?
Yes for comments once items 4-6 are in. Left over otherwise: the two retry loops and the bodies. PR 8 leaves two paths until PR 9, which is fine if PR 9 follows directly.

## Commit points for 2000 ports
Workable, with these conditions [A]:
- A commit is exact only where every queued layout must pass through ONE state. So the list and every level around it have a single allowed layout and column; a forced list inside a Free one is not enough.
- A list's own line start must reset that level (`contains_line_break`, `break_before_parameter`), or an item's inner breaks leave two states. Clang resets similarly. Then the first node popped there is the cheapest: clear the queue and restart the count.
- Free lists: once the flat list overflows after its first item, Broken should always beat Whole (every token stands further left, and an excess column costs 1,000,000), so such a list can be treated as certain. Prove it with a test comparing against the full search.
- searchable()'s std::find over `skipped` per token is quadratic once statements are whole; use a flag per token.

## Gates
The corpus says almost nothing about comments: in 1376 files (285,731 lines), 7 lines have code after a block comment that starts the line, and 8 end with a block comment after code; no comma is followed by a comment and code. [M] "Corpus 0" is weak evidence for PRs 4, 11 and 12. Add a corpus with comments injected at token gaps: settles in one run, no new line past the limit against main, and `/* c */` at a line end laid out as `//` there (propf.py).

## PR order I would use
1. abded6a; 91d328d; 260ac58's own-line half; b412df3
2. dc083ae without the shortcut; f without the `else if` rule; b
3. NEW: state limit as clang, with commit points and their test
4. PR 8 in steps: instances, then parameters/ports/modports, then enum
5. PR 9 with child blocks, both widths and (h); then d610480
6. PR 10 with the precedence above
7. NEW: own-line comment with code after it, and runs (ruling 1); then PR 11; then PR 12
Each stands alone except d610480 (needs PR 9). Splitting PR 8 keeps each cost comparison readable.

## Findings of reviews 5 and 6
Covered: R5 Important 1 (PR 12), R5 Important 2 (PR 9, but see item 1), R6 Important 1 (PRs 4 and 11), R6 Important 2 (PRs 8 and 12), the Minors (PRs 7, 11, 12). **Not covered:** event lists, port rows and `logic a, /* c */ b` never break for length (k6/f.sv, still past 40 on b7; clang breaks declarators). Say whether they join PR 8 or stay as they are.

## Not checked
Nothing was built or prototyped: the cut-off, commit points, pins and the Free-list claim are arguments. The dc083ae cause is from code and the b6/b7 difference. Prototype B/C corpus numbers and the 165/11 unsettled files are the author's. 2069, 2231 and 209 were not traced. Clang source is LLVM main, the binary 23.1.8.
