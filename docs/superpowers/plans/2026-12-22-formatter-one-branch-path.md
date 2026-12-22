# Formatter: one branch path Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Every file with a conditional directive is laid out per branch selection, balanced or not; the `` `ifdef `` state machines only the single-run fallback used are deleted.

**Architecture:** `branch_runs()` (`src/features/formatter_branches.hpp`) stops returning `{}` for unbalanced chains and for format-off regions that hide directives. A format-off region's unbalanced conditional directives become a list of events on its token that `branch_runs()` applies in order. With every directive inside a run `branch_resolved`, the `IndentPass::run_blocks()` machine and `continuation_context()`'s `` `else `` restore are dead and go.

**Tech Stack:** C++20 header-only (`namespace svfmt`), slang lexer, Catch2.

**Spec:** `docs/superpowers/specs/2026-12-22-formatter-structure-design.md`, part ① (on branch `docs/structural-design`).

## Global Constraints

- `CLAUDE.md` "Formatter" rules hold: token-based, idempotent, the token stream never changes, each pass writes only its own metadata, no `input_trivia` reads in passes beyond the three listed exceptions, no per-pass `` `ifdef `` state machine inside a run.
- `branch_runs()` returns empty only when the file has no conditional directive.
- Kept on purpose (owner rules): a list holding a directive expands; a directive right after `(` or right before `)` turns the list to block layout; alignment groups break at a directive line; directives print at column 0 on their own line.
- `continuation_context()`'s `` `endif `` restore stays (live layout rule); `SyntaxPass::mark_pattern_key_colons()`'s machine stays (runs on the merged stream).
- Source files are CRLF: keep line endings when editing.
- Build: `cmake --build build --target lazyverilog-tests lazyverilog-fmt -j3` (machine is busy: `-j3`). Configure, if a fresh build dir is needed, with `-DCMAKE_CXX_FLAGS="-include cstdlib"`.
- Output on balanced input without hidden directives does not change.

## Review Focus

- A stray `` `endif `` / `` `else `` near the top of a file: the rest of the file must keep the indent it has without the stray line (not shift by a level).
- A chain open at end of file whose branch holds a `begin` with no `end`: no crash, idempotent output, indent of the code before the chain unchanged.
- A format-off region hiding `` `else `` in a nested chain: the outer indent after the chain is right (pinned by the existing "hidden `else in a nested chain" test).
- A format-off region that hides `` `endif `` and then opens a new `` `ifdef `` (two events on one token): runs stay consistent, output idempotent.
- Many stray directives: `branch_runs()` stays linear in tokens per run (the `[scaling]` guard).

---

### Task 1: `branch_runs()` accepts unbalanced chains

**Files:**
- Modify: `src/features/formatter_branches.hpp:31-163` (`branch_runs()` and its comment)
- Test: `tests/test_formatter_branches.cpp`

**Interfaces:**
- Consumes: `branch_detail::opens_chain`, `next_branch`, `closes_chain` (same file).
- Produces: `branch_runs(const TokenStream&, bool exhaustive = false)` unchanged signature; new contract: empty only without a conditional directive.

- [ ] **Step 1: Replace the test "branch runs: improper nesting takes one run" with these failing tests**

```cpp
TEST_CASE("branch runs: a chain open at end of file is closed there", "[formatter][branch-runs]") {
    const auto t = collect("module m;\n`ifdef A\nassign a = 1;\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 2);          // branch A, and the empty branch
    CHECK(runs[0][at(t, "assign")]);
    CHECK_FALSE(runs[1][at(t, "assign")]);
    CHECK(runs[1][at(t, "endmodule")] == false); // inside the open chain
}

