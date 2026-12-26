# Every open item from the Dec 16-25 session (sweep 2026-12-25)

The owner wants nothing lost: "하나도 빠짐없이 완료되지 않은 항목은 handoff되길 원해". This file
lists every item that one long local session (ORCA_TASK_aligner_merge) agreed, planned, deferred,
parked, put on a backlog, or noted as "later", and that is not proven finished. It was built
from five sweeps (both transcripts in full, PR bodies #226-#304, specs/plans on main, the handoff
branches, the cost-line-breaker ledger, scratchpad notes). The raw sweep tables are in `sweep/`
beside this file (`items1..5.md`, with sources and quotes): if a line here is unclear, look there.


**PR rule (owner approved 2026-12-25):** a refactor and a behaviour change never share a PR; each behaviour change is its own small
PR. A review finding blocks a merge only if valid code gets worse than main; what main does too is recorded here and fixed later.
Owner decision (2026-12-25, "지금넣어줘"), for the search state limit, LastSpace and blank-line PRs: a worse layout only in a
statement past the line search's 10,000-state limit does not block them (main's layout there is accidental).


**Fix rule (owner, 2026-12-25, standing):** always fix the root cause; never pile up ad-hoc patches. Before a fix, name the wrong
decision and the one place that owns it, and change it there. If the fix needs a condition for one shape, or a second
place that decides the same thing, the design is wrong: stop and change the design (its own PR), or record it. Reviewers
reject a patch that only hides the symptom, even when its output is right.

**Order (owner, 2026-12-26, overrides the order below):** "버그들은 기록만 하고 정렬정리 먼저 진행해. 정렬정리까지 진행하고
버그들로 다시 돌아올지 그때 결정하자". Finish the open PRs, then part A (alignment engine). New bugs are recorded here and not
fixed; fixed at once is only what crashes or hangs the server, loses code or changes it wrongly. After part A, stop and ask the
owner whether to go on with the bugs; do not start `case (s) inside` or sections 2-5 before that answer.

## How to work this list

- Owner rule for all of it: "리뷰에서 나온 작은문제도 전부 포함 전부다 진행해" (release excluded).
- Every item is a claim from an older build. **Reproduce on current main first.** If it no longer
  reproduces, record "done by <PR/commit>, checked with <input>" in `sweep/DONE.md` and move on.
  If it reproduces, fix it with a test that fails first, under the usual rules (clang-format
  decides layout; no case-by-case exceptions; CLAUDE.md architecture rules; drift; independent
  review; CI green on all platforms; squash merge with the head-sha check).
- Group small fixes of one area into one PR; do not open one PR per line.
- Items marked **OWNER** need an owner answer: ask once, in Korean, with a short RTL example and
  your recommendation, and keep working on other items meanwhile.
