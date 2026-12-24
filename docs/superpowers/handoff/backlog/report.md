# Line breaker backlog: report

Worktree `C:/Users/g1004/dev/lv-wt/line-breaker`, branch `fix/line-breaker-backlog`, on top of 728ea11 (spec). Nothing is pushed.

## Commits

| commit | goal |
|---|---|
| cf998df fix(formatter): a stream's operand braces follow any slice size | 8 |
| 7b7ec14 test(formatter): pin the macro row with operators and the raw previous token | 7, 5 |
| 7c66bd7 fix(formatter): a case item statement led by an attribute follows the label rule | 3 |
| 67edef5 fix(formatter): a case item's labels break one per line when they overflow | 2 |
| 06267ea fix(formatter): a statement block inside parentheses breaks as a lambda body | 1 |
| 72231f2 docs(formatter): why the search's two scope limits stay | 6 |
| 28a282f docs(formatter): case label lists and constraint blocks in parentheses | docs (options.md) |

## Each goal

### 1. `with { ... }` in parentheses (done, but one decision differs from the spec)
- New WrapPass fact `WrapMetadata::breaks_block`, written by `WrapPass::mark_broken_blocks()` at the start of `run()`. It applies to a statement-block `{` inside parentheses. The block is broken in these cases:
  - **No limit:** the user broke a line after the `{`, after one of its own `;`, or before the `}`.
  - **With a limit:** it holds more than one statement, or it holds one statement that does not fit. "Does not fit" means the item's line, joined, runs past the limit by the block's `}`.
  - **Nested:** a block directly inside a broken block is broken too.
- A broken block is laid out like a block outside parentheses: `{` ends its line, each `;` ends its line, and `}` starts its own line. `is_in_inline_brace_block()` returns false for it, so a `dist {}` inside it also expands, as it does outside parentheses.
- New fixtures: `with_block` (limit 40) and `with_block_nolimit` (limit 0). Two regression tests had expected the half-broken output `b > 2; })`; they now expect `}` on its own line.
- **Decision (differs from the spec):** the spec says that with a limit "a block that does not fit breaks". clang-format 23 does not do that for lambdas. With any limit it breaks a lambda body of **more than one statement even when it fits**: `g([&] { a(); b(); });` becomes 4 lines at limit 80. It joins a one-statement body only when it fits. I followed clang. In drift this turns `void'(randomize(delay) with { delay >= 0; delay < 32; });` (cva6 tb, which fits at 100) into 4 lines. **Cost if wrong:** one condition in `mark_broken_blocks()`. Changing `statements > 1 ||` to the fit test alone gives the spec's rule.
- **Not unified with blocks outside parentheses:**
  - Outside parentheses, a block still always breaks. With no limit, clang would keep a user's one-line lambda. Changing that would alter default output where the user did not break anything, which the non-goals forbid.
  - `constraint c { ... }` blocks are also unchanged (they already always break). clang treats a function body that way.
- **Known difference, pre-existing:** a broken block that opens on a continuation line indents its body from the statement's indent. clang indents it from the line the block opens on. Example: `rand_success =` / `std::randomize(x) with {` / `x < 10;`, where clang would indent `x < 10;` 2 columns further. This already happened outside parentheses. Inside parentheses it now also appears at a limit (`if (a && // c` / `... randomize(v) with {`). It is an IndentPass change and I left it out.