TEST_CASE("branch runs: a stray `endif is a plain directive line", "[formatter][branch-runs]") {
    const auto t = collect("module m;\nassign a = 1;\n`endif\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 1);
    CHECK(runs[0][at(t, "`endif")]);
    CHECK(runs[0][at(t, "endmodule")]);
}

TEST_CASE("branch runs: a stray `else is a plain directive line", "[formatter][branch-runs]") {
    const auto t = collect("module m;\nassign a = 1;\n`else\nassign b = 1;\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 1);
    CHECK(runs[0][at(t, "`else")]);
    CHECK(runs[0][at(t, "b")]);
}

TEST_CASE("branch runs: a second `else starts one more branch", "[formatter][branch-runs]") {
    const auto t = collect("module m;\n`ifdef A\nassign a = 1;\n`else\nassign b = 1;\n`else\nassign c = 1;\n"
                           "`endif\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 3);
    for (const char* name : {"a", "b", "c"}) {
        int in = 0;
        for (const auto& r : runs)
            in += r[at(t, name)] ? 1 : 0;
        CHECK(in == 1);
    }
}
```

(The `at()` helper finds the first token with that text; `a` is the first `a` token, the assigned name.) Use the token texts the lexer gives directives (check with one `INFO` if `` `endif `` is lexed with that text; adjust the string, not the expectation).

- [ ] **Step 2: Run them, watch them fail**

Run: `./build/lazyverilog-tests.exe "[branch-runs]"`
Expected: the four new tests FAIL (runs empty).

- [ ] **Step 3: Change `branch_runs()`**

First pass: a `next_branch` with no open chain, or a `closes_chain` with no open chain, is skipped (not a chain directive). `next_branch` on a chain that already had `` `else `` just increments the branch (do not keep `has_else` from blocking; a second `` `else `` is a branch like `` `elsif ``; `has_else` stays true so no empty branch is added). After the loop, close every chain still open, innermost first, exactly as a `closes_chain` would (record `branches_of`, update `count`). Drop the `!stack.empty()` return. Keep the `disabled_region_hides_directive` return for now (Task 2 replaces it).

Second pass: a stray directive (one the first pass skipped) has `mask[i] = inside_live()`, like code. Mark stray tokens in the first pass (a `std::vector<bool> stray(tokens.size())`) so the second pass treats them the same way. At end of the second pass nothing is needed for open chains: their tokens' masks are already set.

Update the comment above `branch_runs()`: "Empty when the file has no conditional directive" plus one sentence each for an open chain, a stray directive and a repeated `` `else ``.

- [ ] **Step 4: Format-level tests (add to the same file)**

```cpp
TEST_CASE("branch runs: an `ifdef left open at the end keeps the indent before it", "[formatter][branch-runs]") {
    const std::string src = "module m;\ninitial begin\n`ifdef X\nif (a)\n`else\nif (b)\n`endif\nq = 1;\nr = 2;\nend\n"
                            "`ifdef Y\nendmodule\n";
    const std::string out = format_twice(src);
    CHECK(out.find("`ifdef X\n    if (a)\n`else\n    if (b)\n`endif\n      q = 1;\n    r = 2;\n") != std::string::npos);
}

TEST_CASE("branch runs: a stray `endif leaves the rest of the file alone", "[formatter][branch-runs]") {
    const std::string with = format_twice("module m;\n`endif\ninitial begin\nx = 1;\nend\nendmodule\n");
    const std::string without = format_twice("module m;\ninitial begin\nx = 1;\nend\nendmodule\n");
    CHECK(with == "module m;\n`endif\n" + without.substr(std::string("module m;\n").size()));
}

TEST_CASE("branch runs: a second `else formats every branch", "[formatter][branch-runs]") {
    const std::string out = format_twice("module m;\n`ifdef A\nassign a=1;\n`else\nassign b=1;\n`else\nassign c=1;\n"
                                         "`endif\nendmodule\n");
    CHECK(out.find("  assign a = 1;\n") != std::string::npos);
    CHECK(out.find("  assign b = 1;\n") != std::string::npos);
    CHECK(out.find("  assign c = 1;\n") != std::string::npos);
}
```

These use `format_twice()` (defined further down in the file, in the second anonymous namespace): place the tests after it.

- [ ] **Step 5: Run, then the whole formatter suite**

Run: `./build/lazyverilog-tests.exe "[branch-runs]"` → all pass.
Run: `./build/lazyverilog-tests.exe "[formatter]~[scaling]" > <workspace>/t1.log 2>&1; tail -3 <workspace>/t1.log` → all pass.
Run: `./build/lazyverilog-tests.exe "[scaling]"` → pass.

- [ ] **Step 6: Commit**

```bash
git add src/features/formatter_branches.hpp tests/test_formatter_branches.cpp
git commit -m "fix(formatter): an unbalanced \`ifdef chain keeps the file's branch runs"
```

---

### Task 2: A format-off region's hidden directives act as directives

**Files:**
- Modify: `src/features/formatter_token.hpp:226` (`disabled_region_hides_directive`)
- Modify: `src/features/formatter_lexer.hpp:919-939, 1126` (`hides_conditional_directive`)
- Modify: `src/features/formatter_branches.hpp` (`branch_runs()`)
- Test: `tests/test_formatter_branches.cpp`

**Interfaces:**
- Consumes: Task 1's `branch_runs()` (stray directives, open chains closed at EOF).
- Produces: `LexemeFacts::hidden_directives` — `std::vector<slang::syntax::SyntaxKind>`, replacing `bool disabled_region_hides_directive`. Nothing else reads the old field (only `branch_runs()` did).

Why not ignore the hidden directive (what the spec first said): the existing test "a hidden `else in a nested chain leaves the outer indent alone" shows the cost — runs would pair two `begin`s with one `end` and leak a level to the end of the file. Acting on the hidden directive keeps each run's branch whole. (Ledger this as a ruling against the spec text.)

- [ ] **Step 1: Failing tests**

Replace "branch runs: a format-off region that hides a chain's directive takes one run" with:

```cpp
TEST_CASE("branch runs: a format-off region that hides a chain's `else acts as that `else", "[formatter][branch-runs]") {
    const auto t = collect("module m;\n`ifdef A\nassign a = 1;\n// verilog_format: off\n"
                           "`else\nassign  a  = 2;\n// verilog_format: on\n`endif\nendmodule\n");
    const auto runs = svfmt::branch_runs(t);
    REQUIRE(runs.size() == 2);
    size_t region = 0;
    for (size_t i = 0; i < t.size(); ++i)
        if (svfmt::is_passthrough(t[i]))
            region = i;
    CHECK(runs[0][region]);              // a directive is in every run of its chain
    CHECK(runs[1][region]);
    CHECK(runs[0][at(t, "assign")]);
    CHECK_FALSE(runs[1][at(t, "assign")]);
}

