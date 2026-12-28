# Status, 2026-12-27: the start of the next session

Read this file first. It is complete enough to go on without the rest; the other files are the details.

| File | What for |
|---|---|
| `STATUS.md` | where the work stands, what to do next, the owner's rules |
| `partA-decisions.md` | each alignment rule with examples (all decided) |
| `partA-findings.md` | bugs found on the way, recorded and not fixed |
| `partA/implementer-notes.md` | the last implementer's notes: how to do what is left, traps |
| `partA/reviews/`, `partA/pr-texts/` | the last reviews; PR texts that are ready |
| `partA/setup.sh` | rebuilds the corpus, configs and measuring scripts |
| `ALL-OPEN.md` | every other open item (for after the alignment work) |
| `sweep/DONE.md` | what is done, one row per merged PR |
| `partA/LEDGER-old-session.md` | the old session's log: history only, its orders are not current |

This branch only carries these files: never merge it.

## 1. What the owner wants now

1. Finish part A: the alignment rules below, one small PR each.
2. **Then stop and ask the owner** whether to go back to the recorded bugs ("정렬정리까지 진행하고 버그들로 다시 돌아올지 그때
   결정하자"). Do not start `ALL-OPEN.md` or `partA-findings.md` before that answer.
3. A new bug is recorded, not fixed. Fixed at once is only what crashes or hangs the server, loses code or changes it wrongly.

## 2. Next steps, in this order

**Bug phase (the owner's answer, 2026-12-28: "버그로").** Merged PRs: end of `sweep/DONE.md`. #395 to #402 are merged.
**2026-12-28, later:** #418 (server ends with its client; #413 stays open until a release), #419 and #420 merged; main f2d6fc0 is the tree
the whole Linux suite passed on. Filed with causes and directions: #414 comments beside a line break, #415 implied constraint sets (bracket
kinds decided inner first), #417 header lines after a comment (the owner has to choose 4 columns, as clang-format, or 2). Known and small:
`@ev[3] x <= y` prints `@ev [3] x`; two `ifdef` blocks in one event list can need two passes (old, `||` does it too).
#415 is PR #422. Found on the way, on main too: two macros on one line right before an `ifdef` in a constraint block (`` {`W `W `` / `` `ifdef A ``)
need two passes. `net delay` names (`delay_end()`) still use `type_name_end()`, no wrong output known.
Tip for a stack: after a squash merge the next PR shows a conflict and starts no CI. Its tree is right as it is, so push a merge commit of
main with that same tree, but only when main's tree is the tree of the commit it stands on. macOS was green for #396 to #398; for #399 one macOS
job was cancelled, and for #400 to #402 not every macOS job was awaited: look at main's run before a release.
Fixed by those PRs: findings 4, 7, 16, 18, 23, 24, 31, 32, 33.
Seen fixed on main: findings 1, 2, 5, 6, 8, 10, 12, 13, 21, 22; 3 follows the point-2 rule; of `ALL-OPEN.md`: the crash of a macro
nested 6000 deep, `case (s) inside`, `initial ##1`, labels first in a block, `(* k *)` / `/* b */ module`, a macro-only struct body,
`` foo #(3) `I(a) `` and own-line comments in one statement are no longer slow (8000 lines: 0.1 s), AutoFunc's column mix (rewritten).
`x[a<1]` without blanks is index spacing, no bug.
Merged since: #404 an escaped macro name (17); #405 `++i` after `@a[3]`, `wait_order (...)`, `(* k *)` and a macro, `with {...}` in a
production, `` a -> {`W} b < 3; ``; #406 a declaration's later line (27, 28). #407 the self-check of the scaling
helper (its loop went through a volatile; the process's clock lags); #409 `++i` after several attributes and `@pkg::ev`; #410 a later line of a
statement (`defparam`, `specparam`, `assign`, `b} = c;`) has no statement column (changes output with `tab_align`: 6 of 1376 corpus files).
14 is no bug: `docs/formatter/options.md` ("Alignment") leaves a trailing `//` comment out of the width. Reproduced on 1016080, a new layout and
so for the owner: with a limit an event list never breaks at `or` or `,` (`always @(posedge a or negedge b ...)`); no `always` in the corpus is that long.
Still open, small: 25, 26, 29; `@$unit::e++ i`, `@C #(3)::e++ i`, `@local::e++ i`; the inner set of `` x -> { y -> {`W} } `` stays inline; an
operator macro after a `with {...}` block.

**Part A is done** (second session): #387 to #393 are merged, all on `sweep/DONE.md`. The rest of this section is history. **Next: the owner's
answer to section 10.** New findings are at the end of `partA-findings.md`. #379 of the other session is merged, too; ask the owner whether that session is
done before touching the files of section 7. `next/*` and `handoff/cloud-structure` can be deleted once the owner has decided.

`next/align-points` is a stack on #387's commit; its tip passed the whole Linux suite (2,331 tests). `next/port-default` stands on that tip.

| Commit | What | State |
|---|---|---|
| (PR #387) d3a39a59 | the last element's comment follows the column | reviewed READY, suite passed; its CI was running |
| 1d7236c7 + 125349e0 | point 2: every name leaves room for the group's `=` or `[` | reviewed; one finding, mended by 0b8c66bf |
| ef91cea5 | the `tab_align` rule | reviewed; one finding, mended by 06c5916e |
| abe716b8 | point 11: a macro after a name belongs to the name | **not reviewed** |
| 0b8c66bf | fix to point 2: an enum's name minimum is the name's alone | **not reviewed** |
| 06c5916e | fix to `tab_align`: the grid counts from the left margin | **not reviewed** |
| `next/port-default` e6bbd364 | wip point 14: a port's default gets its own section | formatter tests pass, suite **not run**, no PR text, **not reviewed** |

1. **#387:** merge it when CI without macOS is green. Text for the merge: `partA/pr-texts/body387.txt`. If `origin/main` already has it, go on.
2. **Fold the two fixes** so that each PR is right on its own. Never push 1d7236c7 without 125349e0 (a test name breaks the ctest list).
   0b8c66bf does not apply on 125349e0: ef91cea5 lies between and rewrote the same lines. Do its small change by hand there (the
   intent: `CellSpec::min_text`, no `value_column` in `align_enums()`). Then add `tab_align` with 06c5916e, then point 11. **Check:** the tree after
   the last one must be the same as 06c5916e's. Only the middle commits then need their own test run.
3. **Independent review** of the three, with the diffs. Ask it for these two in particular:
   - Point 2 with minimum widths set. The implementer's "76 enum files" compares with a commit in the middle of the stack. Measured at the
     handoff against #387's commit (setting `min`): 28 files, 1,612 port lines one column wider by the documented rule, and 10 lines in
     enums or lists. Look at those 10.
   - Point 11 cannot tell `` input a `KEEP `` from `` input my_t `NM ``.
4. **Three PRs**, one after the other: `gap-room`, `tab-grid`, `macro-after-name` (texts in `partA/pr-texts/`).
5. **Point 14** (`next/port-default`): suite, PR text, review, PR. Its output, which the owner knows only for the first two lines:
   ```systemverilog
   output reg q   = 1       ,
   output reg abc           ,
   output reg a   = 1, b = 2
   ```
   The third line does what variable declarations do. Name it when you report.
6. **Point 10:** a format-off region counts as a comment line; the later lines of a broken row end the group. Not started. Two warnings from the
   implementer: with a limit it may change a hundred files or more, so measure early and tell the owner; for lists (header ports,
   connections, enums, modports) the owner's table says that nothing ends a group, so leave lists as they are.
7. **Point 19:** at a column limit, the lines that would not even fit alone leave the group first. Not started.
   How to do 6 and 7, with the places in the code: `partA/implementer-notes.md`.
8. **Then stop and ask the owner** (section 1). Give a short summary: merged PRs, what users will see, section 10 below.

## 3. Decisions in force (do not ask again)

**Alignment**
- What ends an aligned group: a comment line and a conditional directive end groups of **statements only**. A blank line ends nothing.
  A line of another kind or another indent ends statements, declarations and body ports. A `verilog_format: off` region counts as a
  comment line.
- `tab_align` on: **every section's column stands on the tab grid**, whoever decides it (the group, a minimum width, the row's own text
  under `align_adaptive`), for a row alone too, and the `,` `;` `)` that end a section as well. Text that ends exactly on the grid has
  its `,` right there. A statement's `;`, and the end of a last port without a `,`, close no section and stay at the text.
- All points of `partA-decisions.md` as recommended there; points 3 and 7 are replaced by the rule above.
- A statement label ends no group. Packed dimensions keep fixed sections.

**Formatter in general**
- Layout follows clang-format (LLVM style) unless the owner decided otherwise. Arguments of a broken call stay one level in from the call's
  name ("함수호출 들여쓰기 바꾸지마"): final.
- More in `ALL-OPEN.md`, section 4.

**How to work**
- "무조건 근본적인 해결방식을 찾아. 주먹구구 해결코드를 덕지덕지 바르지 말고." Name the one place that owns the wrong decision and change it
  there. A condition for one shape is a sign that the design is wrong.
- A refactor and a behaviour change never share a PR. One small PR per behaviour change.
- A review finding blocks a merge only if **valid** code gets worse than on main. What main does too is recorded.
- Do not wait for macOS CI ("macOS CI는 기다리지말고 쭉쭉 진행해"): merge when every other platform is green, look at macOS on main later. A real
  macOS failure on main is fixed at once. "Cancelled" means that GitHub had no runner; that is no failure.

**The owner**
- Reply in Korean, short, plain 해요체. The owner reads on a phone: short lines, no wide tables, narrow RTL examples (before and after).
  End each reply with what was not checked and any risk. Show real output of the binary, not output written by hand.
- Ask only what the owner has to decide, with an example and a recommendation. No status message for every small event.
- Keep the owner's email out of everything public. No model names in commits or PRs.

## 4. How a change goes from idea to main

1. An implementer (or you) writes a failing test, then the change, its docs (`docs/formatter/options.md`), the skill
   `.claude/skills/formatter-alignment-rules` and the PR text. One commit per change.
2. An independent reviewer that did not write it (a subagent with fresh context) gets the diff as a file and answers READY or NOT READY.
   Ask it to run the corpus with settings the author did not use: that found most of the mistakes.
3. The whole Linux suite on the commit that is merged: `full.sh`.
4. PR to `main`, subscribe to it, wait for CI without macOS.
5. Squash merge by REST with the head sha: `mg.sh N`. It needs `bodyN.txt` (the commit body) in the scratch folder.
6. A row in `sweep/DONE.md`; commit and push this branch.

Several finished changes are stacked, but their PRs go up one after the other: after a squash merge, make a new branch from `origin/main`,
cherry-pick the next commit, and check that its tree is the same as the reviewed and tested one (`git diff --quiet OLD HEAD`). Then
the suite need not run again.

## 5. Setup

```bash
bash docs/superpowers/handoff/partA/setup.sh <your scratch folder>
```
It fetches the three corpora at the same commits (1376 files), the configs and the scripts, adds a worktree on `origin/main`, and prints the
build commands. It replaces the old session's paths in the scripts. Baseline binaries (`fmt-...`) are not kept: build
`lazyverilog-fmt` from the commit you compare with and copy it. `partA/chk.sh`, `check.sh` and `final.sh` name old baselines: set `BASE`.

- `tools/drift.py OLD NEW OUT cfg...`: corpus with two builds: files that differ, refused, not idempotent, lines past the limit.
- `partA/exp/cmpc.py A B CFG`, then `kinds.py` and `cdiff.py`: corpus differences by kind. A and B are names: the binaries are `partA/fmt-A`,
  `partA/fmt-B`. Tried in a fresh folder at the handoff, as were `rnd4.py` and `drift.py`.
- `decide/run.py`, `run7.py`: small RTL examples with all aligners on; good for examples to show the owner.
- `partA/corner/*.py`: random valid text per kind of list; compares two builds, checks that no code is lost and that a second run
  changes nothing. `implementer-notes.md` says which one is for what.

## 6. Traps (each one cost time)

- **Test names:** an unmatched `[`, `]` or `;` in a `TEST_CASE` name makes ctest merge hundreds of tests into one. Check the count: about
  2,330 tests on this stack.
- **A failed build leaves the old binary**, and the tests pass on it. Stop when the build fails (`full.sh` does).
- Do not build in a worktree while its ctest runs, and do not run two suites at once: `lint-cli-smoke` uses one fixed temp file. Time tests
  fail under load; scaling tests measure CPU time.
- Windows has a 1 MB stack: run recursive code with `ulimit -s 1024` (`full.sh` does).
- `column_limit`, `align_adaptive`, minimum widths and `tab_align` multiply. Test each aligner (port, variable, statement, connection, enum,
  modport) with adaptive on and off, minimums zero and set, a name minimum without a value minimum, and with a limit.
- The skill and `docs/formatter/options.md` state the rules: a change that leaves them false is not done.
- `gh pr` does not work in cloud sessions; use `gh api`. Deleting a remote branch is refused (403): list the branches for the owner.
- Do not run clang-format over `tests/*.cpp` or `src/analyzer.cpp`.

## 7. Other sessions

Another session works on renames that miss files and then splits `src/analyzer.cpp` (branch `claude/tender-pascal-vevkk5`, open PR #379).
**Do not touch** `src/analyzer.*`, `src/server.cpp`, `src/find_references.cpp`, `src/unread_names.cpp`, `src/implicit_project.cpp`,
`tools/implicit_project_smoke.py`, nor its branches and PRs. The server items of `ALL-OPEN.md` wait until it is done. Ask the owner
whether it is, before you start one.

## 8. Known problems

- Bugs of the alignment work, valid code first: `partA-findings.md`. The first one to do: **24**, a port in an `` `else `` is far too deep,
  with default settings.
- The nightly fuzz run "Invariants" is red since #301 (rename, the other session's area).
- `implicit-project-smoke` failed once in CI (linux-arm64-static, #397, 2026-12-28): `nothing includes debug.svh: {pkg.sv, top.sv}, want a
  refusal`: right after a file was written, a rename was allowed that leaves a use in it. Not looked into (the other session's files); if it
  is the server, a rename can miss a new file.
- In the engine: 55 of 800,000 random row sets give another layout after a split; never seen in formatted source.
- Main's macOS CI is often cancelled for lack of runners. Last seen green on both: #384, on its PR.
- Three tests still measure wall time: `test_inlay_hints.cpp`, `test_syntax_index.cpp`, `test_lsp_position_encoding.cpp`.

## 9. Parked (not lost, not for now)

- `wip/comment-lines.patch`: a break before an inline `/* */`, not after it (10 commits, its review did not pass).
- `wip/statement-lines-block.patch`: a block that is an operand (dropped from its PR: worse than main for `a && b -> // c {`).
- Branch `fix/timing-guards` (4947824): time tests on CPU time. Branch `test/tools-in-ctest` (3a6a64b): the Python tool tests in CTest; it
  touches the other session's file.

## 10. For the owner, at the end

- **Decide:** go back to the recorded bugs, or release first?
- **Before a release:** macOS green on main. The release notes must name the output changes, above all: with alignment on, many lines
  change for users of `tab_align`, more with `align_adaptive` (up to 1,150 of the 1,376 corpus files); default settings: see
  `ALL-OPEN.md`, section 9.
- **Only the owner can:** install the Codecov app, run the VS Code extension's action once, run `tools/release.sh`, build #292 with
  llvm-mingw on Windows.
- **Branches that can be deleted** (merged or dropped): `feat/fixed-sections` (once #386 is merged), `fix/blank-line-continues-statement`,
  `fix/dist-follows-block`, `fix/parser-small-items`, `fix/search-multiline-comment`, `refactor/comment-break-api`. After the new session is
  done also `handoff/cloud-structure` and `next/*`.
