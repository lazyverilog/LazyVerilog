# Formatter: one annotator Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Every token's role and every bracket's kind is decided once, in SyntaxPass; one keyword table replaces the duplicated keyword lists; consumer passes stop classifying tokens, and a test keeps it that way.

**Architecture:** Three facts in `formatter_token.hpp` written only by SyntaxPass: `TokenRole role`, `BracketKind bracket` (on both partners) and a constexpr `keyword_traits(TK)` table. They replace the role booleans of `TopologyFacts`/`SyntaxFacts` and the consumer-side predicates. Roles that need to know where an item starts (`NonblockingAssign`/`LessEqual`, unary/binary, `InstancePorts`, `GateTerminals`, `InstanceParams`, `NamedConnection`, statement vs item label) are part ③'s (the item parser writes them, spec ③ step 2); their predicates stay, on the guard's ITEM allowlist. `[format.macros]` role lookup moves to the fact stage so no fact reads a later pass's output.

**Tech Stack:** C++20 header-only (`namespace svfmt`), slang lexer, Catch2.

**Spec:** `docs/superpowers/specs/2026-12-22-formatter-structure-design.md`, part ②.
**Inventory (read it):** `docs/superpowers/plans/2026-12-22-formatter-one-annotator-inventory.md` — every role fact, every consumer classification call with its verdict (ROLE / ITEM / LAYOUT), the duplicated keyword sets and their differences, order hazards and depth loops, with file:line at `3d81d49`.

## Global Constraints