### 2. Case label lists (done)
- `SegmentSearch::mark_case_labels()` handles the labels after the first one (`label_start_`). As with the statement-line rule, the search does not choose these breaks. They break, one label per line at the item's column, when either:
  - a fixed break lies between two labels (a `//` comment, or with no limit the user's break), or
  - the labels' line, through the `:` and a `begin` that follows it, runs past the limit.
- The statement rule then applies on the last label's line.
- With no limit, `keeps_input_break()` now also keeps a break after a label comma (`separates_case_labels()`: a comma in the CaseItem part at the item's own bracket level). One user break therefore breaks all the labels, as any list does.
- Fixtures: `case_labels` and `case_labels_nolimit`. `case_item_stmt` was updated: its wide label rows now break, and its header comment says so.
- Consumer-guard invariant: one sanctioned `++p` was added for `mark_case_labels`.

### 3. Attribute before a case item statement (done)
- `can_break_before()` refused every break that touched an attribute. It now refuses only a break inside an attribute, between stacked attributes, or after one. The line may break before the attribute (`L:` / `(* full_case *) case (s)`).
- The item's first token is the attribute's `(`, and that token carries `item_body`, so the "owns a body" rule works unchanged.
- Fixture: `case_item_attribute`.
- Side note: `SEL_C: (* full_case *) y = a + b + c;` at limit 50 now breaks after `=`. Without the attribute it breaks after the second `+`. That is a separate quirk in how the expression is shaped when an attribute leads it; it is not the label rule, and I left it.

### 4. `inside {` / `dist {` column (not done; reported)
I did not change this, because the goal's premise does not hold:
- The spec's target column 13 is what clang's **Verilog** mode prints. That mode reads `x inside {` as a name followed by a braced init, so it continues from the line start.
- Read as a braced list after a binary operator (C++ `b = x < {` / `1, 2}`, ColumnLimit 0), clang puts the items at the `{` column + 4. That is `LastSpace` = the column of the token after a non-assignment binary operator, then + `ContinuationIndentWidth`. clang does the same after `x + f(` for a call.
- Today we print 17 (the operand's column + 4). Following clang means 26, **further right**, not left as the spec says.
- The shape only appears with no limit, after a user's break right after the `{`. With a limit, our output already matches clang: it breaks before `{` and never right after it. So the change would be default-only, and goal 4 is not one of the non-goals' allowed default changes.
- Doing it would mean adding clang's `LastSpace` to `ParenState` for every hanging-list layout after an operator, hanging calls included. That is wider than this goal.
- The owner needs to decide.

### 5. Raw previous token in penalties (already true; test added)
- `split_penalty()` already reads the raw previous token (`left = right - 1`, and the comment branch at 4587 costs 1000). New unit test: in `x = a + /* c */ b`, the break after the comment costs 1000 and the break before it (Left `+`) costs 13.
- **Real difference I found, not fixed:** clang may break *before* an inline block comment that has code after it on its line. For example, at limit 40 clang gives `aaaa + bbbb +` / `/* c */ cccc;`, and we give `bbbb + /* c */` / `cccc;`.
  - That is `canBreakBefore`, not the penalty.
  - Allowing it would put the comment at the start of a line, and the next run reads it as an OwnLine comment (`starts_original_line`). It would then get its own line, so the output would not be idempotent.
  - Fixing it needs a change in comment classification (SyntaxPass), which is outside this goal.

### 6. The search's two scope limits (left in place; commented)
I probed both:
- `if (a && // c` / `long...`
- a broken list in a condition
- a multi-line block comment in a condition or grouping
- a broken `with` block in a condition

None changed output, and the limits were not what stopped a break in any of them. A segment starts inside a control header only when its statement is not searched whole. The line that blocks the search then blocks it inside a grouping too.

"One item per level" is clang's model. Its main remaining source was a kept multi-statement inline block, which goal 1 now breaks.

Both comments say why the limits stay. One correction: commit 72231f2 says "lifting either changed no output", but I did not build a lifted version. What I checked is that in every probe the limit was not the reason for the result.

### 7. Macro row (pinned)
Fixture `macro_row_operators` (limit 50): each `` `X(..) `` sits at the column after `assign y =`. This matches clang's `y = X(..) +` / `X(..) +` / `X(..);`.

### 8. Stream spacing (done)
- New SyntaxPass role `TokenRole::StreamOperand`: the first `{` after the stream operator, crossing any slice size's brackets whole. SpacingPass gives it 0 spaces.
- `{<<(W + 1){x}}`, `{<<p::N{x}}` and `{<<W[1]{x}}` now print like `{<<8{x}}`.
- New regression test. No corpus file has the shape, so there is no drift from this goal.

## Tests
- `[line-breaker]`: all pass (646 assertions, 22 cases).
- `[formatter]`: all pass (732 cases) after the two expectation updates.
- Full `ctest -j3`: result is in the summary at the end of this file.
- New fixtures: `macro_row_operators`, `case_item_attribute`, `case_labels`, `case_labels_nolimit`, `with_block`, `with_block_nolimit`. New tests: stream slice-size regression, raw-previous-token penalties.

## Drift (1296 files; old = `fmt-main-d63b323.exe`, new = final build)

| config | files differing | refused | non-idempotent | over-limit lines old -> new | excess cols old -> new |
|---|---|---|---|---|---|
| default | 46 | 0 | 0 | 0 -> 0 | 0 -> 0 |
| all_align (limit 100) | 37 | 0 | 0 | 2293 -> 2195 | 67010 -> 42733 |
| limit 60 | 50 | 0 | 0 | 25819 -> 25688 | 526632 -> 497945 |

Changed hunks by shape (rough classifier, `backlog/classify.py`):

| config | labels | blocks | stream | other |
|---|---|---|---|---|
| default | 76 | 28 | 1 (only collateral) | 2 |
| all_align | 38 | 36 | — | 3 |
| limit 60 | 74 | 39 | — | 4 |

The "other" hunks are the same two shapes, recognised in another form.

Changed shapes, one real example each:
1. **Default: user-broken labels kept, one per line** (goal 2). cva6 `store_unit.sv`: the source had `SW, HSV_W, ... AMO_MAXW,` / `AMO_MINW, AMO_MAXWU, AMO_MINWU:`.
   - Before: one line of about 160 columns.
   - After: one label per line, `AMO_MINWU: endian_data[31:0] = ...;`.
   - Labels the user packed several to a line become one per line, as a list the user broke does.
2. **Limit: overflowing labels, one per line** (goal 2). cv32e40p trace, limit 60: `INSTR_CVADDH, INSTR_CVADDSCH, ... INSTR_CVADDSCIB: begin` becomes 6 lines, with `INSTR_CVADDSCIB: begin` last.
3. **A `//` comment between labels breaks every label** (goal 2). cv32e40p `decoder.sv` (all_align, limit 60): `7'b0000000, 7'b0000001, 7'b0000010, 7'b0000011, // Register ...` becomes one label per line, with the comment after the 4th.
4. **Default: a user-broken block inside parentheses keeps its lines** (goal 1). ibex `prim_lfsr.sv`: the source `` `ASSERT_I(..., std::randomize(x) with { `` / `x dist {0:/7, 1:/3};})` becomes `with {` / `x dist {` / `0 :/ 7,` / `1 :/ 3` / `};` / `})`. The nested `dist` expands as it does outside parentheses.
5. **Limit: multi-statement block in parentheses always breaks** (goal 1, the clang decision). cva6 `tb_amoport.sv` (all_align): `void'(randomize(delay) with { delay >= 0; delay < 32; });` becomes `with {` / `delay >= 0;` / `delay < 32;` / `});`.
6. **A macro argument's `{ ... }` block** (goal 1). cva6 `uvme_cva6_reset_vseq.sv`: `` `uvm_do_on_with(req, seqr, { a == 1; b == 2; c == 3; }) `` becomes the macro head line ending `{`, one constraint per line, then `})`.
   - In default this only happens when the user broke it.
   - At a limit it happens always. Before, the macro arguments were broken one per line around a 150-column block.

## Concerns
- **Goal 1, multi-statement rule:** clang's rule (break even when it fits) contradicts the spec's text. It needs the owner's choice; it is a one-line switch (see goal 1).
- **Goal 4 is not done:** the target column in the spec comes from clang misreading Verilog. The correct clang answer moves the items further right, and it only shows with no limit.
- **Goal 5:** our break-before-comment behaviour differs from clang (canBreakBefore). Matching it needs a comment-role change.
- **Inner indent of a broken block on a continuation line** differs from clang. This is pre-existing, and it is now reachable inside parentheses.
- **Coordinator's note about `/tmp`:** early in the session I ran `cp g3/lazyverilog.toml /tmp/ 2>/dev/null` by mistake. When I checked later, `/tmp/lazyverilog.toml` no longer existed. If it was the file that broke other sessions' tests, it came from that command. Every probe since then is under `backlog/`.

## ctest
Full `ctest --test-dir build -j3`: 100% passed, 1927/1927 (184 s).

## Fix round 1

The review found the build NEEDS_FIXES (review.md). Three commits on top of 28a282f:

- b5d9cd8 fix(formatter): statement blocks in parentheses are decided innermost first (C1, I1, I2)
- 4a49c8e fix(formatter): the search lays out a statement around a block in parentheses (I3, I4, M2)
- 953e439 docs(formatter): say what was checked for the search's limits and which breaks keep a block broken (M1, M3, M4)

### Findings

**C1 and I1. Nested blocks.**
- Fix: `mark_broken_blocks()` now decides blocks in the order they close, so the innermost goes first. A broken block marks the statement block that holds it broken too, even across a `(`. A second, outermost-first pass then breaks every block directly inside a broken one.
- Also at a limit: a block whose statement takes several lines (a nested block, or a control with a brace-less body) breaks. clang does the same: it breaks `foo([&] { if (a) { b; } })` and `foo([&] { if (a) b; })` at 80.
- Tests: fixtures `with_block_nested` (limit 80, the reviewer's g1b cases plus `if`/`else`/`foreach`) and `with_block_nested_nolimit` (the g1c case). Both failed first.
- Result: the reviewer's probes `review/{nl,l80,l40,lx}/g*.sv` are all idempotent. g1c now gives the full broken layout on the first run.

**I2. Statements after a nested `}`, and `} else {`.**
- Fix: new `at_statement_level()`. A token directly in a broken block follows the paren-depth-0 rules, which covers a nested `}` ending its line, `else` starting one, and the body rule for controls.
- The item parser crosses parentheses whole, so no item there owns a body. A brace-less body inside such a block therefore comes from a new SyntaxPass fact, `SyntaxFacts::nested_body`, written by `mark_nested_bodies()` from IfHeaderOpen/ForHeaderOpen/LoopHeaderOpen and `else`.
- I first computed the body in WrapPass. The consumer guard rejected that, which is why it moved to SyntaxPass.
- Bug found on the way: `body_of()` inside parentheses returned the enclosing statement's body, because it reads `item_first`. Inside a broken block only `nested_body` is read now.
- Tests: the two nested fixtures.
- Result: the ibex `ibex_mem_intf_response_seq_lib.sv` output now ends with `}` / `error == enable_error;` / `}) begin`.

**I3. The fit test.**
- Fix: a one-statement block is no longer judged before the search. It is kept on its line and stays whole in the search; at a limit nothing breaks inside it, which `brackets_allow_break()` already enforced.
- After the search, `overflowing_blocks()` reads the new `BreakPlan::placed`, which records each token's column and whether it starts a line. If the line holding the block, measured to where the line ends (so the `)`/`;` after the `}` count), runs past the limit, `break_block()` breaks it and the statement is searched again.
- If the search refuses the line, or finds no layout, a kept block on a line past the limit breaks as well.
- The 64-column head line had another cause. A broken block's `}` started a new statement, so the head line held a list that closed past its end, which the search could not break. Now `break_long_lines()` collects the statement through the block: the body is skipped and the `}` line is a fixed start. The body is then searched statement by statement (a recursive `statements()`). `searchable()` and `brackets_allow_break()` accept a broken block.
- Tests: new fixture `with_block_fit` (limit 40). It holds the reviewer's g1e and g1f cases, the `if` condition case, and a closers case: 39 columns up to the `}`, 41 with `);`, giving `assert (foo() with {` / `aaaaaaa < 1;` / `});`.
- Result: g1e gives `foo(` / `aaa,` / `bbb,` / `r.randomize() with { a < 1; }` / `);`, the same choice as clang. lx/g.sv at 45 breaks the block, and no line is over the limit.
- TDD caveat: I did not run this fixture against the pre-fix build before implementing. The failing shapes are the reviewer's recorded outputs.

**I4. Body indent.** Done as a general rule.
- In the search, the `{` of a broken block records the column of the line it opens on. Inside an `if`'s or `for`'s header the record is at least the column after the `(`, which is clang's NestedBlockIndent (ContinuationIndenter.cpp:1126 and 2420-2440). The `}` goes at that column.
- `break_long_lines()` then shifts the body by the difference, through the new `WrapMetadata::indent_shift`. `LineGeometry`, `assign_list_indents()` and CommentPass read it, and `IndentPass::run_lines()` adds it.
- Results match clang C++ at 40 and 80:
  - `if (aaa &&` / `bbb &&` / `r.randomize() with {` / body at 10 / `})` at 8.
  - `if (!req.randomize() with {` / body at 10 / `})` at 8.
  - `foo(` / ... / `r.randomize() with {` / body at 8 / `}` at 6 / `);`.
- Known difference, now noted in the `with_block` fixture header: `rand_success = std::randomize(x) with {` is at paren depth 0. It is a constraint block of the statement, not a block in parentheses, so its body still follows the statement indent. clang indents it from the continuation line. Changing that would touch the depth-0 constraint-block rules, which are outside this round.
- Two regression expectations moved to the new if-condition indent, each with a comment saying why: "inline constraint holding a line comment" and "continuation: a brace-body member".

**M1.** The comment on `brackets_allow_break()` now says only what the probes showed: the limit was not what refused a break, and no build with the header allowed was compared. The old commit message 72231f2 is left for the squash, as asked.

**M2. An argument after a broken block.**
- clang (LLVM, which bin-packs arguments) gives `foo(a, r.randomize([&] {` / ... / `}),` / `c);`, with `c` aligned after `foo(`, at both 40 and 80.
- We now break before the argument. The `}` is a fixed start inside a list item that is not the last, so the list takes its broken layout: `foo(` / `a,` / `r.randomize() with {` / ... / `},` / `c` / `);`.
- It does not match clang's exact shape. Our lists have no bin-packed layout aligned after `(`, and adding one for this rare case would be a case-by-case exception. Reported rather than forced.

**M3.** The joined comment in `tests/test_formatter_line_breaker.cpp` is split back onto its own line.

**M4.** `options.md` now says which breaks keep a block broken with no limit: one right after `{`, after one of its own `;`, or before `}`. A break in the middle of a constraint keeps the block on one line. It also says that a block holding a broken block breaks, and where a broken block's lines stand.

### Tests
- `[line-breaker]`: all pass (658 assertions in 22 test cases; the 3 new fixtures run inside the fixture test case).
- `[formatter]`: all pass.
- Full `ctest --test-dir build -j3`: 1926 of 1927 passed on the final run. The one failure was "definition: unresolvable identifier stays fast on a large project", a timing test outside the formatter, and it passes when run alone. The run before that had the same kind of failure in "project index: an edit's include fanout does not scale with the project", which also passes alone. Both look like load from `-j3`.
- `invariant: consumers do not classify tokens` passes. It needed one sanctioned entry, `{"past_scope_opener", "for (const ParenState& s : ", 1}`, because that loop walks the search stack and touches no token positions.

### Drift vs fmt-main-d63b323.exe (1296 files)

| config | files differing | refused | non-idempotent | over-limit lines old → new | excess old → new |
|---|---|---|---|---|---|
| default | 46 | 0 | 0 | 0 → 0 | — |
| all_align | 36 | 0 | 0 | 2293 → 2196 | 67010 → 42828 |
| limit60 | 50 | 0 | 0 | 25819 → 25689 | 526632 → 498058 |

**Default-config shapes.** I re-checked every block hunk; each one is a block the source already broke. The other default hunks are the case-label lists from earlier.
- ibex `ibex_mem_intf_response_seq_lib.sv`:
  - Before: everything on one line, `... } error == enable_error; }) begin`.
  - After: `if (!req.randomize() with {` / constraints at 12 / `}` / `else {` / ... / `error == enable_error;` / `}) begin` with the `}` at 10.
- riscv-dv `riscv_instr.sv`: the source has one constraint per line. Before, they were joined onto one long line. After, it matches the source with `if (...) {` blocks broken, at the clang if-condition indent.
- prim_lfsr: an `` `ASSERT_I `` argument block broken after `{` in the source. Its `dist` list expands, as it does outside parentheses.

**Limit60.** 4 files gained over-limit lines, and each one's excess dropped:
- `push_pull_base_seq.sv`: 4/347 → 8/77
- `uvma_interrupt_seq.sv`: 8/155 → 9/80
- `ibex_mem_intf_response_seq_lib.sv`: 23/983 → 25/616
- `riscv_instr_stream.sv`: 33/1055 → 34/687

In each, the new over-limit lines are long constraint items on lines of their own. Sample: `if (!req_item_c.randomize() with { ...; ...; })` becomes `if (!req_item_c.randomize() with {` / two constraints at 18 / `})` at 16.

### Decisions (cost if wrong)
- **Join first, break if the line still overflows.** This is sequential. clang weighs both in one search. A case where clang would prefer breaking the block to breaking an argument list could differ. It is cheap to revisit, because only `overflowing_blocks()` decides.
- **The body fact is in SyntaxPass, not the item parser.** The item parser still crosses parentheses whole. If items inside `with {}` in parentheses are ever wanted (item levels, alignment), `nested_body` should become the parser's fact.
- **M2 keeps our list model.** The shape differs from clang's bin-packing.

### Concerns
- **Depth-0 `with {` on a continuation line.** It still follows the statement indent, a clang difference now noted in the fixture.
- **A no-limit break in the middle of a constraint.** `with { a <` / `1; b < 2; }` keeps the block inline, and the continuation lines up oddly at the column after `{`. This was already so before this round, and I did not change it.
- **Plan size.** Each plan now carries a `placed` vector with one entry per token. Its cost is small, but it is not measured.

## Fix round 2

The re-review is in `rereview.md`. Two commits on top of 953e439:

- **N1, N3, and body lines in a broken list:** fix(formatter): a broken block's lines break as lines outside parentheses.
- **N2, N4, docs:** fix(formatter): a block in a macro argument kept as text stays with the argument.

### N1. A broken block's body lines never broke inside `if (`/`while (` or a call kept whole
- **Fix:** `brackets_allow_break()` now stops its outward walk at a broken statement block's `{` that lies before the segment. A body line is searched on its own, as clang formats a lambda's child lines.
- **Second bug found on the way:** a body line after a `//` comment took the column of the list item around the block (`b == 22;` at 6 under `a < 1; // one` at 8). `list_line_placement()` now leaves lines directly in a broken block to the block (indent_shift).
- **Test:** new fixture `with_block_body` (limit 60). It holds the reviewer's `foo(`, `if (` and `x = f(` cases, which match `cpp/body.cpp`, plus a block with a `//` comment in a broken list. It failed on the round-1 build in all three of the reviewer's cases and in the comment case.
- **Result:** cva6 `uvma_interrupt_seq.sv` now breaks `req_item_c.interrupt_channel_mask ==` at 60.

### N2. Blocks in a macro argument that holds statements were half expanded
- **Cause:** a block in a kept macro argument (`kept_macro_arguments()`: one holding statements) counted as a statement block in parentheses and broke. The text around it is macro text, which stays on its line.
- **Rule chosen:** the one #296 uses for macro arguments as call arguments. A kept argument stays as written, so a block inside it is text of the argument and stays with it, as the argument's `begin`/`end`/`else` already do (`WrapMetadata::block_as_text`, set outermost first; nested blocks inherit it).
- **The exception:** a block that is the whole argument (`` `uvm_do_with(req, { a; b; }) ``, cva6 `uvme_cva6_reset_vseq.sv`). Its `{` sits right after the macro's `(` or a comma and its `}` before a comma or the `)`. It is the argument's own block and is laid out as a block in parentheses.
- **Test:** new fixture `with_block_macro` (no limit), with the reviewer's `mac.sv` cases and a whole-argument block. It failed before the fix.
- **Result:** `pt2.sv` (riscv-dv `riscv_page_table_list.sv`) is now identical to main's output. `push_pull_base_seq.sv` at 60 is no longer in the diff.

### N3. A block as the last argument broke the argument list
- **Fix:** the `whole` rule in `read_lists()` no longer counts a broken block's `}` inside the last item as a fixed break that forces the list to break. The search now weighs `foo(a, b, r.randomize() with {` / body / `});` against breaking the arguments.
- **Test:** new fixture `with_block_last` (limit 60). It covers the block last (kept on the line), the reviewer's `y = f(...)` case, and the block in the middle (the list still breaks, M2).
- **Result:** `l80b/last.sv` and `i3_60/i3.sv` now match clang's choices, apart from `void'(`, where SV gives no place to break before the block.

### N4. AlignPass added indent_shift a second time
- **Fix:** the term is removed. After `run_lines()`, AlignPass reads only IndentMetadata.
- **No test, deliberately.** The extra term moved `col` and `natural` together, and none of our aligners acts on lines in a constraint body. Probes with all_align showed no aligned token there: trailing comments in a body, assignments in a body, and a `constraint k {}` body at depth 0, whose comments are not aligned either. So no output can show the gap today.

### Docs
- `options.md` now says how blocks in macro arguments are laid out.
- The "laid out as outside parentheses" claim now holds at a limit (N1). The macro-text case is stated as an exception.

### Known difference, for the PR body
A `with {` block at paren depth 0 that opens on a continuation line does not follow clang. For example, `rand_success =` / `std::randomize(x) with {` keeps its body at the statement's indent, and its `};` too. clang indents the body from the continuation line the block opens on (body at 10, `});` at 8). The fix would be the same NestedBlockIndent rule applied to depth-0 constraint blocks. That is left as a follow-up, and the `with_block` fixture header notes it.

### Tests
- `[line-breaker]`: all pass (670 assertions, 22 test cases).
- `[formatter]`: all pass (28356 assertions, 732 test cases).
- Full ctest: 100% passed, 1927 of 1927, with no timing flakes on this run.
- The consumer guard needed no new entry. The new check went into `read_lists()`'s existing position loop.
- Every re-review probe is idempotent.

### Drift vs fmt-main-d63b323.exe (1296 files, none refused, none non-idempotent)

| config | files differing | over-limit lines old → new | excess old → new |
|---|---|---|---|
| default | 35 | 0 → 0 | — |
| all_align | 26 | 2293 → 2205 | 67010 → 44001 |
| limit60 | 39 | 25819 → 25684 | 526632 → 499211 |

**Default config, all 35 files classified:**
- **Case-label lists, one per line (27 files).** cv32e40p instr_trace, alu, cs_registers, decoder, fpnew_rounding; cva6 instr_trace_item, csr_regfile, ariane_pkg, load_store_unit, load_unit, store_unit, riscv_zcb/zcmp/zicond; ibex core_ibex_test_lib, alu, compressed_decoder, cs_registers, decoder, load_store_unit, multdiv_slow, tracer; riscv-dv compressed_instr, zbb/zbc/zbs, asm_program_gen; plus riscv_instr's label hunk. I checked every added line in these hunks: each one is a label line, a blank line, or a label with a trailing comment.
- **User-broken `with {}` blocks in an `if` condition, at the clang if-condition indent (7 files).** cva6_load_store_instr_lib, uvma_interrupt_seq, ibex_mem_intf_response_driver, ibex_mem_intf_response_seq_lib, ibex_directed_instr_lib, riscv_instr (block hunk), riscv_load_store_instr_lib. Example: `if (!std::randomize(pmp_region) with {` / three constraints at 10 / `}) begin` at 8.
- **A whole-argument macro block the source broke (1 file).** uvme_cva6_reset_vseq.
- **Gone from the diff (main's output again):** every N2 file. A grep of the added lines for `} if`, `} x` and `}, "` finds nothing.

**Limit60:** one file has more over-limit lines than base, ibex_mem_intf_response_seq_lib, at 23/983 → 24/483. Its remaining long lines are dist items, which have no place to break.

### Concerns
- **The block decision takes two steps** (round-1 decision 3). The search keeps the block whole, and breaks it only if its line still overflows. N3's cases now match clang. A case where clang would prefer breaking the block to breaking an earlier list could still differ.
- **The depth-0 `with {}` indent** is the known difference above.
- **Main's macro-text shape is back,** odd comment lines in a kept argument included (`pt2.sv`). That is pre-existing behaviour of kept macro arguments, not something this branch adds.
