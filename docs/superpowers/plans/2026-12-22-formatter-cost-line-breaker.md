# Cost-Based Line Breaker Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Every line-break decision on a statement line past `column_limit` is made by one clang-format-style cost search: operators, ternaries, `=`, and bracketed lists, under the user's list options.

**Architecture:** A new header `src/features/formatter_line_breaker.hpp` holds the cost model (clang-format's precedence penalties) and the search (Dijkstra over line states, as clang-format's `analyzeSolutionSpace`). WrapPass keeps placing fixed breaks, classifies every bracketed list as must-break / must-not-break / free from the options and structure, then runs the search once per statement segment that is too long and writes the chosen breaks, expanded lists and continuation anchors into `WrapMetadata`. The old per-list length rules in `decide_list()` are deleted once the search covers them.

**Tech Stack:** C++20 header-only formatter (`namespace svfmt`), Catch2, CMake; clang-format 23 as an offline reference generator only.

**Spec:** `docs/superpowers/specs/2026-12-21-formatter-operator-breaking-design.md`

## Global Constraints

- Every break decision on a statement line past the limit comes from the one cost function; no "if X break at Y" rule beside it.
- Costs (clang-format LLVM): `PenaltyExcessCharacter` 1000000 per column past the limit; `PenaltyBreakAssignment` = 2 (assignment precedence); `PenaltyBreakBeforeFirstCallParameter` 19; a binary operator break costs its precedence level (`||` 4, `&&` 5, `|` 6, `^` 7, `&` 8, `==` 9, `<` 10, `<<` 12, `+` 13, `*` 14); a conditional 3; a `,` 1; anything else 3. State limit 10000, then the cheapest found.
- Break **after** a binary operator; **before** a ternary `?` and `:`.
- Continuation columns: first operand of the expression (operator break); after the open bracket (inside brackets, `if (` included); `?` lined up in nested ternaries; statement start + 4 after an `=` break; `block` lists keep `list_indent_rule()` columns.
- Width is the whole line: the `;`/`,` after a list's `)` and a trailing `//` or `/* */` comment count.
- `break_policy = "never"` forbids breaking calls; `"always"` and `arg_count` force it; `layout`/`parameter_layout` fix the broken shape (one item per line, never bin-packed).
- `column_limit = 0`: nothing breaks for length; a user's line break stays after a binary operator, before `?`/`:`, after `=`; one inside a list makes the list break in its layout; one before a binary operator is joined.
- Passes write only their own metadata; `TokenKind` and syntax facts, never text compares; no `input_trivia` reads (the lexer fact `LexemeFacts::ends_source_line` is the allowed exception, extended in CLAUDE.md by Task 5).
- Alignment never breaks a line; WrapPass measures unaligned; tokens never change; output is idempotent.
- One branch, merged once after Task 8; no task is merged alone.
- Windows/MinGW: no `thread_local` with a non-trivial destructor; no POSIX-only calls.

## Review Focus

