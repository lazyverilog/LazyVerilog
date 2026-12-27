# Handoff: lazyverilog formatter work, m8 → Claude Code cloud (2026-12-25)

> **2026-12-27: read `STATUS.md` first; where the two differ, STATUS.md wins.** Items 1 to 3 below are done, item 4 (part A) is nearly
> done. Its A2 is dropped. "CI green on all platforms" now means all but macOS (owner). The rest of this file is history.

You continue work an m8 (Windows) session started. You do not have its
conversation; everything you need is here, in git, and in the repo docs.
This branch (`handoff/cloud-structure`) is a carrier only: never merge it.

## The owner and how to work

- Reply in Korean, tersely, plain 해요체. Short mobile-width RTL examples,
  minimal jargon. End each reply with what was not checked and any risk.
- Every formatter design decision follows clang-format (LLVM style). Check a
  shape by writing the same code as C++ (`pip install clang-format`; clang's
  Verilog mode misreads declarations). No case-by-case exceptions; classify in
  one place (SyntaxPass / the item parser). CLAUDE.md "Formatter" rules apply.
- One PR per item. Merge only by squash, only after an independent review
  and CI green on all platforms, with the head-commit check
  (REST: `gh api -X PUT repos/lazyverilog/LazyVerilog/pulls/N/merge -f merge_method=squash -f sha=<head>`;
  `gh pr` does not work in cloud sessions). Delete the branch afterwards.
- Process: superpowers skills (brainstorming → short design doc → plan →
  subagent-driven development: implementer subagent per task, task review,
  fix loop, final review). Reviews are independent subagents; give them the
  diff as a file. Specify subagent models explicitly.
- Ask the owner before a decision the conversation didn't settle. Ask before
  deleting anything you didn't create. Never kill processes you didn't start.
  Push often (an idle VM can be reclaimed). Never write to /tmp roots other
  sessions share; keep probes in your own scratch dir.
- When explaining, the owner likes the `explain-easy` style (HTML artifact,
  real before/after outputs from the binaries, never guesses).
- Keep the owner's email private.

## Build and drift in cloud

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build -j4
ctest --test-dir build -j4
```
Long commands: run in the background or raise BASH_DEFAULT_TIMEOUT_MS.
`lazyverilog-fmt` reads `lazyverilog.toml` from the FILE's folder and up (not
cwd), so a drift run copies the corpus under each config folder.

Drift corpus (1296 files on m8): clone openhwgroup/cva6, lowRISC/ibex,
openhwgroup/cv32e40p; take every `.sv/.svh/.v`. Compare a main build and the
branch build at three configs: `[format]`, `tests/fixtures/format_sweep/all_align.toml`
(limit 100), `[format] column_limit = 60`. Report per config: files differing,
refused (exit 2), non-idempotent, over-limit lines old→new; group changed
shapes with one real before/after each.

Known flaky test: `definition: unresolvable identifier stays fast on a large
project` (absolute time, fails under load; rerun alone).

## State at handoff

Merged today: #296 (macro args in cost search), #299 (remove `arg_count` and
`break_policy = "always"`), #300 (line breaker cleanup).

Open PRs (m8 session is watching CI and will merge them; if still open,
check CI and merge per the rules): #302 AutoFunc follows `function_call.layout`,
#303 code action registering a macro's formatter role (its Lua/TS handlers
were never run on m8 — this cloud env installs nvim via the session-start
hook; please run the Neovim handler once and report).

Release-note text for #299 lives in its PR body; move it to
`docs/releases/` at the next release (not now).

## Remaining work, in order (all owner-approved: "전부다 진행해", "모두추천대로")

1. **Line breaker backlog PR** — branch `fix/line-breaker-backlog` (pushed
   from m8). Spec `docs/superpowers/specs/2026-12-24-line-breaker-backlog-design.md`.
   Status: implemented; two review rounds; fix round 2 (N1-N4) done on m8
   (commits 9f252ec, 6644851; ctest 1927/1927; drift vs main d63b323: default
   35 files, all_align 26, limit60 39; 0 refused, 0 non-idempotent).
   Implementer report, both reviews and rulings: `backlog/` here.
   Next: scoped re-review of 9f252ec..6644851 (N1-N4 and the extra fix: a
   body line after `//` took the list's column) → PR → CI → merge.
   Controller rulings: goal 1 follows clang's lambda rule (with a limit a block
   of 2+ statements in parentheses breaks even when it fits; 1-statement block
   joined if it fits); goal 4 (`inside {` column) left as is; goal 5 nothing to
   change. Known clang differences to list in the PR body: a broken block
   followed by more arguments breaks the whole list one item per line; the
   body of `x = std::randomize(y) with {` at depth 0 on a continuation line is
   indented from the statement, not the opening line.
   Round 2 fixed (verify): N1 constraint lines inside a
   broken block in an if/while condition or a whole call never broke at a
   limit; N2 an `if (...) {}` block written in a macro argument was half
   broken in the default config (riscv-dv/cva6/ibex files); N3 last-argument
   block should keep the arguments joined like clang; N4 AlignPass adds
   `wrap.indent_shift` twice (formatter_passes.hpp ~6472).
2. **Part B: one break API for comments.** Branch `refactor/comment-break-api`
   (pushed; holds only the design doc
   `docs/superpowers/specs/2026-12-24-formatter-comment-break-api-design.md`).
   Rebase onto main after item 1 merges. Draft with file:line map:
   `B-comment-breaks.md` here. Decision B1: delete CommentPass and
   `CommentMetadata::force_own_line`.
3. **Part C: block indentation from items.** Draft `C-block-indent.md`.
   Decisions: C1 the parser writes `in_outer_unit`, IndentPass applies
   `default_indent_level_inside_outmost_block`; C2 keep the header `import` at
   header + 1, as a continuation line of the header item. Write the design doc
   from the draft, then plan and implement.
4. **Part A: one alignment engine.** Draft `A-align-engine.md`. Refactor
   first (zero drift per migrated aligner), then the owner-approved changes as
   separate commits: A1 `section5_min_width = 0` aligns ANSI port commas too;
   A2 every aligner ends a group at a comment line and at a blank line (clang
   default); A3 statements in loop `begin` bodies align like any block. Also
   remove the second ANSI-port column writer (formatter_passes.hpp 5412-5448).
   Read `.claude/skills/formatter-alignment-rules` first.
5. **③ `case (s) inside`**: give `inside` after a case header a parser role so
   the line breaker's precedence table stops reading it as the `inside`
   operator (formatter_line_breaker.hpp precedence map). Small PR.

Backlog (recorded, not scheduled): see "Backlog" in
`docs/superpowers/specs/2026-12-24-line-breaker-cleanup-design.md`; plus
AutoFunc appends a second `;` to a nested call (`foo(x, add_number(...););`,
pre-existing); breaking before an inline `/* */` like clang needs a comment
role change; a possible modport `),` break not moved past a trailing comment
(formatter_passes.hpp ~3596, unverified — part B covers it).

Drafts' line numbers are from main d63b323 and drift; find code by name.
