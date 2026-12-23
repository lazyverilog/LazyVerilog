# Formatter Item Parser (part ③) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Decide item boundaries, brace-less body extents, macro statement ends and the item-dependent token roles once, in an item parser inside SyntaxPass, and make every consumer read them; empty the guard's `item_allowlist`.

**Architecture:** SyntaxPass runs three steps: (1) brackets/depths and the roles that need nothing else (today's code), (2) `StructureParser` — one forward, keyword-driven pass over code tokens that writes per-token item facts and the roles/kinds that depend on where an item starts, (3) the remaining roles that read items. Consumers (MacroPass … BlankLinePass) replace their statement-start scans, body-extent walks, continuation whitelist and macro re-query loop with item reads. On the merged stream of a file with conditional directives, the non-index facts are copied from the run that owns each token; index facts are recomputed.

**Tech Stack:** C++20, header-only `namespace svfmt` (`src/features/formatter_*.hpp`), Catch2, CMake/Ninja (llvm-mingw on this machine).

**Spec:** `docs/superpowers/specs/2026-12-22-formatter-structure-design.md` — sections "③ Items", "As built (part ②)" incl. its ③ checklist, "Expected output changes", "Testing". **Inventory** (sites, line numbers at b2859e0): `docs/superpowers/plans/2026-12-22-formatter-item-parser-inventory.md` (sections A–K below are its sections).

## Global Constraints

- Everything in `CLAUDE.md` "Formatter" holds: token-based, idempotent, token stream never changes (`exit 2` safety), each pass writes only its own metadata, no `input_trivia` reads except the three listed exceptions, no per-pass `` `ifdef `` state machines inside a run.
- Item facts, roles and bracket kinds are written only by SyntaxPass (its `StructureParser` step included). A new role is a new enum value, never a boolean. Consumers read; they never classify.
- The parser never refuses input: unparseable code, unexpanded macros and half-written files format as today (`Unknown` items).
- Output does not change, except the spec's ③ rows and the do-while-macro bug: `localparam // p` / `P = 1;` → continuation indent; `#5 // wait` / `y = 1;` → continuation indent; `l1: // first` / `x = 1;` → continuation indent; `` do `STEP(i) while (i < 4); `` (and `` do `MY_STMT(x) while (c); `` with or without `statement_like`) → the `while` is the `do`'s closing `while` (`do` / `` `STEP(i) `` / `while (i < 4);`). Each gets a regression test in the task that changes it. Any other difference in a task's output comparison is a regression to fix in that task, unless the task names it as allowed.
- Not fixed here (spec): a statement label still splits a statement alignment group.
- Performance: ③ adds one linear pass; `[scaling]` guards pass.
- Source files are CRLF (keep CRLF); `CLAUDE.md` is LF.
- Output comparison per task: base binary `C:/Users/g1004/AppData/Local/Temp/claude/s/214189196818/scratchpad/fmt-items-base.exe` (built at b2859e0) vs the task's head, on repo `.sv` files + `C:/Users/g1004/AppData/Local/Temp/claude/s/653853661542/scratchpad/ext/` (ibex, cva6, cv32e40p) × 6 configs (default, `column_limit = 40`, `[format.macros]` with corpus macros, the call/declaration spacing options, `begin_newline = true`, `indent_size = 3` + `align`), ≤3 parallel processes. After a task that intends a change, later tasks compare against the previous task's head binary.

## Review Focus

1. Half-written or invalid code (no `endmodule`, missing `endcase`, unclosed `(`, stray `end`) — formats exactly as today, never exit 2, never a crash. Test: Task 1 `items: recovery never fails` + Task 1 comparison over a broken-input file set.
2. An unknown, unconfigured macro on its own line inside a statement, a port list, a case item and between module items — stays where it is today. Test: Task 5 `items: unknown macro boundaries`.
3. A directive inside an item (`` `ifdef `` in a port list, between `if` and `else`, splitting an event list) — the item is not split. Test: Task 1 `items: a directive inside an item does not split it`, Task 2 merged-facts test.
4. A format-off region that starts or ends mid-item, or hides a directive. Test: Task 1 `items: format-off region` and Task 8 continuation test over it.
5. Deep nesting and long files (nested brace-less `if`/`else` 200 deep, 20k-line file) — linear time. Test: Task 1 `[scaling]` case "item parser is linear".

---

### Task 1: Item facts and `StructureParser` (no reader)

**Files:**
- Create: `src/features/formatter_items.hpp` (`StructureParser`)
- Modify: `src/features/formatter_token.hpp` (ItemKind, SyntaxFacts fields), `src/features/formatter_passes.hpp` (SyntaxPass calls the parser after `finish_bracket_kinds()`/`finish_roles()`; reset on re-run), `src/features/formatter_log.hpp` (log the new facts)
- Test: create `tests/test_formatter_items.cpp` (`[formatter][items]`, register in `CMakeLists.txt` next to `tests/test_formatter_annotator.cpp`); modify `tests/test_formatter_cst_oracle.cpp`, `tests/test_formatter_scaling*.cpp` (wherever `[scaling]` cases live)

**Interfaces:**
- Produces (formatter_token.hpp):
  - `enum class ItemKind : uint8_t { None, Statement, Declaration, Instance, CaseItem, Label, Attribute, MacroItem, BlockHeader, BlockFooter, DirectiveLine, CommentLine, Unknown };` (`None` only on tokens no item owns, i.e. never on a code token after this task)
  - `SyntaxFacts` fields: `size_t item_first{npos}` (first token of the item this token belongs to, prefixes included — an item's identity), `size_t item_parent{npos}` (first token of the enclosing header item, npos at top), `bool starts_item{false}` (true exactly on `item_first` tokens), `ItemKind item_kind{ItemKind::None}` (the kind of the token's own part: `l1` and its `:` are `Label`, the rest of `l1: x = 1;` is `Statement`), `uint16_t item_level{0}` (nesting: design unit 0, each block / brace-less body / case item body +1).
  - Item storage is per token only (no side table): `TokenStream` stays `std::vector<Tok>`. **(author's call — the spec leaves storage to the builder)**
- Produces (formatter_items.hpp): `class StructureParser { public: explicit StructureParser(TokenStream&); void run(); };` — reads `matching_token`, `role`, `bracket`, `has_trait`, `macro_role`, `ends_source_line`; never scans backward; writes only the item fields.
- Rules (spec "How it parses", restated as decisions): an item ends at its `;`, at the `)` of a control header (body = next item, level +1, parent = header), at `begin`/`fork`/`{` (BlockHeader ends there), at the matching `end*`/`join*`/`}` (BlockFooter; a `: name` after it belongs to the footer). `l1:` and `(* … *)` are prefix parts of the item they precede (not `starts_item` on the following token). Timing controls `@(...)`/`#d` are part of the statement they control. `else` and a do-while's `while (...)` are `BlockHeader`/`Statement` parts at the level of their `if`/`do`. A case item label up to its `CaseItemColon` is a `CaseItem` header; its body is an item one level deeper. Own-line comments between items are `CommentLine` items attached to the next item; trailing comments belong to the item they trail. A directive line between items is a `DirectiveLine` item at the enclosing level; inside an item it belongs to that item. Macro statement end in this task: the existing decision (`may_end_macro_statement` / `macro_role`) is read as-is (Task 5 moves it). Anything else is `Unknown` up to the next `;`, block keyword or enclosing closer.

- [ ] **Step 1: Failing tests** in `tests/test_formatter_items.cpp`, helper `items(src)` = collect + SyntaxPass, returns per code token `{text, starts_item, item_kind, item_level, text of item_parent token or ""}`. One TEST_CASE per row, asserting the listed tokens:

| Test | Input (inside `module m; … endmodule` unless shown) | Assert |
|---|---|---|
| `items: module items` | `module m; wire a; assign b = c; sub u (.a(a)); endmodule` | starts_item on `module`(BlockHeader,0) `wire`(Declaration,1) `assign`(Statement,1) `sub`(Instance,1) `endmodule`(BlockFooter,0); none on `a`,`b`,`u` |
| `items: brace-less bodies` | `initial if (a) x = 1; else y = 2;` | `initial`(Statement,1) `if`(BlockHeader,2,parent `initial`) `x`(Statement,3,parent `if`) `else`(BlockHeader,2) `y`(Statement,3,parent `else`) |
| `items: label prefix` | `initial begin l1: x = 1; end` | `l1` starts_item, kind Label; `x` not starts_item, kind Statement, same item_first as `l1` |
| `items: timing control` | `initial begin #5 y = 1; @(posedge c) z = 2; end` | `#` and `@` start items; `y`, `z` do not |
| `items: case items` | `always_comb case (s) A: x = 2; default: x = 0; endcase` | `A`(CaseItem) starts; `x` after `A:` starts (Statement, level +1, parent `A`); `endcase` BlockFooter |
| `items: do-while` | `initial do x++; while (c);` | `do` starts (BlockHeader); `x` starts (Statement, level +1, parent `do`); `while` starts (Statement, the `do`'s level, item_parent = the `do`'s own item_parent) |
| `items: directive inside an item does not split it` | `module m(input a,\n\`ifdef X\n input b,\n\`endif\n input c); endmodule` | only `module` and `endmodule` start items; the directives have item_first = `module` |
| `items: directive between items` | `` wire a;\n`ifdef X\nwire b;\n`endif `` | `` `ifdef `` / `` `endif `` start DirectiveLine items |
| `items: format-off region` | a `// verilog_format: off` … `on` region holding `wire a;` between two `assign`s | no crash; the region's tokens belong to one item each side as today's passthrough; both `assign`s start items |
| `items: recovery never fails` | 6 broken inputs: no `endmodule`; `case` without `endcase`; `assign x = (a + ;`; stray `end`; lone `` `M( ``; `module m(` at EOF | `run()` returns; every code token has `item_kind != None`; `item_first <= i` |

- [ ] **Step 2: Extend `[cst-oracle]`**: new TEST_CASE `items agree with slang statement and member starts` over the same fixture set as the existing oracle: every slang `StatementSyntax`/`MemberSyntax` first token located in the file (non-macro, active branch) is a `starts_item` token, and every `starts_item` code token is such a start or in a named known-difference class (inventory J: prefix label/attribute, timing control, BlockFooter, `else`, do-while `while`, case item body, macro item, directive/comment line, generate region, ANSI port, `for` header declaration, class-item qualifier, DPI import). Print each mismatch with file:line; fail on any outside the classes.
- [ ] **Step 3: `[scaling]` case** `item parser is linear`: 200-deep nested brace-less `if (c)` / `else`, and a 20k-line file of `assign`s; ratio guard as the existing `[scaling]` cases (min of N runs vs a structurally identical half-size input).
- [ ] **Step 4: Run** `./build/lazyverilog-tests.exe "[items]"` → FAIL (does not compile / facts unset).
- [ ] **Step 5: Implement** `StructureParser` and the fields; SyntaxPass resets the item fields on every token at the start of `run()` and calls `StructureParser(tokens).run()` after its existing role/kind steps.
- [ ] **Step 6: GREEN**: `[items]`, `[cst-oracle]`, `[annotator]`, `[invariants]`, `[branch-runs]`, `[formatter]~[scaling]`, `[scaling]`; output comparison → 0 differences (no consumer reads items yet).
- [ ] **Step 7: Commit** `feat(formatter): item parser writes item facts (no reader yet)`

---

### Task 2: The merged stream takes the owning run's facts

**Files:** `src/features/formatter_branches.hpp` (`format_tokens` copy-back, inventory F), `tests/test_formatter_branches.cpp`, `tests/test_formatter_cst_oracle.cpp`

**Interfaces:**
- Consumes: Task 1 item fields.
- Produces: on the merged stream, after the merged SyntaxPass, every token's non-index facts are copied from its owning run (same owner rule as `mutable_`, directives with their next token): `role`, `bracket`, `starts_item`, `item_kind`, `item_level`, `in_clocking_block`, `in_property_expr`, `in_production`, `in_covergroup`, `in_modport`, `topology.may_end_macro_statement`, `topology.macro_line_continues`. Index facts (`matching_token`, `enclosing_open`, depths, `stmt_end`, `header_keyword`, `instance_chain_head`, `gate_chain_head`, `named_item_list`) stay recomputed; `item_first` is recomputed from the copied `starts_item` (last start at or before the token); `item_parent` is npos on the merged stream (no merged consumer reads it — assert in the test).

- [ ] **Step 1: Failing test** `branch runs: merged facts are the owning run's facts` (`[branch-runs]`): for 4 inputs (an `` `ifdef `` splitting an `if`/`else`; one splitting an event list; a case item in one branch only; a port list with a directive), for every token, the merged stream's copied facts equal the owning run's facts (run the runs in the test via the same helpers `format_tokens` uses, or expose a `branch_run_facts()` test hook in formatter_branches.hpp).
- [ ] **Step 2: Extend `[cst-oracle]`** so it compares the copied facts (it already reads the merged stream; make sure it reads after the copy).
- [ ] **Step 3: RED → implement → GREEN** (all suites as Task 1 Step 6).
- [ ] **Step 4: Output comparison.** Allowed: a difference on a file with conditional directives where the merged stream's recomputed fact disagreed with the owning run's — list each with input, both outputs and the fact that changed. Anything else is a regression.
- [ ] **Step 5: Commit** `refactor(formatter): the merged stream takes each token's facts from the run that owns it`

---

### Task 3: Colons and the do-while `while` from items

**Files:** `src/features/formatter_items.hpp`, `src/features/formatter_passes.hpp` (SyntaxPass case walk P:4593-4602, label loop P:4159-4171, DoWhileWhile P:4147-4154 — inventory D, C, I-4), `tests/test_formatter_items.cpp`, `tests/test_formatter_regressions.cpp`

**Interfaces:**
- Produces: the parser writes `CaseItemColon` (the colon ending a CaseItem header), `LabelColon` (a Label prefix's colon) and `DoWhileWhile` (the `while` that closes a `do`, including when the `do` body is a macro item). The old writers are deleted. Every existing reader keeps its meaning.

- [ ] **Step 1: Failing tests:** `items: colon roles` (case item `A:`, label `l1:`, `case (s) inside [1:2]: …`, ternary inside a case label `c ? 1 : 2: x = 0;`, block name `begin : b`) asserting each colon's role; regression `a do-while whose body is a macro closes with its while` (`[formatter][regression]`): `` do `STEP(i) while (i < 4); `` and `` do `MY_STMT(x) while (c); `` with and without `statement_like = ["MY_STMT"]`, expected `do` / `` `STEP(i) `` / `while (i < 4);` at the indents `do x++; while (c);` gets today.
- [ ] **Step 2: RED → move the three writers into the parser, delete the old ones → GREEN** (all suites).
- [ ] **Step 3: Output comparison:** only the do-while-macro shape may differ; list each.
- [ ] **Step 4: Commit** `fix(formatter): a do-while whose body is a macro closes with its while; colon roles come from items`

---

### Task 4: Operator and bracket roles that need an item start

**Files:** `src/features/formatter_token.hpp`, `src/features/formatter_items.hpp`, `src/features/formatter_passes.hpp` (inventory D rows `<=`, instance-port, gate, `#(`, unary, trailing dimension, instance parameters / named connection), `tests/test_formatter_items.cpp`, `tests/test_formatter_invariants.cpp` (remove the replaced names from `item_allowlist`, lower its `CHECK`)

**Interfaces:**
- Produces: `TokenRole` += `NonblockingAssign` (a `<=` that is the item's assignment), `RelationalLessEqual`, `UnaryOperator` (an operator in prefix position), `TrailingDimensionOpen` (a declaration's unpacked-dimension `[`); `BracketKind` += `InstancePorts`, `GateTerminals`, `InstanceParams` (the `#(` of an instance); `DelayHash` now also on a `#` before `(` that is a delay (an item that is a statement, not a declaration/instance header) — the `(` then gets `BracketKind::Grouping`, not `ParamList`. **(author's call: a delay's `(` is a grouping; check every `ParamList` reader — `closes_control_header`, mintypmax, WrapPass P:5451 — keeps today's output)**
- Deletes: `is_relational_less_equal`, `in_prefix_position`, `ends_operand` (if no reader is left), `is_var_declaration_trailing_dimension_open`, `is_instance_port_open`, `is_gate_terminal_open`, `is_instance_parameter_open`, `is_instance_connection_open` (or reduce to one-line fact reads if a name must stay for readability — not in the allowlist).

- [ ] **Step 1: Failing tests** `items: operator roles` and `items: instance and gate brackets`: `a <= b;` in always (NonblockingAssign), `if (a <= b)` (Relational), `x = a <= b;` (Relational), `-a`, `a - -b`, `~^x` (Unary on the prefix ones), `logic [7:0] m [4];` (the second `[` TrailingDimensionOpen), `sub #(.W(8)) u (.a(a));` (InstanceParams, InstancePorts), `and g1 (y, a, b);` (GateTerminals), `#(d) x = 1;` (DelayHash, Grouping), `sub #(2) u2 (a);`, a `bind` instance.
- [ ] **Step 2: RED → write the roles/kinds in the parser's step, switch readers (spacing_gap, LineGeometry::tail_width, WrapPass, AlignPass), delete the predicates → GREEN** (all suites, guard included).
- [ ] **Step 3: Output comparison → 0 differences** (WrapPass measures with `spacing_gap`, so wrapping is covered too).
- [ ] **Step 4: Commit** `refactor(formatter): operator, instance and gate roles come from items`

---

### Task 5: Macro statement end decided once

**Files:** `src/features/formatter_items.hpp`, `src/features/formatter_passes.hpp` (inventory C: `macro_statement_end`, `may_end_macro_statement`, `macro_line_continues`, `MacroMetadata::ends_statement`, `keeps_line_break`, MacroPass re-query loop, `juxtaposed_macro`, `is_macro_item_boundary`, `continues_after_macro_line`; the 14 `ends_statement` readers; `statement_end_walk`'s macro policy), `src/features/formatter_token.hpp`, `tests/test_formatter_items.cpp`, `tests/test_formatter_macros*.cpp` (where macro tests live)

**Interfaces:**
- Produces: the parser ends a macro item, in this order: the macro's configured role (`macro_role`); else `ends_source_line` and the next token can start an item; else today's same-line shape checks (moved from `macro_statement_end()`). The result is only an item boundary (`starts_item` on the next token). MacroPass keeps its config-driven flags (`suppress_alignment` and the like) and reads boundaries from items.
- Deletes: every name listed under Files except the 14 readers, which switch to `starts_item`/`item_first`.

- [ ] **Step 1: Failing tests** `items: unknown macro boundaries` (Review Focus 2): an unconfigured `` `M(x) `` on its own line (a) inside an `assign` RHS continuing, (b) between module items, (c) inside a port list, (d) as a case item body, (e) followed by `else`; assert starts_item where today's output puts an item boundary (copy today's output as the reference, confirmed with the base binary).
- [ ] **Step 2: RED → move the decision, switch the 14 readers, delete → GREEN** (all suites).
- [ ] **Step 3: Output comparison → 0 differences.**
- [ ] **Step 4: Commit** `refactor(formatter): a macro's statement end is decided once, by the item parser`

---

### Task 6: Brace-less bodies from items

**Files:** `src/features/formatter_passes.hpp` (inventory B: `statement_end_walk`, `simple_statement_end_from`, `statement_end_before_macro_pass`, `begin_end_statement_end_from`, `controlled_body_extents`, `extend_over_conditional_branches`, `procedural_body_start`, `single_statement_control_body_start`, `apply_single_statement_control_wrap`, `apply_procedural_block_wrap`), `tests/test_formatter_regressions.cpp`

**Interfaces:**
- Consumes: `item_level`, `item_parent`, `starts_item`, `item_kind`.
- Produces: IndentPass takes brace-less body extents and levels from items; WrapPass's single-statement/procedural wraps find the body as the item whose `item_parent` is the header. IndentPass's scope stack and header-part overrides stay (spec: later).
- Deletes: the functions listed under Files that only computed extents.

- [ ] **Step 1: Tests (characterization, must pass before and after):** one TEST_CASE per deleted decider, `body extents: <name> case still formats the same`, using an input that exercises it (nested `if`/`else if`/`else` without `begin`; `for` / `foreach` / `repeat` / `forever` / `while` bodies; a case item body; a `randsequence` production; a block-macro body; an `` `ifdef `` inside a brace-less body; an attribute-led body; a format-off region inside a body); expected = today's output from the base binary.
- [ ] **Step 2: Switch readers, delete the walks → GREEN** (all suites).
- [ ] **Step 3: Output comparison → 0 differences.**
- [ ] **Step 4: Commit** `refactor(formatter): brace-less body extents come from items`

---

### Task 7: Item starts replace the statement-start scans

**Files:** `src/features/formatter_passes.hpp` (inventory A: `at_statement_start`, `prefixed_item_start`, `after_timing_control`, `follows_module_item_boundary` + `is_basic_sv_item_boundary`, `starts_new_statement_keyword`, `wrap_starts_line` and its inline copy; hidden walks: `stmt_end` P:3986, case-item seeking P:4475, the macro list rule P:2128, AlignPass port-row split P:7190), `tests/test_formatter_invariants.cpp` (allowlist)

**Interfaces:**
- Consumes: `starts_item`, `item_first`, `item_kind`.
- Deletes: the listed predicates; `TopologyFacts::stmt_end` if `item_first`/the item's last token replaces it (else keep and say why). The SyntaxPass callers that ran before the parser move to step 3 (after the parser) or read the parser's output.

- [ ] **Step 1: Tests:** `item starts: <predicate> case still formats the same` per deleted predicate (characterization, base-binary output).
- [ ] **Step 2: Switch, delete, shrink `item_allowlist` → GREEN** (all suites).
- [ ] **Step 3: Output comparison → 0 differences.**
- [ ] **Step 4: Commit** `refactor(formatter): consumers read item starts instead of scanning for them`

---

### Task 8: A break inside an item is a continuation

**Files:** `src/features/formatter_passes.hpp` (inventory A11 `continues_from_prev()` — 18 conditions, 13 vetoes, passthrough check; A12 `line_continues()`; A13 `continuation_context()`), `tests/test_formatter_regressions.cpp`, `CLAUDE.md` ("Formatter": the `continuation_context()` `endif` rule mention)

**Interfaces:**
- Produces: `line_continues(tokens, i)` = the token after the break is not `starts_item` (and not a `DirectiveLine`/`CommentLine` item start), plus the item-internal layout rules that are not boundaries and stay as rules: list boundary, brace body, `case inside`, `@*`, an empty close holding a directive, the `endif` restore. Each kept rule is named in a comment with the case it covers.
- Deletes: `continues_from_prev()`'s boundary conditions and vetoes that items now answer.

- [ ] **Step 1: Failing regressions** (spec ③ rows 1-3, `[formatter][regression]`): `a declaration keyword followed by a comment continues on the next line` (`localparam // p` / `P = 1;` → `P = 1;` at continuation indent, as `wire // n` / `e;`), `a timing control followed by a comment continues` (`#5 // wait` / `y = 1;`), `a statement label followed by a comment continues` (`l1: // first` / `x = 1;`); expected outputs written from the rule (statement indent + one indent level), confirmed idempotent.
- [ ] **Step 2: Characterization tests:** one per A11 condition and veto (`continuation: <condition> still formats the same`, base-binary output), plus Review Focus 4 (a format-off region starting mid-statement).
- [ ] **Step 3: RED (the three regressions) → rewrite `line_continues` → GREEN** (all suites).
- [ ] **Step 4: Output comparison:** only the three ③ rows' shapes may differ; list each.
- [ ] **Step 5: Commit** `fix(formatter): a line break inside an item is a continuation`

---

### Task 9: AlignPass lines by item; the allowlist is empty

**Files:** `src/features/formatter_passes.hpp` (inventory H: `push_line` P:6472-6621 — continuation-line exclusion P:6497, declaration detection, the `ends_statement` row split), `tests/test_formatter_invariants.cpp`

**Interfaces:**
- Produces: `push_line` decides a line's statement membership from items (`starts_item`, `item_kind`, `item_first`) where it re-parsed lines; its per-aligner exclusion lists stay (spec: alignment engine later). The guard's `item_allowlist` is deleted with its `CHECK` replaced by "no allowlist"; any name left on it at this point is either migrated here or the task stops with NEEDS_CONTEXT.

- [ ] **Step 1: Tests:** `align by item: <case>` characterization for each `push_line` decision touched (base-binary output); the guard with an empty allowlist (RED until the last calls go).
- [ ] **Step 2: Switch, delete → GREEN** (all suites).
- [ ] **Step 3: Output comparison → 0 differences.**
- [ ] **Step 4: Commit** `refactor(formatter): AlignPass reads items; the guard allows no item predicate`

---

### Task 10: ③ checklist clean-ups

**Files:** `src/features/formatter_token.hpp`, `src/features/formatter_passes.hpp`, `tests/test_formatter_annotator.cpp`

**Interfaces / decisions (inventory G):**
- `KeywordTrait` → `enum class KeywordTrait : uint64_t` with `operator|`/`has_trait` kept; all uses compile unchanged in meaning.
- A demoted brace's `;` loses `BlockItemSemicolon` (G8).
- SyntaxPass's `in_property` uses `in_arguments_of` (G9).
- `header_keyword` has one writer (G5): `mark_header_keywords()` also writes `import`/`#`, `mark_header_owners()` stops writing it.
- Statement-block brace readers (G4): the raw mid-SyntaxPass `BraceBlock || StructBody` read moves after `mark_list_bodies()` or reads `opens_brace_body()`; `opens_statement_block()`/`opens_brace_body()` stay (two distinct questions, documented).
- Roles vs kinds on one `(` (G3): kept as roles — **(author's call: a role says what the token does in its item; the bracket kind says what the list is; both stay, documented next to the enum)**.
- Not in this plan (stay on the checklist, spec updated in Task 11): the lexer scope walk (G6, a lexer fact stage of its own) and indirect neighbour reads that are layout (G1; the count the guard prints after Task 9 goes in the spec).

- [ ] **Step 1: Tests:** annotator assertions for G5 (one writer: `header_keyword` on `import`/`#` unchanged), G8 (the `;` of `assign c = {a, b;` has no role).
- [ ] **Step 2: Implement → GREEN** (all suites). **Step 3:** output comparison → 0 differences. **Step 4: Commit** `refactor(formatter): part 3 checklist clean-ups`

---

### Task 11: Docs, drift, ctest

**Files:** `CLAUDE.md` ("Formatter"), `docs/superpowers/specs/2026-12-22-formatter-structure-design.md` (an "As built (part ③)" block: ItemKind, item fields, roles/kinds added, what was deleted, the kept continuation rules, the merged-stream copy list, checklist status), `docs/dev/formatter-contracts.md` (facts table)

- [ ] **Step 1:** `CLAUDE.md` "Formatter": one bullet — SyntaxPass's item parser (`StructureParser`, `formatter_items.hpp`) decides item boundaries, brace-less bodies and macro statement ends; "a break inside an item is a continuation"; consumers read `starts_item`/`item_*`; the merged stream copies non-index facts from the owning run. Update the existing bullets that name deleted functions (`continuation_context()`'s `endif` rule, `macro_statement_end()` in the `input_trivia` exception) to the new names.
- [ ] **Step 2: Drift** vs `fmt-items-base.exe` on every `.sv`/`.svh`/`.v` under the ext corpora (empty dir, empty `lazyverilog.toml`): list differing files and refusals; each difference must be one of the Global Constraints' allowed shapes, else a regression to fix here with a test.
- [ ] **Step 3:** `cmake --build build -j3` then `ctest --test-dir build -j3` → 100%.
- [ ] **Step 4: Commit** `docs(formatter): the item parser decides items; consumers read them`
