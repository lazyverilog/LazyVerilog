# Status (2026-12-24 16:35 UTC)

Read `README.md` here first (owner, rules, order of work). This file says where the
first cloud session stopped. Its sub-agent, PR subscription and check-in are all stopped;
nothing is running. `round3/` holds the probes and scripts named below; their
absolute paths point at the old session's scratch folder, so change them.

## Done

- **#302** (AutoFunc layout): squash-merged as 7084dec, branch gone.
- **#303, Neovim handler run** (nvim headless, real server, `round3/nvim_macro_role.lua`,
  env `LAZYVERILOG_REPO`, `LAZYVERILOG_LSP`): all pass. Toml closed / empty / no final newline /
  CRLF (kept) / existing array / open clean: saved, a second action adds no second section,
  formatting then uses the role. Open with unsaved changes: not saved, warned. The VS Code
  handler was never run.

## In flight

### PR #303, `feat/macro-role-code-action`, head 125051e
Every CI platform is green but `darwin-arm64`. That job was cancelled twice; the second
time GitHub had no arm64 macOS runner ("job was not acquired"), not a code failure. Attempt 3 of run
51613314515 was queued at handoff.
**Left:** green, then squash-merge with the sha check. If cancelled again:
`gh api -X POST repos/lazyverilog/lazyverilog/actions/runs/51613314515/rerun-failed-jobs`.

### Item 1, `fix/line-breaker-backlog`, head 64dfc3c (no PR yet)
Rebased onto 7084dec. The old remote head is joined by an `-s ours` merge, so no
force-push was needed; the tree is the rebased one.

- 60fad0b: end of round 2, rebased. An independent re-review said **NEEDS_FIXES**:
  `round3/findings.md` (C1, I1-I5, M1-M3). N3, N4 and the comment-column fix are confirmed;
  N1 and N2 are fixed only in part.
- 0255103: **WIP of fix round 3**, stopped before its author reported. Source only:
  no fixtures, no docs.

What the WIP changes, read from its diff:
- C1: a block directly in a broken block stands at its statement's indent.
- I1, I2, I3, M1: SyntaxPass `operand_block()`; a `;` inside a `with {` block or a whole-argument `{`
  no longer sets `holds_statements`. The raw-comma `separates` lambda is gone; a block is text if any
  enclosing macro argument is kept.
- I4: a `//`, an own-line comment or a directive inside a block breaks it;
  `break_after_trailing_comments()` is shared with `break_block()`.
- I5: conditional directives do not take the indent shift.
- M2: a brace-less body in a broken block is searched as its own statement.

Evidence for the WIP, from its author's log files:
- `[formatter]`: 4 shards, 732 cases, all pass. Full ctest not run.
- Fuzz (`round3/fuzz/fz.py`): no non-idempotent case in the two last runs. They still list
  "half" (half-broken) hits, some where main has none; not looked into, some may be detector noise.
- Reviewer probes: no non-idempotent output. Over-limit lines remain at 40, not triaged.
- Drift against main 7084dec: 38 files differ by default, 28 all_align, 41 limit 60. Its
  refused / non-idempotent counts were not saved and the shapes were not reviewed: run it again.

**Left:**
1. Check each finding against the WIP; triage the fuzz "half" hits.
2. Add fixtures that fail on 60fad0b; update `docs/formatter/options.md` if the macro-argument text changed.
3. `[line-breaker]`, `[formatter]`, full ctest; drift with `round3/drift.py`; group the shapes.
4. Independent re-review of `60fad0b..HEAD`, PR (known differences: README item 1), CI, merge.

The controller's rulings behind round 3 (reversible): clang's shape for M1 (the block
breaks), and `holds_statements` decided once in SyntaxPass. No owner decision was made on M1.

### Item 2, part B, `refactor/comment-break-api`, head 6378a78
Design and plan only, no code. Plan:
`docs/superpowers/plans/2026-12-25-formatter-comment-break-api.md` (4 tasks). It corrects the
design: clang has two rules, not one `break_slot()`. A trailing comment stays on a statement's
line, but a comment after a comma with code behind it leads the next item (checked with clang-format 23.1.8).
The branch is stacked on item 1 at 60fad0b. **Left:** after item 1 is squash-merged, move only 0aa695a
and 0c4cb3b onto main, then implement. Round 3 already touches the trailing-comment loop that task 2 replaces.

### Items 3, 4, 5 (part C, part A, `case inside`)
Not started. Drafts beside this file.

## Next step

Merge #303 when green, and finish item 1's round 3 from 0255103.

## Setup notes

- Drift corpus: cva6, ibex and cv32e40p at depth 1 gave 1376 files (m8 had 1296), so file counts do
  not compare with the older reports. `drift.py` expects `drift/<config>/{lazyverilog.toml,src/}` beside it.
- Extra worktrees build faster with ccache and `-DFETCHCONTENT_SOURCE_DIR_<DEP>` pointing at
  `build/_deps/<dep>-src` of the main checkout.
- `gh api` refuses branch deletion (403). #302's branch was already gone when checked after the merge.