- Items marked **local** can only be done on the owner's PC: skip them, list them in your report.
- Section owners: sections 1-5 the formatter session (`handoff/cloud-structure`), sections 6-8 the
  rename session (`handoff/rename-complete`, after #301 is done). Section 9 is for both to read.
- Keep `sweep/DONE.md` and this file current: when the work moves again, the next session reads them.

## 1. Formatter: planned work in order (already in README/STATUS; listed so nothing drops)

1. ~~#303 macro-role code action~~ done: merged as 96ed77f, all platforms green (2026-12-24).
2. ~~#304 line-breaker backlog~~ done: merged as b957237, all platforms green, independent re-review READY (2026-12-24).
3. (in progress, local branch part-b; refactor merged as #305; #306-#309 and #311-#313 merged; next: a macro before `:` in a chained ternary, comment runs, the line-end fact, the break after a leading comment, then the held multi-line comment search (16c6047), and the dist fix (6ae50c4, held until a list in a macro argument kept as text can break at the limit); the rest follows specs/2026-12-25-formatter-comment-layout-design.md and its review) Part B, comment break API (B1: delete CommentPass and `force_own_line`); include the modport `),`
   past a trailing comment case (~formatter_passes.hpp 3596) with a failing test first; fold in
   "break before an inline `/* */` like clang" if it fits.
4. (merged as #314, 2019789, all platforms green, 2026-12-25; six small parser fixes follow, one PR each: statement label #316 and UDP table comments #315 merged) Part C, block indent from items (C1, C2).
5. Part A, one alignment engine (A1, A2, A3; remove the second ANSI port column writer; resolve
   `classify_named()` vs `declares_variable()` (`my_if.mp ifp;`); AlignPass's copies of the parser's
   declaration walks `var_decl_semicolon`, `previous_decl_name`, `first_top_level_delim`).
   Note: the A draft says "blank lines break nothing"; owner decision A2 overrides it (a group ends at a
   comment line and at a blank line).
6. `case (s) inside`: parser role for `inside`.
7. Then sections 2-5 below.

## 2. Formatter: structure leftovers (owner: "응 5개도 넣어")

- Lexer scope walk (`formatter_lexer.hpp`, checklist G6) keeps its own closer table, opener rules
  and generic-closer list; make it a fact the lexer and SyntaxPass share.
- G1: kind/trait reads of a neighbour through a variable escape the consumer guard (95 in consumer
  code, 39 on a walked variable). Move them onto roles/items; tighten the guard if possible.
  Guard limits too: trailing-return-type functions, function pointers, explicit template args and
  free functions in other headers escape; CLAUDE.md "every free function they reach" overclaims.
- Option B: replace SyntaxPass's merged-stream `` `ifdef `` machine (`mark_pattern_key_colons()`,
  `continuation_context()`'s `` `endif `` rule) now that facts are copied from runs.
- `case_frame()` and `macro_in_expression` are linear on main (measured; the latter since #321). Nested blocks in calls, the item
  parser guard's blind spot and `lists_within` headroom: fixed in `fix/formatter-scaling` / `test/scaling-guards-cpu-time`, in
  review. Open: own-line comments inside one statement are quadratic (20,000 comments: 0.39 s after an operator, 0.86 s before
  the `;`); cause `line_continues()`, which asks each comment about the code after it. Root fix: each token's code neighbour as a
  fact computed once, after the comment-owner change.
- Crash on main: a macro nested 6000 or more deep in its own arguments at `column_limit = 60` ends in signal 11.
- A DV macro argument holding `;`: its comments sit 2 columns right of the code.
- Item parser minors (ledger T5/T9, final wave unclear): `decide()` recurses through runs of
  undecided macros though its header says no recursion; macros decided on demand get no
  case-position flags and the cached answer sticks; `macro_ends()` overwrites the last token's role
  unchecked; member_start/member_kind comments describe checks not made; comma pass sets roles with no
  None guard; a configured macro inside an expression row never probed; M5 (cheap checks last), M6
  (a characterization-only test).
- Format-off: the join hands `else` to the innermost opened block (~formatter_items.hpp 1530), wrong
  when two `begin`s open inside a format-off region; a format-off region hiding an `` `else `` whose
  later branch opens a block indents the code after it one level too deep (#279); IndentPass never
  pushes a body whose first item is a format-off region.
- SVA `always` inside parentheses gets the Process role.
- Role facts giving one `(` both a kind and a role (MacroArguments, ArrayNewInit, RandJoin,
  TaggedMember): check they are documented and consistent; the three brace-block helpers
  (`opens_statement_block()`, `opens_brace_body()`, ...) were to be consolidated.
- Delay `#(` keeps a reader-side `opens_delay()` branch (spec intended plain Grouping): drop it.
- Role step still runs on the merged stream (wasted work).
- `new[n](` has no argument-list kind; the first `.` after `(` has no NamedItemDot role.
- `is_relational_less_equal` / var-decl helpers walk back across `` `ifdef `` branches.
- Trailing-dimension role walks backward; declarator look-back is quadratic with many declarators.
- A bracket pair split across `` `ifdef `` branches can show different depths at its two ends.
- Keyword lists: endtable/endpackage/endprimitive/endconfig not in ItemBoundary; checker/config/primitive
  not in DeclarationScope (check invalid-input behaviour).
- Struct body holding only macros is not indented; 12 sites read `opens_indent_scope` instead of the
  bracket kind. Owner: indent a macro-only struct body (section 4).
- Test names citing deleted functions; dated docs still describe the removed M3 machine as kept;
  `tools/mutate_formatter.py` docstring; 17-file blank-line drift shape missing from the plan's list.
- Two dated design docs still mention `arg_count` / `always` (leave as history, or add a note).

## 3. Formatter: line breaker and layout leftovers

- Pending fixture `foreach_subscript` (no break before a `foreach` subscript `[`; clang offers one).
- From part B's review: at a limit, `x dist {...}; // c` breaks the inner braces and `/* c */` does not; clang keeps them for both
  (`breaks_for_comment`, `holds_line_comment()`; changes main's `//` output, own PR). In `if (foo(r.randomize() with {...} && ...`
  with a format-off region the `}` stands at `if` (main too).
- (fixed on fix/parser-small-items, PR after part C) From part C's oracle (main prints the same): `initial ##1 x = 1;` breaks before `##1`, `initial #1 x = 1;` does not (the parser's
  Process branch tests `@` and `#`, not `##`); the `;` after a nested property `case` (`endcase // c` / `;`) is an item of its own,
  one level too shallow. Add both to "block levels agree with slang's nesting: rare constructs".
- Main too: an operator after a timing control or a control header is read as binary or postfix (`@(e)++ i`, `@(posedge clk) | gnt` should be
  `|gnt`); own PR, corpus output changes. Labels after an assertion header or first in a statement block are not recognised.
- Seen in part C, main too: a conditional directive inside `(* ... *)` makes the formatter refuse the file; `(* k *)` / `/* b */ module` is
  not idempotent.
- From part C's review: a plain `class c // c` / `#(` puts `#(` at the class's column; clang's continuation is +4, which
  `virtual class c // c` / `#(` already has. Make the plain non-module headers follow clang (own PR).
- Search scope limits: one list item per level; a condition bracket opened before the segment. Try
  lifting each; several connections on one line (`.a(x), .b(y)`) stay long where main broke them.
- `inside {` / `dist {` items after a break sit 4 columns right of clang (#304 goal 4 not done).
- #304 known differences: a broken block followed by more arguments breaks the whole list; depth-0
  `x = std::randomize(y) with {` body indented from the statement; one-constraint over-limit block
  breaks the call before `with`; inline `/* c */` before a label/argument moves to the line above;
  the one-statement block decision takes two steps. Not tested: blocks with tabs, `begin_newline`
  and other layout options.
- Cost breaker carries (ledger, no closing record): `for` header break gives `0;` / `i < 4;` /
  `i++)` (clang keeps `i < 4; i++)`); `else if (` + unbreakable `{...}` at 60; include fragment widest
  97->99; lone line after a broken list `)` at col 4; with no limit `while (g({a, b}))` expands the
  enclosing `(`; split penalty 150 before `.a(x)` after `(` never revisited; 54 lone `|` lines when the
  search breaks after a leading `|` to save 2 columns of an overflowing comment (clang or defect?);
  a ~409-column joined port line in riscv_isa_formal/verif/io.sv.
- Line-breaker test/guard minors: guard walk regex misses `p - n`; exceptions keyed by function+text;
  `p = table[p]` walks pass; raw-kind `;` reset at formatter_line_breaker.hpp:60;
  `binary_precedence` allocates a TokenStream per call; over-long line formatter_token.hpp:386-390;
  weak/removed nested-ternary and scan-stop assertions; spec cases (`{}`, `'{}`, trailing comments,
  `;`/`,` after `)` at limit +-1) not all covered; `header_broke()` widening without a stated reason;
  OperatorIndex clang citation has no line; Task 3 minors (RF1 split cases, `BreakPlan.indents`,
  `?`/`:` as must_break_after); Task 2 clang rules not ported (NextOperator cap) are named only.
- Macro arguments: a statement argument with no `;` breaks as call arguments; empty arguments pack
  `, ,`; no extra indent after a `|->` break; a #296 unit test pins a known-bad layout (`}` and `)` on
  separate lines); `uvm_do_with(req, {...})` with `;` statements not broken inside (recheck after #304);
  a zero-argument inner macro followed by `(x)` may be read as its arguments.
- Case items: labels spanning several lines before `:`; `begin` after a label past the limit (recheck
  after #304); `A: assert (x)` / `else` stays on the label line; with no limit `A: if (c)` stays on
  the label line (clang moves it).
- Older macro/layout minors (#260-#279, recheck each after #287/#295): `(* y *) `CONN` before `.b(b)`
  loses a space; macros after labels/cross/coverpoint braces join; a bare macro eats a following
  attribute; wand/specify/extern join after `` `M(x) ``; `verilog_format: off` block-comment markers
  ignored by default; format-off `` `else `` scope; `` `ifdef `` ternary pattern-key colon; `LBL :@(e)`;
  lone `)`/`;` after a macro; a kept break doesn't break a param/port list; `#(delay);` after a
  statement macro read as a parameter list; `.field` after a macro is a new item; a macro as the first
  port pushes the next port +1 and unaligned; `` `PORTS `` then `output logic bb, cc,` splits `cc,`;
  instance aligner has the macro-row gap; cross bodies / nested constraint braces holding only macros,
  coverpoint with braces, `` coverpoint ~{`A} ``, two macros on a body's first line; in a macro row an
  earlier call splits inside `(` at limit 40; a call moved into `{ }` indents from the statement;
  `wire a, `M` / `b;` placed like a new declaration; `, /* a */` after a directive becomes a lone `,`.
- Older alignment/instance minors (#230-#257, recheck): multi-dim instance arrays `u[3:0][1:0]`,
  `` `ifdef ``-chosen module name, `bind` with an expression index, `` `NOP foo(.x(1)) `` read as an
  instance; hanging list whose first value is a comment-split `{...}`; two block comments after `#(`
  need a second format; struct bodies (hanging one-parameter list keeps scope indent, members not
  var-aligned, function header with a struct argument, long member initializer); a declaration after
  a brace-less generate `for` body gets wide padding; give-way tie picks the wrong line; narrow
  `column_limit` leaves most lines unaligned (min widths ~30); `(* k *) a = 1` lists do not align `=`;
  ports spanning lines (comment-split `input logic // c` / `[1:0] a,`) left out of port alignment;
  long `+`/`-` expressions in `assign`/struct member initializers (recheck after #295); a macro call
  ending at column 101-102 with limit 100 (compare_helper.sv); checker call-too-long gap
  (fpnew_fma_multi.sv, nested casts); `align-loose` in te_priority.sv; `{a, b} -> [$]=` in a template.
- Old label quirks kept by test: `l :` after `@e`/`@*`/`##1`, after an assertion header, first item in
  a statement block; a label after `@e` joins the `=` group while after `@(e)` it does not.
- `statement_terminator_like` indent table recheck (`logic y;` after `` `FOO ``: 6 vs 4 columns).
- Streaming/attribute/directive: a directive inside `(* ... *)` stays on one line (documented
  exception); other directives' columns (`` `timescale ``, `` `default_nettype ``, `` `pragma ``) never
  checked under owner decision A (only conditional directives at column 0).
- Branch runs: run limit counted before dedup; 16 runs on 8.3k lines 655->2597 ms; the timing guard
  cannot catch extra runs; `--log` writes one log per run, not per pass; no time/memory budget (owner:
  no cap); drift checked only under 3 configs (not `begin_newline`/hanging); new unbalanced-`ifdef` and
  #278 paths verified only by unit tests.
- Width table covers common Unicode 15 wide ranges only.
- The repo's own .sv files (26 of 284) format differently since `arg_count = 3` left
  lazyverilog.toml: reformat them or say why not.
- 7 problems in the Round X report's "Not reported" section (same on main as on #226) were never
  triaged; report: https://claude.ai/artifact/Me8BMbKDnVCRxvML2LUYEF (owner can open it; if you cannot,
  run the formatter-bug-hunt skill on var_declaration alignment instead).

**Parked 2026-12-26 (alignment goes first): comments beside a line break.** Patch: `wip/comment-lines.patch` (git am on 1050611).
Not ready. The model in it: a line end after a comment is a fact of the comment, not of the places around it.
- Done in it: the search may end a line after any block comment that leads code (clang: last return of `canBreakBefore`, cost 1000);
  code after a comment of several lines starts a line (`ContinuationIndenter::mustBreak`, `IsMultiline`); a closer on its own
  line belongs to the statement that opened it. 0 unsettled in 9000 dense inputs.
- Half done: `test_formatter_line_breaker.cpp:1072` fails (`$error(` with a leading `/* b */` breaks as a block list, hanging expected;
  cause: the last change to `comment_after_open()`); no full gate run after that; 13-18 of 3000 dense files have more columns past
  the limit than main (219-244 fewer), not all looked at.
- Not started, all in this area: a break after a leading comment (K) and then the search with comments of several lines (16c6047);
  a comma between declarators; macro arguments that hold statements; `@( )` per kind; removing the search's fallback; each token's
  code neighbour as a fact (`line_continues()` is quadratic on own-line comments); kept macro arguments (row N).
- Main too: a long event list never breaks at `or` or `,`, only at operators.
- Main too, statement alignment: a line that starts with `]` before `=` is padded (`e[2 // c` / `] = 0;`). For part A's list.

- Main too, a block that is an operand: `a && b ->` / `{` without a comment puts `{` at the operand, its body and `}` at the
  statement. Tried in `wip/statement-lines-block.patch` (2c6751a) and dropped in review: with a comment after `->` the whole block
  went to the operand's column, past the limit in 127 of 6000 constraints. Putting `{` at the statement too, as clang-format does
  on a .sv file, should repair it; not built.
- Main too: `->` binds tighter than `&&` in the line breaker (as in clang-format; the language has it the other way round), so
  `a && b -> // c` / `x == 1;` puts `x` under `b`, and a `foreach (...) {` there stands apart from its body.
- Main too: an own-line comment as the last thing in `@( )` stands at the statement's column.

**Parked 2026-12-26 (alignment goes first): server and tests.** Recorded, not fixed.
- **The nightly run is red until this is fixed** (step Invariants, since #301; 205 checks over cva6 and ibex): references use the
  new resolver, `definition_of()` does not. In the arguments of a macro that is not defined, `` `COV(~a & hit) ``, `hit` is a
  reference but has no definition; about 55 of 59 failures in ibex are `definition-backlink`. Three more: a rename is refused
  ("cannot tell whose ... is used") where a definition is found; one: the edits differ from the references. No regression of
  "go to definition": the build before #301 gives none there either. Fix: `definition_of()` asks the resolver, too.
- Ready but not in a PR: `fix/timing-guards` (4947824): the indexing guard measures CPU time; the `calls` shape is dropped, as it
  gave 4.99 against its limit of 5 with the fault put back. The listed flakes did not come back in 36 runs under load.
- Half done: `test/tools-in-ctest` (3a6a64b): the tools' own tests in CTest and in the CI path filter; `implicit_project_smoke`
  waits for the server's signs. Missing: full run, commit message, PR text; whether a rename gets the longer fuzz limit.
- `stop()` does not wake a waiter whose parse the debounce holds back.
- A listed file deleted on disk keeps its closed buffer's module in the index.
- When the background refreshes a buffer that was parsed already (its header changed), `parse_complete_cb_` is not called: an open
  file outside the filelist may keep old diagnostics. Read in the code, not reproduced.
- A changed include that is itself listed queues only that file, not its closed includers (`refresh_changed_extra_files()`; not reproduced).
- A code action on a call formats the whole file: 1 s at 10000 lines, 0.8 s of it formatting. Idea: `codeAction/resolve`.
- AutoFunc finds functions by name in open files only: go through `Analyzer::callees()`. `t(.a(1), 2)` is refused with the wrong reason.
- Test gaps: the matrix lacks `tab_align` with fixed widths; 84/88 oracle files are named where 86 are tracked; fixes made after the
  reviews of #252, #253 and #254 were not reviewed again; mutation and oracle tests cover only files that parse alone; the drift
  corpus is three RISC-V cores; 249 external syntax shapes are not in the fixtures.

## 4. Formatter: owner decisions (answered 2026-12-25)

- #304 constraint blocks: **keep** (a block of 2+ constraints in parentheses breaks even when it fits,
  clang lambda rule; M1 the block breaks). Owner: "추천대로".
- **A statement label does not break an alignment group** (owner: "label이 정렬 그룹 끊지않게").
  `a = 1;` / `bbbb = 2;` / `s1: cc = 3;` / `dddddd = 4;` form one statement `=` group; the labeled
  line's `=` aligns with the rest. This overrides the item-parser spec's "a statement label with
  LabelColon still splits it" and the A draft's LabelColon group break. Do it in part A (or before,
  if it is small): tests for a label in the middle, first and last line of a group, with and without
  `align_adaptive`, and for a `case` item label (not a statement label: say what you chose).
- Packed-dimension column: **keep the fixed sections** (dimension column after the widest type, as
  the docs say); do not switch to ibex style. Update the alignment invariant so `align-loose` does not
  flag this shape, and say so in `.claude/skills/formatter-alignment-rules`.
- Alignment groups at conditional directive lines: **keep** breaking there (clang does the same with
  `#ifdef`).
- Struct body holding only macros: **indent it** like any body (one level, same as a body with fields).
- #303 macro role: **approved** as built (it proposes a role for multi-line defines too; it skips only
  macros listed in `whitespace_sensitive`). Update the #303 spec text to match.
- Codecov: **no coverage target**; keep the status checks informational. The owner's local session
  installs the Codecov GitHub App itself.
- Issue #18: the local session comments that `column_limit` (#233) covers it and closes it.
- Arguments of a broken call (owner, 2026-12-26: "함수호출 들여쓰기 바꾸지마"): **keep** them one level in from the call's
  name. clang-format puts them one level in from the start of the line; this is a decided difference, not a bug. Do not
  change it, do not ask again (prototype branch `fix/call-indent-2` is dropped).
- Release stays excluded.

## 5. Formatter-side LSP and tools

- AutoFunc: second `;` on a nested call; `x = y + f(a) + 1;` gives `...); + 1;`; a call inside an `if`
  condition gives invalid SV (output does not compile: fix all three); the edit pulls in preceding
  comment lines ending in `= - * ? : ,`; statement start found late with leading operators (not a
  fixed point); every codeAction request on a call formats the whole file (measure); fallback path has
  no test; limit lowered by UTF-16 column, not display column; with `break_policy = "never"` block
  layout still breaks (check: `break_policy = "always"` was removed by #299).
- AutoFunc mixes byte and UTF-16 columns (`lsPosition(extent.start_col)`, incoming `col`): corrupts
  lines with non-ASCII text. Test with a CJK comment before the call.
- #303 macro role (M1 approved, see section 4): VS Code handler never run (run it in a VS Code test host if
  the cloud has one, else list as local); Neovim 0.11 handling of a toml ending in a newline; per
  request linear scan over macro entries (cache a per-name "bodies agree" fact); implicit-project check
  differs from `config_for` (cached resolver timing); auto-save edge cases rest on unrun TS.
- Flaky test `definition: unresolvable identifier stays fast on a large project`
  (tests/test_definition.cpp ~899, absolute `mean_us < 160.0`): make it a ratio guard (CLAUDE.md).
- Guard `alignment gives way in a bounded number of rounds` flaked under load (ratio 12.9, limit 12;
  5 of 5 alone): more headroom without losing the check.
- Data race on `background_publish_due_time_`: `background_index_loop()` passes the member by reference to `wait_until()`, which
  reads it after the mutex is released, while another thread writes it (ThreadSanitizer, 10 of 10 runs of
  `[sync],[includer-context],[arguments]`). Copy the time to a local first. Own PR.
- Guard `project index: an unrelated edit does not rebuild the project snapshots` (limit 1.6) and `diagram: full of one bus`
  also fail on a loaded machine; the `calls` shape of `line breaker: search time scales with nesting` guards nothing (2.9 on the
  code before #311).
- More timing guards that fail under load and pass alone (2026-12-25): `project index: an edit's include fanout does not scale
  with the project`, `line breaker: search time scales`, `formatter: calls in a concatenation after many arguments format in
  linear time`, `definition: unresolvable identifier stays fast on a large project`. One common fix for how they measure.
- `` a -> { `W } `` in a constraint or `with` block: the `{` is read as a concatenation, and the next statement joins its line.
  `a -> {b, c}` is an expression by the grammar, so the words before the brace cannot decide it; see how slang does.
- `` ok = r.randomize() with {...} && y; `` puts `&& y` on a line of its own; `std::randomize(x, y) with {..}` at limit 40
  breaks the argument list instead of the block; a block-end macro in such a block stands at the closer's column.
- 8000 lines of `` foo #(3) `I(a) `` take 2 s to format, quadratic, on main too.
- Checked and closed: shutdown is not slower after #310 (34 alternating runs each, mean difference -0.06 s, p 0.61).
- (in review, own PR) A blank at the end of a `//` comment counts in the comment's width, and the output drops it, so past a column limit the second
  run can choose another layout (up to 26 of 4000 generated statements at 80; 0 without the blank). The lexer should measure the
  text the renderer prints. Reproduce, then a small PR of its own.
- An empty statement after a broken case label (`{a, // c` / `b}:` / `;`) goes on a line of its own; clang keeps `b}:;`.
- `implicit-project-smoke` flaked once (wall-clock deadlines); `lsp-fuzz-unit`/`lsp-fuzz-smoke` fail
  under parallel ctest load; `nvim-client-smoke` fails 3 of 12 also on main: find causes.
- Tools Python tests (#291/#297) are not in CTest or CI; run them on Linux; `release.sh` only
  syntax-checked; #292 llvm-mingw build of the whole project never run.
- Test gaps: #250 alignment matrix lacks `tab_align` with fixed widths; #249 "84/88" oracle files vs
  86 tracked; #252/#253/#254 post-review fixes never re-reviewed; mutation/oracle cover only files that
  parse alone; drift corpus is three RISC-V cores only; 249 external syntax shapes not in fixtures.
- CI: macOS runners cancel jobs before start (darwin-x64 / darwin-arm64); main CI after #287/#295/
  #299/#300/#302 shows failures from cancelled macOS jobs: rerun and confirm macOS green on main.
- Codecov: after the App is installed (section 4), check the nightly upload works.

## 6. Rename / references (#301) (already in owner-decisions + STATUS; listed so nothing drops)

- Owner decisions 1-4 (size fine; fix all slowness; fix all lost renames incl. "still being read";
  fresh independent review; merge only with owner OK, squash).
- WIP on `kjoonha/rename-complete-wip`: 837f223 and a later 5b34d95 (17:50 UTC, not in STATUS) —
  build tests, full suite, time the second half; its genvar-local miss (`top.g[0].i` from another
  file, silent); IncluderWalk changes the header open path (`make_state()`), walk-cache invalidation.
- `i` partial rename in uvma_cvxif_assert.sv:101 on both builds: bug or checker?
- Merge origin/main without force push; keep cache format above main's; resample with a NEW seed,
  elaborate, compare go-to-definition; darwin-x64 rerun.
- `origin/kjoonha/review-301` holds a temporary CI job and `.review/` scripts for the next reviewer
  (97acc08): use the scripts, never merge the branch.
- rename-scripts (defcmp.py, horacle.py, wrong.py, undo_switches.py) untried on Linux; undo_switches'
  build step needs a rewrite.
- Known refusals needing real expression types (`slices[0].size`, `vif.commit_req.id`, `n.next.next`,
  `find(x) with (x.id)`, `f().m()`, covergroup argument by name, macro-only receiver, unlisted-target
  settings like RV32A); files outside the filelist / missing include path miss uses silently; a
  same-named non-virtual subclass method joins the override chain; six parts with no test that needs
  them (`subroutine_lines()`, second parse attempt race, local variable in other files, macro-call
  use, comment rule, bare `name:` guard).
- Bug on main: after a >64 KB included file is opened and closed, the next package edit shows 3 false
  syntax errors (`header_directives_only()` keeps only the first line of a multi-line macro call);
  seen with riscv_asm_program_gen.sv / riscv_instr_pkg.sv.

## 7. Other LSP features: known limits recorded in merged PRs (rename session, after #301)

Recorded as known limits, not owner-scheduled one by one; the owner's "전부" covers them. Recheck each
on main; fix what reproduces, grouped per feature, one PR per feature.
- #281 signature help / rename: same-named class field from the wrong package; formal inheriting a type
  / old-style task ports take a class field; handles of one name in two generate blocks; stale field
  type from an unsaved file; reference counts vary run to run; rename edits the wrong variable for
  `cfg.get().active`, `lib::gcfg.active`, `reg_c::inst.active`, `?:` and `` `CFG `` receivers; one header
  layout also edits `cfg.active`; warm-cache enum member lookups empty; two-projects folder loses macro
  constructors; highlight/rename slow with thousands of one field name. (Check which #301 covers.)
- #283/#286/#288 completion: interface class base members; typedef base named like a class; wildcard
  import + same-name file class offers both; nested class base; array/queue handle without index offers
  element members; `super.` offers own members after a same-named base; two projects declaring the
  same class (ClassFinder, OverrideClassView, `find_class`, scan order, tie order, `h.` completion) —
  suggested as its own PR; not checked on OpenTitan; a header outside every project loses macro-made names.
- #285 inlay hints / signature: virtual interface tasks in an open file; covergroup `sample`; typedef
  written by a macro between two classes; nested generic base can show WRONG names (fix first); macro
  header in two packages; deep typedef chains; inherited-member origin, macro-generated members and
  parameterisation hints left out; uvm_full_example.sv missing.
- #293 index cache warm start: warm-start-only references gone (core-v-verif 7, OpenTitan 3 places);
  an include only a fragment parse reaches is not watched; a missing listed file handled last; a newly
  listed file's facts twice; burst header-shard config depends on worker order; open/close without an
  edit drops uses (uvm_reg_map 350->183); extra references for uvm_report_object 5->720 and rename
  does nothing; warm start 17-30% slower.
- #282 AutoInst positional: VS Code command never clicked; Neovim smokes skipped in CI; translate_off
  refusal not run through synthesis; `` `ifdef `` choosing between includes unseen.
- #284/#289/#290 diagram: compare-with-parameter reset level unknown; case-generate not evaluated
  (false "may be one element"); "in 2 loops" wording for generate blocks; lines over 120 characters
  silently dropped; framebuf marked FIFO; partly undriven bus; deep expression stack overflow.
- #232 implicit project: if the client's answer to "Index anyway?" cannot be parsed, the promise is
  never set and the folder waits all session (`ask_to_index_past_limit`, src/server.cpp): add a
  timeout/fallback and a test.
- GitHub issue #18: handled by the local session (section 4).

## 8. Housekeeping for the cloud sessions

- Delete carrier/temporary branches when their work is merged: `handoff/cloud-structure`,
  `handoff/rename-complete`, `kjoonha/rename-complete-wip`, `kjoonha/review-301`, merged feature
  branches. The cloud proxy refuses branch deletion (403): list them in your final report for the
  owner instead.
- The old to-do that lived only in an untracked ledger is this file now.

## 9. Not for the cloud (local or owner only; listed so nothing drops)

- Release (excluded by the owner): when it happens, notes must list every default-output change since
  v2.3.2 — merged var_declaration aligner, `space_inside_paren` no longer for instances,
  `instance.align` splits 2+ named parameters, `instance.parameter_layout`, `line_length` options
  replaced by `column_limit` (default 0 = no limit), `'{default: 0}`, statement aligner skips
  const/automatic/static/var/rand/local/protected, unknown macro keeps its line break, #265 #268 #269
  #271 #273-#280 #287 #295 #296 #299 (arg_count / "always" removed; its text is in the #299 PR body)
  #300 (`CSR_X: if (we)` split) #302 #303 #304.
- local: Windows Defender exclusions added on m8 (lv-wt, orca workspaces, Temp\claude, llvm-mingw,
  compiler/cmake/ninja/fmt processes): review or remove.
- local: m8 git turned 32 LF fixtures CRLF after a rebase: check `core.autocrlf`.
- local: an implementer once killed every python.exe on m8; other sessions' jobs may have stopped.
- local: m8 nvim MCP server disconnected.
- local/owner: explain-easy skill upload to claude.ai; fired one-off routines in the routines list.
- Owner promise not delivered: real examples of default-config list drift and cva6 pattern shapes
  (#295 era); the cloud session can produce them from drift on request.
- Found in review 13 (main too): `assert property (@(posedge clk) a dist {..})` past the limit keeps an odd indent; `1: assert (a)`
  stays on its label's line while its `else` goes under it. An inline constraint inside `[..]` prints `a<1`: the operator
  spacing rule reads `bracket_depth`, not whether the operator is the constraint's own.
- Found in review 14 (main too): (a) done, #335. (b) The
  "holds only macros" body check asks `paren_depth > 0` for "is this `{` an operand": `` coverpoint q[{`A}] { `` lays `` {`A} ``
  out as a body. It runs before the bracket kinds are final, so it cannot read `in_expression_bracket`. (c) A broken body in the
  first item of a `{` list stands from the line's column; clang-format indents it from the item. A test pins today's layout.
- DROPPED (measured 2026-12-26): go to definition on a plain name that nothing declares scans every closed file. 0.36 ms per request with
  1,597 shards, 1.97 ms with 7,985; a name map would add 0.7-1.5 ms and 3.7-7.7 ms to every publish, and miss files not yet published.
- RtlTree answers "no hierarchy found" when the parse takes longer than the 800 ms #327 waits, and gives a partial tree without
  saying so while the project still loads (3 and 200 files: every child listed, no file for any). Ruling: answer at once and say
  that the file or project is still being read; do not wait, as requests are serialized.
- Found in review 15 (main too, valid code): brackets opened and closed in the branches of a chain inside an expression: 21 of
  10,000 random statements change on a second run. Smallest: `` initial foo(z, b + q[a `ifdef X0 + {cccccccccc, b} & f(cccccccccc
  `else + b + f(a `endif )]); `` (each directive on its own line): the `` `else `` line moves 5 columns left. Damaged text: an
  extra `)` inside `with { }` (8 of 3000), and `a == f({b, c); }` glues the next constraint onto one line.
- Found in the RtlTree review (main's `close()` reads the same, not run there): a listed file opened while its first read runs and
  closed before its shard is built stays out of the index until something else reads it. `Analyzer::close()` queues the file again
  only if it already has a shard; the question is whether the file is listed. Own PR.
- Review of the rename race fix: `Analyzer::stop()` does not wake a request that waits for a parse held back by the debounce; it sits out its limit (main too).
- Windows has a 1 MB stack: 400 calls with blocks nested in each other end the server there with a column limit (#340 and the nested-blocks PR after #341 fix it).
  Before a PR on recursive code, run its tests with `ulimit -s 1024` on Linux.
- The nightly memory check builds the whole test program with ASan and runs only `[invariants]`. The existing rename tests fail under it at once,
  so the bug of #301 would have been found before the merge. Run the whole suite (or all but `[scaling]`) there; measure the time first.
- Review 18: `//` with thousands of blanks and then text ends the server (5,000 with a 1 MB stack, 40,000 with 8 MB, no column limit needed):
  the format-off pattern (a user option) runs in `std::regex`, which calls itself once per character. OWNER DECISION (2026-12-26): change the engine to
  boost::regex, already in the build through slang, for the format markers, lint and AutoFF. The patterns that differ go in the release note. In work.
- (PRs open) a lost edit behind a background reparse; a file that cannot be read with its macros read again after every edit.
- Rename through a file that cannot be read with its macros (nested too deeply) is silently incomplete: it must refuse and name the file,
  as it does for names it cannot follow. The result "cannot be read" is stored since the PR above; refuse from it. Main too.
- A changed include on disk: `refresh_changed_extra_files()` reads the reported file, not the closed files that include it. Main too.
- Formatting edits in a CRLF file write LF line ends in the edited lines (AutoFunc at least; reproduce, one owner of line ends in edits).
- Nightly fuzz of 2026-12-26 (main 4d4b67c): references and rename read a value that is gone when a design unit is declared twice
  (`Project::parts()` returns a view of its argument, `add_twins()` gives it a temporary; since #301). In work.
- Review 17: formatting time grows with the square of the bracket depth or a little worse (`(` 14,000 deep: 3 s, main too).
- Found in review 16: (a) with no column limit, nested blocks still cost the square of their depth (main too). (b) The nested-block
  guards miss two milder faults: reading every token of a skipped body (2.7 of 3) or the lists inside it (2.3 of 3).
- Deep nesting on main: `ExpressionShape::parse()` and `break_long_lines()`'s `statements` recurse per level and overflow the stack
  at limit 60 (in work); nested `` `ifdef `` at depth 1000 takes 5 s, with `` `else `` 9 s (cause to find).
