# Formatter Branch Runs Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Lay out a file with conditional directives once per branch selection, so every layout pass sees code as it compiles, and merge the runs per token (first run wins).

**Architecture:** `run_format_passes()` splits into layout passes (Syntax..Indent lines) and finish passes (Align give-way loop, BlankLine). A new `formatter_branches.hpp` finds the `` `ifdef `` chains, enumerates runs, runs the layout passes on each run's sub-stream (its conditional directives marked resolved so the old branch state machines stay out), copies each token's `mutable_` from its owning run into the full stream, re-runs SyntaxPass on the full stream for immutable facts, then runs the finish passes once. Files with no chain take today's path unchanged.

**Tech Stack:** C++20, slang lexer types, Catch2.

**Spec:** `docs/superpowers/specs/2026-12-20-formatter-branch-runs-design.md`

## Global Constraints

- Files with no conditional directive: byte-identical output and the same pass sequence as today (`run_format_passes()`), no copy.
- At most 16 runs; more, improper nesting, or a format-off region swallowing a conditional directive ⇒ one run (today's path).
- Owner of a token = first run in which it is present; runs ordered by the mixed-radix index vector, level 0 most significant, all zeros first.
- A chain with no `` `else `` has one extra, empty branch.
- Remap `wrap.list_open`, `wrap.indent_anchor`, `indent.anchor_token` from run indices to full-stream indices when merging (`npos` stays `npos`).
- Alignment and blank lines run once, on the merged stream, with today's grouping.
- Passes don't read `input_trivia`; use `TokenKind`/`directive_kind`, never strings (CLAUDE.md).
- Build with `-j3`; Windows: no `thread_local` with non-trivial destructor.

## Review Focus

1. A multi-line `/* */` own-line comment inside an `` `else `` branch: its continuation lines move with its re-indented first line (renderer reads `comment.source_column`, filled by the merged SyntaxPass). Test in Task 4.
2. An include guard (`` `ifndef X `` / `` `define X `` / whole file / `` `endif ``): output identical to today. Test in Task 4.
3. Git conflict markers around code: formats, idempotent, safety check passes. Test in Task 4.
4. A `// lazyverilog format off` region holding an `` `else ``: one run, output identical to today. Test in Task 2 (run count) and Task 4 (output).
5. A three-branch `` `ifdef ``/`` `elsif ``/`` `else `` with a nested chain inside the `` `elsif `` branch: every branch's tokens get layout from a run where they are present (no token keeps default metadata). Test in Task 4.

---

### Task 1: Split the pipeline and route every caller through `format_tokens()`

**Files:**
- Modify: `src/features/formatter_renderer.hpp:312-337` (split `run_format_passes()`)
- Create: `src/features/formatter_branches.hpp`
- Modify: `src/features/formatter.cpp:128`
- Modify: `tests/test_formatter_align_oracle.cpp:109`, `tests/test_formatter_cst_oracle.cpp:176,273`, `tests/test_formatter_invariants.cpp:255`, `tests/test_formatter_regressions.cpp:707,7120`

**Interfaces:**
- Produces: `void svfmt::run_layout_passes(TokenStream&, const FormatOptions&)` (Syntax, Macro, Indent blocks, Wrap, Comment, Spacing, Indent lines); `void svfmt::run_finish_passes(TokenStream&, const FormatOptions&)` (AlignPass give-way loop, BlankLinePass); `run_format_passes()` = layout then finish, kept. `void svfmt::format_tokens(TokenStream&, const FormatOptions&)` in `formatter_branches.hpp` (includes `formatter_renderer.hpp`); for now it calls `run_format_passes()`.

- [ ] **Step 1:** Split `run_format_passes()` as above; add `format_tokens()`; switch `format_source()` and the six test call sites to `format_tokens()` (tests include `features/formatter_branches.hpp`).
- [ ] **Step 2:** Build; run `./build/lazyverilog-tests "[formatter]~[scaling]"`. Expected: all pass, same count as before (503).
- [ ] **Step 3:** Commit `refactor(formatter): split layout and finish passes; one format_tokens() entry`.

### Task 2: Branch structure and run enumeration

**Files:**
- Modify: `src/features/formatter_branches.hpp`
- Test: `tests/test_formatter_branches.cpp` (new; add to the test target in `CMakeLists.txt` like its neighbours)

**Interfaces:**
- Produces: `std::vector<std::vector<bool>> svfmt::branch_runs(const TokenStream& tokens, size_t max_runs = 16)`. Returns one presence mask per run (`mask[i]` = token `i` is in the run), deduplicated, in run order. Returns empty when the file needs one run (no conditional directive, improper nesting, a conditional directive inside a passthrough/format-off token range, or more than `max_runs`). Directive tokens of a chain are present in every run where the chain itself is present.

Algorithm (not fixed by the signature): walk tokens with a stack of open chains; a chain's level is the stack depth; its branch counter advances at `` `elsif ``/`` `else ``; `count[L]` = max over level-L chains of (branches + 1 if no `` `else ``). Enumerate index vectors `idx` over the mixed radix `count[0..]`, level 0 most significant; the product > `max_runs` ⇒ empty. For each `idx`, a token is present iff every enclosing chain at level `L` is in branch `idx[L]` (directives of a chain: present iff the chain is). Drop masks equal to an earlier one.