TEST_CASE("branch runs: a region hiding `endif then `ifdef closes one chain and opens another", "[formatter][branch-runs]") {
    const std::string src = "module m;\n`ifdef A\nassign a=1;\n// verilog_format: off\n`endif\n`ifdef B\n"
                            "// verilog_format: on\nassign b=1;\n`endif\nendmodule\n";
    CHECK(svfmt::branch_runs(collect(src)).size() == 2);
    const std::string out = format_twice(src);
    CHECK(out.find("  assign a = 1;\n") != std::string::npos);
    CHECK(out.find("  assign b = 1;\n") != std::string::npos);
}
```

Check `is_passthrough` is reachable from the test (it is in `svfmt`; include what `test_formatter_branches.cpp` already includes). The existing "a hidden `else in a nested chain leaves the outer indent alone" and "a format-off region holding a whole chain keeps the runs" must keep passing unchanged.

- [ ] **Step 2: Run, watch the two new tests fail**

Run: `./build/lazyverilog-tests.exe "[branch-runs]"` → the two new tests FAIL.

- [ ] **Step 3: Lexer: `hidden_directives(std::string_view body) -> std::vector<slang::syntax::SyntaxKind>`**

Replace `hides_conditional_directive()` in `formatter_lexer.hpp`. It returns the region's conditional directives that do not open and close inside the region, in source order: every `` `else ``/`` `elsif ``/`` `endif `` at depth 0, plus, for each chain still open at the end of the region, its `` `ifdef ``/`` `ifndef `` and its own `` `else ``/`` `elsif ``. A chain that opens and closes inside the region contributes nothing. Store the result in `LexemeFacts::hidden_directives` at line 1126.

- [ ] **Step 4: `branch_runs()` applies a region's events**

In both passes, a token whose `lex.hidden_directives` is non-empty is processed as that sequence of directives, in order, at its index (factor the per-directive handling of each pass into a lambda that takes a `SyntaxKind` and the token index, used for real directives and for each event). Its mask is the mask its first event would give a directive token. Stray events follow Task 1's rule. Delete the `disabled_region_hides_directive` early return and the field.