1. **A statement mixing a kept macro line break, a trailing comment and an over-long expression**: the fixed breaks split it into segments and each segment is searched on its own; nothing joins across a fixed break. Test in Task 3.
2. **`` `ifdef `` inside an over-long expression**: each branch run searches its own segment; the merged output is idempotent. Test in Task 3.
3. **A list whose one-line form fits but whose tail (`) |-> long_name;`) overflows**: the search may break at an operator in the tail instead of the list (the case `tail_width()`/`helps` used to guard). Test in Task 6.
4. **Pathological width (500-operand expression, 40-deep nesting)**: the search hits the state limit and returns the cheapest found; no hang, ratio guard holds. Test in Task 8.
5. **Statement aligner over continuation lines** (`statement.align = true` with a broken RHS): continuation lines move with the padded `=` via `indent_shift`. Test in Task 3.

---

### Task 1: Reference fixtures and harness

**Files:**
- Create: `tools/gen_line_breaker_refs.py`
- Create: `tests/fixtures/line_breaker/*.sv` (inputs) and `*.expected.sv`
- Create: `tests/test_formatter_line_breaker.cpp`
- Modify: `CMakeLists.txt` (add the test file next to `tests/test_formatter_branches.cpp`, line ~719)

**Interfaces:**
- Produces: fixture format — first line of each input is a comment `// lb: column_limit=<N> [layout=hanging|block] [break_policy=auto|never|always] [arg_count=<N>]`; harness tag `[line-breaker]`.

- [ ] **Step 1: Write `tools/gen_line_breaker_refs.py`.** For each `tests/fixtures/line_breaker/*.sv` with `reference=clang` in its header, run `clang-format --assume-filename=x.sv --style="{BasedOnStyle: LLVM, ColumnLimit: N, BinPackArguments: false, AlignAfterOpenBracket: Align}"` (drop the two list keys for fixtures without lists) and write `<name>.expected.sv`. Then rewrite spacing differences lazyverilog keeps (clang-format prints `[7 : 0]`; normalize to the input's spacing) and leave a `// generated by gen_line_breaker_refs.py` line. Fixtures without `reference=clang` (`block`, options, limit 0) have hand-written expected files.
- [ ] **Step 2: Write fixtures** for the spec's reference output: `and_chain`, `plus_calls`, `ternary`, `nested_ternary`, `if_condition`, `nonblocking`, `assign_break`, `concat`, `nested_call`, `call_tail` — each at the limit, limit−1 and limit+1 where the break point moves.
- [ ] **Step 3: Write the harness** `TEST_CASE("line breaker: reference fixtures", "[formatter][line-breaker]")`: for each fixture, `format_source(input, opts_from_header)` equals the expected file, and formatting the output again returns it unchanged. One `DYNAMIC_SECTION` per fixture.
- [ ] **Step 4: Run** `./build/lazyverilog-tests "[line-breaker]"`. Expected: every fixture with an operator break FAILS (main never breaks there); the harness itself runs.
- [ ] **Step 5: Commit** `test(formatter): clang-format reference fixtures for the line breaker`.

### Task 2: Cost model

**Files:**
- Create: `src/features/formatter_line_breaker.hpp`
- Test: `tests/test_formatter_line_breaker.cpp`

**Interfaces:**
- Produces:
  - `int binary_precedence(TK kind)` — clang-format `prec::Level` value of a binary operator token, `0` if `kind` is not one. SV-only operators (`===`, `!==`, `==?`, `!=?`, `**`, `->`, `<->`, `inside`, `dist`): the level clang-format assigns in Verilog mode (`TokenAnnotator.cpp`, `FormatToken.cpp` Verilog branches); where it assigns none, the SV LRM precedence mapped to the nearest clang level. Each mapping cites its source in a comment.
  - `int split_penalty(const TokenStream& tokens, size_t right)` — cost of a line break before `tokens[right]` (port of `TokenAnnotator::splitPenalty` for tokens SV has).
  - `struct BreakCost { static constexpr long long kExcessChar = 1000000; static constexpr int kAssignment = 2; static constexpr int kBeforeFirstCallParameter = 19; static constexpr int kComma = 1; static constexpr int kConditional = 3; static constexpr int kOther = 3; static constexpr int kMaxStates = 10000; static constexpr int kContinuationIndent = 4; };`

- [ ] **Step 1: Write failing tests** `TEST_CASE("line breaker: clang-format precedence penalties", "[formatter][line-breaker]")`: lex `a || b && c | d ^ e & f == g < h << i + j * k` and check `split_penalty` after each operator is 4, 5, 6, 7, 8, 9, 10, 12, 13, 14; after `,` in `f(a, b)` is 1; before `?` and `:` in `c ? x : y` is 3; after `=` in `assign x = y;` is 2.
- [ ] **Step 2: Run** `./build/lazyverilog-tests "line breaker: clang-format precedence penalties"`. Expected: compile failure (header missing).
- [ ] **Step 3: Implement** the header with the three declarations above; include only `formatter_token.hpp`.
- [ ] **Step 4: Run** the test. Expected: PASS.
- [ ] **Step 5: Commit** `feat(formatter): clang-format break penalties for SystemVerilog tokens`.

### Task 3: Search over operator, ternary and `=` breaks

**Files:**
- Modify: `src/features/formatter_line_breaker.hpp`
- Modify: `src/features/formatter_passes.hpp` (`WrapPass::run()`, after `decide_list()` loop at ~5687; IndentPass `run_lines()` where it takes `WrapMetadata::line_indent`)
- Modify: `src/features/formatter_token.hpp` (`WrapMetadata`)
- Test: `tests/test_formatter_line_breaker.cpp`, fixtures from Task 1

**Interfaces:**
- Consumes: Task 2's `split_penalty`, `binary_precedence`, `BreakCost`.
- Produces:
  ```cpp
  struct LineMeasure {                       // supplied by WrapPass from LineGeometry
      std::function<int(size_t)> token_width; // display columns
      std::function<int(size_t)> gap;         // spaces before token i on a shared line
  };
  enum class ListChoice : uint8_t { Free, MustBreak, MustNotBreak };
  struct ListCandidate { size_t open; size_t close; WrapListKind broken_kind; ListChoice choice; };
  struct Segment { size_t first; size_t last; int indent; };  // tokens [first, last]; first starts a line at `indent`
  struct BreakPlan {
      std::vector<size_t> break_after;                     // tokens that end a line
      std::vector<size_t> expanded_lists;                  // `open` of each list laid out broken
      std::vector<std::pair<size_t, size_t>> anchors;      // line-start token -> token it lines up with
      std::vector<std::pair<size_t, int>> pads;            // token -> extra spaces before it (nested ternary)
      long long cost{0};
  };
  BreakPlan solve_segment(const TokenStream& tokens, const FormatOptions& opts, const LineMeasure& m,
                          const Segment& seg, const std::vector<ListCandidate>& lists);
  ```
  `WrapMetadata` gains `int pad_before{0};` (written by WrapPass, added by SpacingPass to `spaces_before`).
- In this task `lists` is passed empty: lists are still decided by the old `decide_list()`; the search only sees the segments those decisions leave too long. (Internal step; not merged alone.)

- [ ] **Step 1: Write failing tests** — the operator fixtures of Task 1 now expected to pass, plus `TEST_CASE("line breaker: fixed breaks split the search", "[formatter][line-breaker]")` (Review Focus 1: a kept macro break and a trailing `//` comment inside an over-long assignment; each side searched alone), `TEST_CASE("line breaker: ifdef inside a long expression", ...)` (Review Focus 2; output idempotent), `TEST_CASE("line breaker: continuation follows the statement aligner", ...)` (Review Focus 5: `statement.align = true`, two assignments, the longer RHS broken; its continuation column equals its first operand's printed column).
- [ ] **Step 2: Run** `./build/lazyverilog-tests "[line-breaker]"`. Expected: those FAIL.
- [ ] **Step 3: Implement `solve_segment`** as clang-format's `analyzeSolutionSpace`: a priority queue of states `{token index, column, stack of continuation columns per open bracket and per expression, cost}`; at each candidate token either continue on the line (cost 0, column += gap + width) or break (cost `split_penalty`, column = the continuation column the spec assigns); a line past `line_limit()` adds `kExcessChar` per column over, the trailing comment and `;` counted; stop at `kMaxStates` with the cheapest complete state. Nested ternaries: when a `:` line starts under a `?` that is not the first, record a pad on the outer condition so `?`s line up (reference `nested_ternary`).
- [ ] **Step 4: Wire into WrapPass**: after the `decide_list()` loop, walk statement segments (a segment ends at any `must_break_after`, `must_break_before`, statement end or comment break already set); for each whose unaligned width (`LineGeometry`) passes `line_limit()`, call `solve_segment` and write `must_break_after` on `break_after` tokens (for a `?`/`:` break, `must_break_before` on it), `line_indent`/`indent_anchor` from `anchors`, `pad_before` from `pads`. Make IndentPass `run_lines()` take `line_indent` for any line-start token that has one (not only list lines), and SpacingPass add `pad_before`.
- [ ] **Step 5: Run** `./build/lazyverilog-tests "[line-breaker]"` and `"[formatter]~[scaling]"`. Expected: the new tests PASS; failures in the existing suite are only lines that now break at an operator — list each in the ledger with old/new output and update its expectation in the same commit.
- [ ] **Step 6: Commit** `feat(formatter): break over-long statement lines at operators by cost`.

### Task 4: `if` / `while` / loop conditions and procedural statements

**Files:**
- Modify: `src/features/formatter_line_breaker.hpp`, `src/features/formatter_passes.hpp` (segment walk)
- Test: fixtures `if_condition`, `while_condition`, `case_item_rhs`, `nonblocking`, `return_expr`, `param_default`

**Interfaces:**
- Consumes: Task 3's `solve_segment`, `Segment`.
- Produces: segments for every statement kind that holds an expression: the condition of `if`/`while`/`for`/`repeat`/`wait`/`assert`, a case item's statement, `return`, a parameter or port default.

- [ ] **Step 1: Write fixtures** (clang reference) for each kind above; the `if (` condition's continuation lines align after `(`.
- [ ] **Step 2: Run** `./build/lazyverilog-tests "[line-breaker]"`. Expected: the new fixtures FAIL.
- [ ] **Step 3: Extend the segment walk** so the open bracket of a control keyword is an anchor and the body after `)` is outside the segment (it starts its own line as today).
- [ ] **Step 4: Run** `"[line-breaker]"` and `"[formatter]~[scaling]"`. Expected: PASS; changed expectations listed.
- [ ] **Step 5: Commit** `feat(formatter): conditions and procedural expressions break by cost`.

### Task 5: `column_limit = 0` keeps the user's breaks

**Files:**
- Modify: `src/features/formatter_passes.hpp` (WrapPass, fixed breaks)
- Modify: `CLAUDE.md` (Formatter section: the `ends_source_line` exception)
- Test: `tests/test_formatter_line_breaker.cpp`

**Interfaces:**
- Consumes: `LexemeFacts::ends_source_line` (lexer, existing), Task 3's anchors.
- Produces: with `line_limit() == 0`, fixed breaks from the input where clang-format keeps them.

- [ ] **Step 1: Write failing test** `TEST_CASE("line breaker: no limit keeps the user's line breaks where clang-format does", "[formatter][line-breaker]")` with one input per row of the spec's table: after `&&` kept (continuation at first operand); before `&&` joined; before `?` and `:` kept; after `=` kept (statement start + 4); inside `foo(first,` / `second, third)` → the call breaks one argument per line in its layout. Each output idempotent.
- [ ] **Step 2: Run** the test. Expected: FAIL (today everything is joined).
- [ ] **Step 3: Implement**: when `line_limit() == 0`, a token with `lex.ends_source_line` that is a binary operator, `=`/`<=` of an assignment, or whose next code token is a ternary `?`/`:` gets `must_break_after`; one inside a list that is not `MustNotBreak` marks the list `MustBreak`. The continuation lines take the Task 3 anchors (run `solve_segment` with no limit to place them, or assign the anchors directly — builder's choice, same columns).
- [ ] **Step 4: Update CLAUDE.md**: in "Don't read `input_trivia` in passes", the `LexemeFacts::ends_source_line` exception also covers "with no column limit, a line break the user wrote where clang-format keeps one (after a binary operator, before `?`/`:`, after `=`, inside a list)".
- [ ] **Step 5: Run** `"[line-breaker]"` and `"[formatter]~[scaling]"`. Expected: PASS; changed expectations listed.
- [ ] **Step 6: Commit** `feat(formatter): with no column limit, keep the line breaks clang-format keeps`.

### Task 6: Lists become search decisions

**Files:**
- Modify: `src/features/formatter_passes.hpp` (`decide_list()` ~5006–5680, `IndentPass`, `list_indent_rule()` ~1734)
- Modify: `src/features/formatter_token.hpp` (`WrapListKind`: add `ConcatenationHanging`)
- Modify: `src/features/formatter_line_breaker.hpp`
- Test: fixtures `concat`, `pattern`, `nested_call`, `call_in_select`, `macro_row`, `call_tail`, option fixtures `never`, `always`, `arg_count`, `block_call`, `hanging_call`

**Interfaces:**
- Consumes: Task 3's `ListCandidate`, `ListChoice`, `solve_segment`.
- Produces: `ListChoice classify_list(const TokenStream&, const FormatOptions&, size_t open)` in `formatter_passes.hpp` (WrapPass private) —
  - `MustBreak`: a `//` or own-line comment or a conditional directive at the list's depth; a struct/union body; `break_policy = "always"` with items; `arg_count` reached; a declaration parameter list with more than one item (today's rule); an aligned instance with more than one named override; a comment right after the `(`.
  - `MustNotBreak`: `break_policy = "never"` (calls); a gate's terminals; attribute instances and vector literals (`freeze_*`).
  - `Free`: everything else, including nested calls, calls in selects/dimensions, concatenations, patterns, macro-call rows.
  - Module port lists, instance port lists and modport bodies stay as today (always laid out by their own options); they are not candidates.
  - Concatenations and patterns break as `ConcatenationHanging` (one element per line, aligned after `{`/`'{`; clang-format `AlignAfterOpenBracket: Align`) — there is no layout option for them.

- [ ] **Step 1: Write fixtures**: concatenation and pattern past the limit (clang reference with `BinPackArguments: false`); nested call where only the outer breaks; call inside a select; `foo(..) + bar(..) + baz(..)` breaks at `+`; `$past(a) |-> long_name;` whose tail overflows (Review Focus 3); macro row `` `X(a) `X(b) `X(c) `` past the limit; each option fixture (`never` keeps a long call whole and breaks at an operator if any; `always` and `arg_count` break short calls; `block` vs `hanging` shapes).
- [ ] **Step 2: Run** `"[line-breaker]"`. Expected: the new fixtures FAIL.
- [ ] **Step 3: Implement**: `decide_list()` keeps applying `MustBreak` lists as today (`apply_list`) and records `Free` lists as candidates instead of measuring them; the segment walk passes every `Free` candidate in the segment to `solve_segment`; for each `expanded_lists` entry WrapPass calls `apply_list(open, broken_kind, …)` with the layout's flags. In the search, breaking a list costs `kBeforeFirstCallParameter` for the line after the `(` (block) or 0 (hanging, the first item stays), plus `kComma` per item line, and its item lines start at the layout's column (`list_indent_rule()` for block, after the bracket for hanging); an item may itself break at operators, its continuation aligned to the item's first token.
- [ ] **Step 4: Run** `"[line-breaker]"` and `"[formatter]~[scaling]"`. Expected: PASS; changed expectations listed with old/new.
- [ ] **Step 5: Commit** `feat(formatter): lists break by cost under the layout options`.

### Task 7: Delete the replaced length rules

**Files:**
- Modify: `src/features/formatter_passes.hpp`
- Modify: `docs/formatter/options.md` (`column_limit` ~119–181, `[format.function_call]` ~1080–1150)
- Modify: `docs/formatter/macros.md` (the #275 paragraph)

**Interfaces:**
- Consumes: Task 6's `classify_list`.
- Produces: no length rule left in `decide_list()`.

- [ ] **Step 1: Delete** `nested_argument_open` and its computation, the macro-row break in the argument-list branch (#275, "`` `X(a) `X(b) `X(c) ``"), the `helps` / `close_line` / `args_col` check, `LineGeometry::tail_width()` and `one_line_list_width()` if unused, the `one_line > line_limit()` / `approx > line_limit()` terms of the parameter-list and declaration branches, and any other "line too long → break here" branch `grep -n "line_limit()" src/features/formatter_passes.hpp` finds in WrapPass outside the search.
- [ ] **Step 2: Run** `"[formatter]~[scaling]"`. Expected: PASS with no expectation change from Task 6 (the search already decided those cases). A failure here means a case the search does not cover: add its fixture to Task 6's list and fix the search, not by restoring the rule.
- [ ] **Step 3: Update docs**: `column_limit` describes the cost search, width counting (`;` and trailing comments count), the clang-format reference and the limit-0 table; `break_policy` / `arg_count` / `layout` as constraints; remove "A call is not broken when that would not help" and "A list is measured up to its closing `)`; a `;` or `,` after it is not counted"; `macros.md` drops the #275 rule.
- [ ] **Step 4: Commit** `refactor(formatter): the cost search replaces the per-list length rules`.

### Task 8: Scale, corpus, final checks

**Files:**
- Test: `tests/test_formatter_line_breaker.cpp` (`[scaling]`)

- [ ] **Step 1: Write** `TEST_CASE("line breaker: search time scales", "[formatter][line-breaker][scaling]")`: format a 500-operand `&&` chain and a 40-deep nested parenthesised expression at limit 80; compare min-of-5 time against a structurally identical input with 50 operands / 4 levels scaled ×10; assert the ratio below 30 (linear-ish, state limit enforced). Also assert both outputs are idempotent and no line is produced past the limit unless a single token is wider than it (Review Focus 4).
- [ ] **Step 2: Run** `./build/lazyverilog-tests "[line-breaker][scaling]"` and `"[formatter][scaling]"`. Expected: PASS.
- [ ] **Step 3: Corpus drift**: `python -I tools/format_corpus_sweep.py --fmt build/lazyverilog-fmt.exe --baseline <main build> --jobs 3 --config tests/fixtures/format_sweep/{default,all_align,tight}.toml --summary drift.md <ibex> <cva6> <cv32e40p>`. Expected: 0 refused, 0 not idempotent; every differing file read by hand; anything that is not what clang-format would do becomes a fixture and a fix.
- [ ] **Step 4: Full suite** `ctest --test-dir build`. Expected: PASS.
- [ ] **Step 5: Commit** `test(formatter): line breaker scaling guard`; open the PR (one PR for the branch) with the changed-expectation list and the drift table.