- [ ] **Step 1: Write the failing tests** (`[formatter][branch-runs]`), each on `TokenCollector(src, opts).collect()`:
  - no directive ⇒ `branch_runs(...)` empty;
  - `` `ifdef A `` `a;` `` `else `` `b;` `` `endif `` ⇒ 2 masks; `a` only in mask 0, `b` only in mask 1, the three directives in both;
  - `` `ifdef A `` `a;` `` `endif `` ⇒ 2 masks; `a` in 0, absent in 1;
  - 20 sequential `` `ifdef ``/`` `else `` chains ⇒ 2 masks;
  - `` `ifdef A `` / `` `ifdef B `` b / `` `else `` c / `` `endif `` / `` `else `` d / `` `endif `` ⇒ 3 distinct masks covering b, c, d (`d`'s mask has no b and no c);
  - a stray `` `endif `` ⇒ empty; a missing `` `endif `` ⇒ empty;
  - 5 nested levels of `` `ifdef ``/`` `else `` (2^5 = 32 > 16) ⇒ empty;
  - `// lazyverilog format off` … `` `else `` … `// lazyverilog format on` inside a chain ⇒ empty.
- [ ] **Step 2:** Build, run `./build/lazyverilog-tests "[branch-runs]"`. Expected: FAIL (undefined `branch_runs`).
- [ ] **Step 3:** Implement `branch_runs()`.
- [ ] **Step 4:** Run `"[branch-runs]"`. Expected: PASS.
- [ ] **Step 5:** Commit `feat(formatter): find the runs a file's conditional directives need`.

### Task 3: Resolved directives leave the branch state machines alone

**Files:**
- Modify: `src/features/formatter_token.hpp` (`LexemeFacts`)
- Modify: `src/features/formatter_passes.hpp:5220` (`mark_expression_continuations()` directive switch) and `:5747` (`IndentPass` conditional-directive switch)
- Test: `tests/test_formatter_branches.cpp`

**Interfaces:**
- Produces: `bool LexemeFacts::branch_resolved{false}`. Set only on a run's copy of a conditional directive; both switches are skipped when it is set (the directive is otherwise treated as today: own line, column 0, ends alignment groups where it does today).

- [ ] **Step 1: Write the failing test** "a resolved directive restores no state": collect `module m;\nalways_ff @(posedge clk or\n`ifdef A\nposedge rst)\n`else\n`endif\nbegin\nq <= d;\nend\nendmodule\n`, set `branch_resolved` on every conditional directive, `run_format_passes()`, `render_tokens()`; assert it contains `"`endif\n  begin\n    q <= d;\n  end\n"`.
- [ ] **Step 2:** Run it. Expected: FAIL (today `begin` is a continuation at 4).
- [ ] **Step 3:** Add the field and the two guards.
- [ ] **Step 4:** Run `"[branch-runs]"` and `"[formatter]~[scaling]"`. Expected: PASS, 503 formatter cases unchanged.
- [ ] **Step 5:** Commit `feat(formatter): a resolved conditional directive restores no branch state`.

### Task 4: Format each run and merge

**Files:**
- Modify: `src/features/formatter_branches.hpp` (`format_tokens()`)
- Modify: `src/features/formatter.cpp` (per-run logs)
- Test: `tests/test_formatter_regressions.cpp` (the uncommitted acceptance test "an event list split by `ifdef keeps its branches and its block in step" is already on this branch), `tests/test_formatter_branches.cpp`