- [ ] **Step 5: Run**

Run: `./build/lazyverilog-tests.exe "[branch-runs]"` → all pass (including the nested hidden `` `else `` test).
Run: `./build/lazyverilog-tests.exe "[formatter]~[scaling]" > <workspace>/t2.log 2>&1; tail -3 <workspace>/t2.log` → all pass.

- [ ] **Step 6: Commit**

```bash
git add src/features/formatter_token.hpp src/features/formatter_lexer.hpp src/features/formatter_branches.hpp tests/test_formatter_branches.cpp
git commit -m "fix(formatter): a format-off region's hidden directives keep the file's branch runs"
```

---

### Task 3: Delete the fallback-only `` `ifdef `` machines; docs; drift

**Files:**
- Modify: `src/features/formatter_passes.hpp:6186-6268` (`IndentPass::run_blocks()` `Branch` machine)
- Modify: `src/features/formatter_passes.hpp:2268-2297` (`continuation_context()` `` `else `` restore)
- Modify: `CLAUDE.md` ("Formatter", the `format_tokens()` bullet)
- Test: `tests/test_formatter_branches.cpp`

**Interfaces:**
- Consumes: Tasks 1-2 (every directive inside a run is `branch_resolved`).
- Produces: nothing new.

- [ ] **Step 1: Delete**

- `IndentPass::run_blocks()`: `struct Branch`, `branches`, `scope_net` if only the machine uses it, and the `is_conditional_preprocessor_directive(t) && !t.lex.branch_resolved` block (around line 6236) with its restore logic. A directive token keeps whatever non-machine handling it has (column 0).
- `continuation_context()`: the `ElsIfDirective`/`ElseDirective` case (the `!t.lex.branch_resolved` restore). Keep `IfDef`/`IfNDef` push and the `EndIfDirective` restore; update the comment above them to say the stack exists for the `` `endif `` rule only.

- [ ] **Step 2: Test helpers that ran the whole stream unresolved**

`one_run()` in `tests/test_formatter_branches.cpp` runs `run_format_passes()` on a stream whose directives are unresolved — the path just deleted. Make it mark every conditional directive `branch_resolved` before `run_format_passes()` (as "a resolved directive restores no state" already does): "one run" now means one run with resolved directives. If a test that compares `format_source()` with `one_run()` then fails, report it with the diff; do not change its expectation without a ruling.

- [ ] **Step 3: Run**

Run: `./build/lazyverilog-tests.exe "[formatter]~[scaling]" > <workspace>/t3.log 2>&1; tail -3 <workspace>/t3.log` → all pass.
Run: `./build/lazyverilog-tests.exe "[scaling]"` → pass.
Run: `ctest --test-dir build > <workspace>/ctest.log 2>&1; tail -5 <workspace>/ctest.log` → 100% pass.

- [ ] **Step 4: Docs**

`CLAUDE.md` "Formatter", the `format_tokens()` bullet: add that every file with a conditional directive takes branch runs, balanced or not (an open chain closes at end of file, a stray directive is a plain line, a format-off region's hidden directives act as directives). Update the `branch_runs()` comment if Task 1/2 left anything stale.

- [ ] **Step 5: Drift**

Build `lazyverilog-fmt` at the branch's base (`git merge-base origin/main HEAD`) in a separate worktree or copy the current main binary first, then format every `.sv`/`.svh`/`.v` file under `C:/Users/g1004/AppData/Local/Temp/claude/s/653853661542/scratchpad/ext/` (`ibex`, `cva6`, `cv32e40p`) with both binaries (default config, run from an empty dir with an empty `lazyverilog.toml`). Write the list of files whose output differs, and for each the reason (expected: only files with an unbalanced chain or a format-off region hiding a directive). Any other difference is a regression: stop and report it.

Expected: only files with unbalanced chains or hidden directives differ.

- [ ] **Step 6: Commit**

```bash
git add src/features/formatter_passes.hpp CLAUDE.md tests/test_formatter_branches.cpp
git commit -m "refactor(formatter): drop the ifdef state machines only the single-run fallback used"
```