- `CLAUDE.md` "Formatter" rules hold: token-based, idempotent, the token stream never changes, each pass writes only its own metadata, no `input_trivia` reads in passes beyond the three listed exceptions, no per-pass `` `ifdef `` state machine inside a run.
- `role`, `bracket` and `keyword_traits` are written only by SyntaxPass (the lexer may keep its own lexeme facts). A builder may add values; never a parallel boolean.
- Every boolean a role or bracket kind replaces is deleted in the task that replaces it. `enclosing_open`, `matching_token`, the depth facts and the context flags (`in_covergroup`, `in_modport`, `in_clocking_block`, `in_property_expr`, `in_production`, `in_attribute_instance`) stay.
- Output does not change, except: an instance right after `endcase` is laid out as an instance (spec), and the keyword-set fixes of Task 2, each with its own test. Drift on the external corpora must show only those.
- Walking to a neighbour for layout (width, line start) is not classification and stays, under a layout-named helper.
- Source files are CRLF: keep line endings (`git diff` shows no whole-file churn).
- Build: `cmake --build build --target lazyverilog-tests lazyverilog-fmt -j3`. If cmake/ninja/clang are not on PATH, prepend `C:/Users/g1004/AppData/Roaming/Python/Python313/Scripts` and `C:/Users/g1004/AppData/Local/Microsoft/WinGet/Packages/MartinStorsjo.LLVM-MinGW.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe/llvm-mingw-20261117-ucrt-x86_64/bin`.
- Every task ends with `[formatter]~[scaling]` and `[scaling]` green.

## Review Focus

- A `{` that is both after a keyword and inside an expression (`constraint c { x inside {a, b}; }`, `'{a: {1, 2}}`): the inner brace is `Concat`/`Pattern`, the outer `BraceBlock` — spacing and wrapping unchanged.
- `#` in every position: delay `#5`, `#(1:2:3)`, parameter `#(.W(8))` in a header, in an instance, in a class type `c#(int)`, cycle delay `##1`: same spacing as before.
- `@` in a covergroup or clocking header (sampling) vs in a statement (event control): same spacing as before.
- A macro configured as a block opener/closer in `[format.macros]` around a `do ... while`: `ends_do_while` agrees between a plain file and the same file with an `` `ifdef `` elsewhere (merged re-run).
- A file that hits every keyword trait (each `end*`, `join*`, design units, `final`, `program`, `checker`, `config`, `primitive`): output unchanged except the Task 2 fixes.

---

### Task 1: `keyword_traits(TK)` table (pure refactor)

**Files:**
- Modify: `src/features/formatter_token.hpp` (new `KeywordTrait` bits and `keyword_traits()`)
- Modify: `src/features/formatter_passes.hpp` (the keyword predicates and inline lists listed in the inventory, section C)
- Modify: `src/features/formatter_lexer.hpp` (its `pairs`/`kOpeners`/`opens`/`walls_generic_closer` lists, section C)
- Create: `tests/test_formatter_annotator.cpp` (register in `CMakeLists.txt` next to `tests/test_formatter_branches.cpp`)

**Interfaces:**
- Produces: `enum KeywordTrait : uint32_t` (bit flags) and `constexpr uint32_t keyword_traits(TK k)`, plus `constexpr bool has_trait(TK k, KeywordTrait t)`. One bit per keyword set that exists today, named for what the set means (e.g. `OpensBlock`, `ClosesBlock`, `ControlWithHeader`, `SingleStatementControl`, `OuterOpen`, `OuterClose`, `ClosesDesignUnit`, `DeclarationScope`, `UnitLevelSync`, `ProceduralBlock`, `Assertion`, `DeclarationLeading`, `ItemBoundary`, ...). Membership of every bit equals today's set exactly.

- [ ] **Step 1: Failing tests**

In `tests/test_formatter_annotator.cpp`, tag `[formatter][annotator]`: one `TEST_CASE("annotator: keyword traits match the sets they replace")` that, for every `TK` value the old predicates accept, checks `has_trait(k, X) == old_predicate(k)` for each predicate converted (`is_control_keyword`, `is_single_stmt_control`, `is_open_block`, `is_close_block`, `is_outer_open`, `is_outer_close`, `closes_design_unit`, `is_block_design_unit_open`, `is_procedural_block_keyword`, `is_var_decl_leading_keyword`, `is_declaration_scope`, `is_unit_level_sync_keyword` where it takes a TK). Iterate `TK` over its full range (`slang::parsing::TokenKind` values from 0 to the last enumerator). Write it before the table exists: it fails to compile, which is the RED.

- [ ] **Step 2: Implement the table; turn each predicate into a one-line `has_trait` call; replace the inline lists (inventory C: `at_statement_start` owners, `follows_generate_control`, AlignPass `control_owned`, `simple_statement_end_from::opens_case`, WrapPass header-break set, `closes_control_header`, the lexer lists) with traits.** Where an inline list differs from every existing set, give it its own bit rather than reusing a near match: this task changes no membership.

- [ ] **Step 3: Run** `./build/lazyverilog-tests.exe "[annotator]"`, `"[formatter]~[scaling]"`, `"[scaling]"` → all pass, no other test changed.

- [ ] **Step 4: Commit** `refactor(formatter): one keyword trait table for the keyword sets`

---

### Task 2: Keyword-set fixes (one commit each, test first)

**Files:**
- Modify: `src/features/formatter_token.hpp` (trait membership)
- Test: `tests/test_formatter_regressions.cpp`

**Interfaces:**
- Consumes: Task 1's traits.

For each divergence below: write a regression test showing the wrong output today (input, actual today, expected), watch it fail, change the trait membership, watch it pass, run the suite, commit. If you cannot produce an input where today's output is wrong, do not change the membership: write a ledger note (`Ruling: <set> keeps <member> out — no input shows a difference`) in your report instead.

1. Item boundary (`is_basic_sv_item_boundary` / `follows_module_item_boundary`) lacks `endcase`. Test (from the spec): `module m;\n  case (P)\n    0: sub u0 (.a(a));\n  endcase\n  sub u1 (.a(a), .bb(bb));\n  sub u2 (.a(a), .bb(bb));\nendmodule\n` → `u1` laid out like `u2` (an instance, not a call). Commit `fix(formatter): an instance after endcase is an instance`.
2. Item boundary lacks `join`, `join_any`, `join_none`, `endtable`, `endconfig`, `endprimitive`, and the design-unit closers.
3. `is_declaration_scope` lacks `checker`, `config`, `primitive` (the lexer's `walls_generic_closer` has them).
4. `is_unit_level_sync_keyword` lacks `final` and `program`.

- [ ] Steps per item: test → RED → membership change → GREEN → `[formatter]~[scaling]` → commit `fix(formatter): <what the user sees>`.

---

### Task 3: `BracketKind` from the facts that exist

**Files:**
- Modify: `src/features/formatter_token.hpp` (`enum class BracketKind`, field `BracketKind bracket{BracketKind::None}` in `SyntaxFacts`)
- Modify: `src/features/formatter_passes.hpp` (SyntaxPass fills it; consumers in inventory A/B rows for these facts)
- Test: `tests/test_formatter_annotator.cpp`

**Interfaces:**
- Produces: `enum class BracketKind { None, ArgList, PortList, ParamList, SubroutineFormals, Concat, Replication, Pattern, Dimension, Repetition, BraceBlock, StructBody, Grouping }` (more values come in Tasks 4 and 6). Set on the opener and its `matching_token`.
- Deletes: `opens_struct_body`, `opens_brace_block`, `is_replication_brace`, `is_repetition_bracket`, `starts_argument_list`, `ends_argument_list` (dead), `starts_parameter_list`, `starts_port_list`, `opens_subroutine_formals`; and the predicates `is_struct_or_union_body_brace`, `is_expression_brace`, `is_statement_block_list`, `is_function_task_declaration_open` become reads of `bracket` (delete them, update callers).

- [ ] **Step 1: Failing tests** — `TEST_CASE("annotator: bracket kinds")` with a helper `facts(src)` (TokenCollector + `SyntaxPass{}.run`) and `kind_at(t, nth_token_text)`; assert, each on both partners:
  - `f(a, b)` → `ArgList`; `module m (input a);` → `PortList`; `module m #(parameter W = 1) ();` → `ParamList`; `function void f(int a);` → `SubroutineFormals`;
  - `{a, b}` → `Concat`; `{4{a}}` inner `{` → `Replication`, outer → `Concat`; `'{a: 1}` → `Pattern`; `logic [7:0] x;` → `Dimension`; `a[*3]` → `Repetition`;
  - `constraint c { x < 4; }` → `BraceBlock`; `struct packed { logic a; } s;` → `StructBody`; `(a + b)` → `Grouping`.
- [ ] **Step 2: RED** (`"[annotator]"` fails to compile or fails).
- [ ] **Step 3: Fill `bracket` at the end of SyntaxPass from the existing logic; migrate every consumer read and the four predicates; delete the booleans.**
- [ ] **Step 4: GREEN** `[annotator]`, `[formatter]~[scaling]`, `[scaling]`.
- [ ] **Step 5: Commit** `refactor(formatter): bracket kinds replace the bracket booleans`

---

### Task 4: `TokenRole` for roles that need no item start

**Files:**
- Modify: `src/features/formatter_token.hpp` (`enum class TokenRole`, field `TokenRole role{TokenRole::None}` in `SyntaxFacts`; more `BracketKind` values)
- Modify: `src/features/formatter_passes.hpp` (SyntaxPass; consumers per inventory B rows marked ROLE for these)
- Test: `tests/test_formatter_annotator.cpp`

**Interfaces:**
- Produces: `enum class TokenRole { None, CaseItemColon, BlockNameColon, LabelColon, PatternKeyColon, UseClauseColon, MinTypMaxColon, TernaryQuestion, TernaryColon, RangeColon, DelayHash, ParameterHash, EventControl, SamplingEvent, NamedItemDot, StreamOperator, BlockItemSemicolon, ForHeaderSemicolon }` and `BracketKind` += `EventList, ControlHeader, Strength, Stream`. `LabelColon` covers today's `is_item_label_colon` (statement and item labels together, as today; ③ splits it).
- Deletes: `is_case_item_colon`, `is_block_name_colon`, `is_item_label_colon`, `is_pattern_key_colon`, `is_use_clause_colon`, `is_min_typ_max_colon`, `separates_brace_block_items`; consumer calls of `is_covergroup_event_at`, `is_named_clocking_event_at`, `closes_control_header`, `closes_strength`, `is_stream_operator_at`, `dot_keeps_space_after`'s classification, and the spacing_gap re-derivations listed in inventory B (`bracket_depth` range test, innermost-`[` walk, `new(` re-detection).

- [ ] **Step 1: Failing tests** — `TEST_CASE("annotator: token roles")`: for each value, one input and the token it lands on, e.g. `case (s) 1: x = 1; endcase` → the `:` is `CaseItemColon`; `begin : b` → `BlockNameColon`; `a_x: assert property (p);` → `LabelColon`; `'{a: 1}` → `PatternKeyColon`; `#(1:2:3)` → both `:` `MinTypMaxColon`; `x = c ? a : b;` → `TernaryQuestion`/`TernaryColon`; `logic [7:0] x;` → `RangeColon`; `#5 x = 1;` → `DelayHash`; `sub #(8) u();` → `ParameterHash`; `@(posedge clk) x = 1;` → `EventControl`, `(` → `EventList`; `covergroup g @(posedge clk);` → `SamplingEvent`; `.clk(clk)` → `NamedItemDot`; `{<<8{x}}` → `StreamOperator`, `Stream`; `for (i = 0; i < 4; i++)` → both `;` `ForHeaderSemicolon`, `(` `ControlHeader`; `constraint c { a; b; }` → `;` `BlockItemSemicolon`; `(strong0, weak1)` → `Strength`.
- [ ] **Step 2: RED.**
- [ ] **Step 3: SyntaxPass fills `role` (from the existing writers, then the macro-independent derivations now in consumers); migrate consumers; delete booleans and predicates.**
- [ ] **Step 4: GREEN** `[annotator]`, `[formatter]~[scaling]`, `[scaling]`.
- [ ] **Step 5: Commit** `refactor(formatter): token roles replace the colon booleans and consumer checks`

---

### Task 5: Keyword roles

**Files:** `src/features/formatter_token.hpp`, `src/features/formatter_passes.hpp`, `tests/test_formatter_annotator.cpp`

**Interfaces:**
- Produces: `TokenRole` += `ForkBlock, Process, PropertyOperator, Prototype, DesignUnitOpen, DoWhileWhile, IntraAssignRepeat, ScopeOpen, ScopeClose`.
- Deletes: `is_prototype`, `opens_design_unit`, `ends_do_while`, `is_intra_assignment_repeat`, `opens_indent_scope`, `closes_indent_scope` booleans; consumer calls of `is_fork_block_open`, `is_procedural_block_at`, `is_property_operator_keyword`, `opens_indent_scope_at`, `closes_indent_scope_at` (IndentPass, `controlled_body_extents`, spacing_gap) read the role.

- [ ] **Step 1: Failing tests** — one per value (`fork ... join` → `ForkBlock` on `fork`; `initial` → `Process`; `if` inside `assert property (a |-> if (b) c else d)` → `PropertyOperator`; `extern function void f();` → `Prototype` on `function`; `module` → `DesignUnitOpen`; `do x++; while (x < 4);` → `DoWhileWhile` on `while`; `x = repeat (3) @(posedge clk) y;` → `IntraAssignRepeat`; `begin`/`end` → `ScopeOpen`/`ScopeClose`).
- [ ] **Steps 2-5:** RED → fill in SyntaxPass, migrate, delete → GREEN (three suites) → commit `refactor(formatter): keyword roles replace the keyword booleans`.

---

### Task 6: Macro roles in the fact stage; the fact stage reads no pass metadata

**Files:** `src/features/formatter_token.hpp` (an immutable per-token macro role from `[format.macros]`), `src/features/formatter_passes.hpp` (MacroPass split; `simple_statement_end_from` and every fact-stage reader of `mutable_.macro.*`, inventory D), `tests/test_formatter_annotator.cpp`, `tests/test_formatter_branches.cpp`

**Interfaces:**
- Produces: `SyntaxFacts::macro_role` (or a field in `LexemeFacts` set before SyntaxPass — the builder picks; it must be written before SyntaxPass runs and never by a consumer). MacroPass keeps the decisions it makes (statement ends, `keeps_line_break`, suppress flags) and reads the role from the fact.
- Deletes: every read of `mutable_` in SyntaxPass and in the free functions SyntaxPass calls.

- [ ] **Step 1: Failing test** in `tests/test_formatter_branches.cpp`: a file with a macro configured as a block opener/closer (`FormatOptions` macro config, as existing macro tests set it) around a `do ... while`, formatted alone and with an unrelated `` `ifdef X `` / `` `endif `` added at the top; the `do ... while` lines must be identical in both outputs. And in `[annotator]`: SyntaxPass on a stream whose `mutable_` macro fields are pre-filled gives the same facts as on a fresh stream.
- [ ] **Steps 2-5:** RED → move the role lookup, make the fact stage read the immutable role only → GREEN (three suites) → commit `refactor(formatter): macro roles are a fact; facts never read pass output`.

---

### Task 7: The roles that need no item start, still classified in WrapPass

**Files:** `src/features/formatter_token.hpp`, `src/features/formatter_passes.hpp`, `tests/test_formatter_annotator.cpp`

**Interfaces:**
- Produces: `BracketKind` += `EnumBody, ModportPorts, ConstraintBrace` (constraint / `dist` / `bins` braces), and `SubroutineFormals` also for `sequence`/`property`/`let`/`covergroup`/`checker` formals.
- Migrates: WrapPass's own classification of these (inventory B, WrapPass dispatch rows marked ROLE for them, e.g. the enum body at P:5363-5372 and the formals list at P:5494-5506).

- [ ] **Steps:** failing role tests (one input each) → RED → fill in SyntaxPass, migrate → GREEN (three suites) → commit `refactor(formatter): enum, modport, constraint and formal lists are bracket kinds`.

---

### Task 8: Depth loops, layout helpers, and the guard

**Files:** `src/features/formatter_passes.hpp`, `tests/test_formatter_invariants.cpp`

**Interfaces:**
- Produces: layout-named neighbour helpers (`prev_on_line()`, `next_on_line()` or similar) used for the LAYOUT calls of inventory B; consumers no longer call `prev_code(`/`next_code(`.
- Produces: the guard test.

- [ ] **Step 1: Write the guard test (RED)** `TEST_CASE("invariant: consumers do not classify tokens", "[formatter][invariants]")`: read `src/features/formatter_passes.hpp` (path from `LAZYVERILOG_SOURCE_DIR` as other source-reading tests do, or the same mechanism `test_formatter_invariants.cpp` already uses), find each `class XPass final` body of MacroPass, IndentPass, WrapPass, CommentPass, SpacingPass, AlignPass, BlankLinePass by brace matching, plus the bodies of the consumer free functions named in a list in the test (`spacing_gap`, `line_continues`, `continues_from_prev`, `list_indent_rule`, `continuation_context`, `is_blank_line_boundary`, and the consumer-only helpers of inventory B). Fail on `prev_code(`, `next_code(`, or a call to any retired predicate (list in the test). An `ITEM_ALLOWLIST` in the test names the predicates part ③ replaces (`at_statement_start`, `follows_module_item_boundary`, `is_instance_port_open`, `is_gate_terminal_open`, `is_relational_less_equal`, `in_prefix_position`, `is_var_declaration_trailing_dimension_open`, `starts_new_statement_keyword`, `macro_statement_end`, `continues_from_prev` internals, and the other ITEM rows of inventory B); calls to those are allowed until ③ deletes them. The test prints each offending function and call.
- [ ] **Step 2: Fix every offender:** LAYOUT calls → the layout helpers; ROLE calls left over → read `role`/`bracket` (add a value if one is missing); depth loops of inventory E marked "yes" → compare `enclosing_open` (or the depth facts' equality with the line's first token, which matches today's recovery past an unmatched closer).
- [ ] **Step 3: GREEN** guard + `[formatter]~[scaling]` + `[scaling]`.
- [ ] **Step 4: Commit** `refactor(formatter): consumers read roles; a test keeps classification in SyntaxPass`

---

### Task 9: Docs, drift, ctest

**Files:** `CLAUDE.md` ("Formatter"), `docs/superpowers/specs/2026-12-22-formatter-structure-design.md` (part ②: the final value lists and which roles moved to ③)

- [ ] **Step 1:** `CLAUDE.md` "Formatter": one bullet — token roles, bracket kinds and keyword traits are SyntaxPass facts; consumers read them and never classify (guard: invariant "consumers do not classify tokens"); a new role is a new enum value, never a boolean.
- [ ] **Step 2: Drift.** Base binary: `C:/Users/g1004/AppData/Local/Temp/claude/s/214189196818/scratchpad/fmt-annot-base.exe` (built at the branch base). Format every `.sv`/`.svh`/`.v` under `C:/Users/g1004/AppData/Local/Temp/claude/s/653853661542/scratchpad/ext/` with both binaries (empty dir with an empty `lazyverilog.toml`), list differing files and refusals, explain each difference. Expected: only the `endcase` instance shape and Task 2 fixes. Anything else is a regression to fix in this task with a test.
- [ ] **Step 3:** `ctest --test-dir build` (build all targets first) → 100%.
- [ ] **Step 4: Commit** `docs(formatter): roles, bracket kinds and keyword traits are SyntaxPass facts`