**Interfaces:**
- Consumes: `branch_runs()`, `run_layout_passes()`, `run_finish_passes()`, `SyntaxPass`, `LexemeFacts::branch_resolved`.
- Produces: `format_tokens()` behaviour: `branch_runs()` empty ⇒ `run_format_passes()`. Otherwise for each mask: build the run stream (copy present tokens, set `branch_resolved` on its conditional directives, keep `run index → full index`), `run_layout_passes()`, copy `mutable_` of each token whose owner is this run into the full stream with the three index fields remapped; then `SyntaxPass{}.run(full)`, `run_finish_passes(full, opts)`. With `--log`, `format_source()` writes `02_run<k>_tokens.log` per run (pass `opts` through, or return the run streams from a logging overload; builder's choice).

- [ ] **Step 1: Write the failing tests** (in `test_formatter_branches.cpp`, `[formatter][branch-runs]`, each through `format_source()` twice for idempotency):
  - the acceptance test above (event list `or` and `,` variants) — already written;
  - `always_ff` header in both branches with one shared body: `` `ifdef A `` / `always_ff @(posedge clk) begin` / `` `else `` / `always_ff @(negedge clk) begin` / `` `endif `` / `q <= d;` / `end` ⇒ both headers at 2, `q <= d;` at 4, `end` at 2;
  - Review Focus 1: an own-line `/* a\n   b */` inside the `` `else `` branch of a module item list, input indented 6 ⇒ first line at 2 and the second line moved by the same shift;
  - Review Focus 2: include-guard file ⇒ `format_source()` equals a `run_format_passes()` render of the same input;
  - Review Focus 3: `<<<<<<< HEAD` / `assign a = 1;` / `=======` / `assign a = 2;` / `>>>>>>> x` in a module ⇒ both assigns at 2, idempotent, no exception;
  - Review Focus 4: the format-off case from Task 2 ⇒ equals the `run_format_passes()` render;
  - Review Focus 5: `` `ifdef A `` x / `` `elsif B `` (`` `ifdef C `` y / `` `endif ``) / `` `else `` z / `` `endif `` inside `begin`/`end` ⇒ x, y, z each at the block's statement indent;
  - mixed list (spec "What a reader sees"): `f(a, b,` / `` `ifdef X `` `c` / `` `else `` `long_d` / `` `endif `` / `);` under `[format.function_call] layout = "hanging"` ⇒ idempotent, no exception (layout not pinned).
- [ ] **Step 2:** Run them. Expected: the acceptance, shared-body and Review Focus 5 tests FAIL; the rest may pass already.
- [ ] **Step 3:** Implement as in Interfaces.
- [ ] **Step 4:** Run `"[branch-runs]"`, `"[formatter]~[scaling]"`, then `ctest --test-dir build -R formatter`. Expected: all pass. A changed expectation in an existing test is a stop: report it, don't edit it, unless it is a directive case whose new output is the spec's intended layout — list each such edit in the PR.
- [ ] **Step 5:** Commit `feat(formatter): lay out each conditional-compilation branch with the code it compiles with`.

### Task 5: Corpus drift, scaling guard, docs, PR

**Files:**
- Test: `tests/test_formatter_regressions.cpp` (`[scaling]` guard)
- Modify: `docs/formatter/macros.md`, `CLAUDE.md` (Formatter "Passes" line), `docs/dev/formatter-contracts.md` if it describes the pass sequence

- [ ] **Step 1:** Add `[formatter][scaling]` "a file of many conditional chains formats in two runs' time": format N=200 sequential `` `ifdef ``/`` `else `` chains and the same file with the directives replaced by comments; min of 5 runs each; assert the ratio < 4 (two runs plus copy). Run it; Expected: PASS.
- [ ] **Step 2:** Drift sweep with a frozen copy of the new binary vs a frozen main build: `python -I tools/format_corpus_sweep.py --fmt <new> --baseline <main> --jobs 3 --config tests/fixtures/format_sweep/{default,all_align,tight}.toml --summary drift.md C:/Users/g1004/dev/lv-wt/shared/ext/{ibex,cva6,cv32e40p}`. Expected: 0 refused, 0 not idempotent. Read every changed file's diff; classify each as improvement or regression; a regression is a stop (fix or report).
- [ ] **Step 3:** Docs: in `macros.md`, a short section "How branches are formatted" (each branch laid out with the code it compiles with; code outside takes the first branch's layout; alignment across a chain unchanged; one run past 16). In `CLAUDE.md` Formatter, add after the Passes line: "Files with a conditional directive: layout passes run once per branch selection (`formatter_branches.hpp`), merged per token (first run wins), then Syntax/Align/BlankLine once on the merged stream."
- [ ] **Step 4:** Full `"[formatter]~[scaling]"` and `"[scaling]"`; commit; push branch `feat/formatter-branch-runs`; open the PR with the drift classification; independent review; CI on all platforms; squash-merge only when both are clean.
