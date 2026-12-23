# Formatter item parser (part ③): inventory at b2859e0

Read-only survey for the ③ plan. All `file:line` are at `b2859e0` (branch `refactor/item-parser`).
`P` = `src/features/formatter_passes.hpp`, `T` = `formatter_token.hpp`, `B` = `formatter_branches.hpp`,
`L` = `formatter_lexer.hpp`, `R` = `formatter_renderer.hpp`. Guard numbers were checked by re-running the
guard's algorithm on the file (75 guarded free functions, 25 allowlist calls, 106/46 indirect reads: same
as the test prints).

## A. Item-boundary / continuation deciders

| # | Decider | Where | Decides | Called by |
|---|---|---|---|---|
| A1 | `SyntaxPass::at_statement_start()` | P:4261 | can a statement/item start at idx, from the previous code token (`;` `begin` `else` `do` `forever` `generate`, OuterClose, Process, ForkBlock `fork`, ScopeClose/close-block, CaseItemColon, **may_end_macro_statement**, BlockNameColon name, `#lit`/`#id`, `)` of a `StatementHeaderOwner` (also any `#(...)`, `@(...)`, `wait(...)`) except IntraAssignRepeat) | SyntaxPass: LabelColon loop P:4169, `prefixed_item_start` P:4202, `after_timing_control` P:4234, `mark_case_items_and_macro_statements` P:4509 |
| A2 | `SyntaxPass::prefixed_item_start()` | P:4183 | walks back over attribute runs and a `name:` label (not case/block colon) to the item's first token | `after_timing_control` P:4234, macro walk P:4508 |
| A3 | `SyntaxPass::after_timing_control()` | P:4212 | `@ev`, `@a.b`, `##1`, `` #`D `` operand then idx: a statement after a bare-operand timing control that itself starts a statement | macro walk P:4521 |
| A4 | `follows_module_item_boundary()` | P:2997 | can an instantiation start after `prev` (composite of A5-A8) | `is_gate_terminal_open` P:3188, `is_instance_port_open` P:3246, P:3255 (bind walk) |
| A5 | lambda `is_basic_sv_item_boundary` | P:2998 | `prev==npos`, `;`, or `ItemBoundary` keyword (begin, generate, end, end*/join* list T:691..) | A4 P:3022, P:3063, P:3086 |
| A6 | lambda `follows_named_generate_boundary` | P:3009 | `begin : n` / `end : n` name, or `lbl :` after A5 | A4 P:3064, P:3113 |
| A7 | lambda `is_macro_item_boundary` | P:3029 | prev is a macro end with `mutable_.macro.ends_statement`, or a completed invocation whose macro follows A5/A6 | A4 P:3116 |
| A8 | lambda `follows_generate_control` | P:3071 | prev is `else`, CaseItemColon, or `)` of a `GenerateControl` header | A4 P:3088 |
| A9 | `starts_new_statement_keyword(TK)` | P:793 | keyword list (close-block, outer, procedural, assertion + 40 named keywords) that can never continue an expression | `macro_statement_end` P:998 only |
| A10 | `starts_declaration_keyword(TK)` | P:827 | data/net declaration keywords (end a macro statement only after an invocation with args) | `macro_statement_end` P:1000 |
| A11 | `continues_from_prev()` | P:2296 | is the line starting at i a continuation of the code before it (list below) | `line_continues` P:2484, P:2495 |
| A12 | `line_continues()` | P:2482 | A11, or an own-line comment whose next code token A11 continues | `LineGeometry::compute_indent` P:1949, `WrapPass::mark_expression_continuations` P:5813 |
| A13 | `continuation_context()` | P:2171 | one walk: per token prev code token (with `` `endif `` restore P:2204-2221), enclosing delimiter, open `?`, after conditional `:`; lazily `statement_comma` | WrapPass::run P:5710 (ctx passed to LineGeometry P:5711 and P:5747) |
| A14 | `wrap_starts_line()` | P:1583 | does token i start a line by WrapPass breaks so far (+ kept blank line) | `LineGeometry::starts_line` P:1915; duplicated inline in A11 P:2303-2305 |
| A15 | `SyntaxFacts::stmt_end` writer | P:3986-3998 | per token the next top-level `;` or `,` (parens tracked, not brackets/braces) | read only at P:6077 (Process body fallback in `controlled_body_extents`) |
| A16 | `mark_case_items_and_macro_statements` case-item seeking | P:4475-4605 | case item starts: header `)`, `;`, `end`/`join` at body depth, nested `endcase`, a macro statement end (`item_can_start`) | SyntaxPass::run P:4141 |
| A17 | `is_var_declaration_trailing_dimension_open` `element_start` walk | P:2747-2799 | walks back to the start of a list element/statement: stops at `;`/`,`, colon, control-header `)` (not `T #(..)`), `ends_statement`, close-block/outer/begin/fork/generate, `else`, BlockNameColon | spacing_gap P:8079 |
| A18 | `is_relational_less_equal` walk back | P:2664-2674 | stops at statement start: `;`, `ends_statement`, `closes_control_header`, close-block, `begin`, CaseItemColon | AlignPass P:6567, spacing_gap P:8200 |
| A19 | `is_instance_port_open` bind walk | P:3250-3261 | walks back over a bind target to `bind`, then A4 | (inside A-predicate, see D) |
| A20 | `SyntaxPass::owns_line_break_after_macro()` | P:4242 | next is `,` `;` `)` `]` `}` or macro is `@`/`#`/`##` operand: the break after the macro is the formatter's | macro walk P:4530 |
| A21 | `continues_after_macro_line()` | P:889 | macro ends its source line: does the next line continue (in property, `carries_on_item`, `macro_in_expression`, operator via `continues_operand`) or start an item (`}` ScopeClose, `.` `[` `::` `'` `@` `(` `++` `--`, `#` not before `(`) | SyntaxPass P:4531, MacroPass P:4755 |
| A22 | `macro_in_expression()` / `macro_row_in_expression()` | P:2280 / P:2273 | is a (row of) macro invocation(s) after an operator/`=`/`?`/`(`/`[`/`'{`/expression `{` | A21 P:894; A11 P:2443; WrapPass P:5623 |
| A23 | `continues_operand(TK)` / `carries_on_item(Tok)` | P:779 / P:872 | tokens that can only carry on the operand before them / `dist` `with` `matches` `iff` `'{` constraint `->` | `macro_statement_end` P:981, A21 P:894/P:908 |
| A24 | `top_level_list_items()` + `list_line_placement` macro rule | P:2128-2130 | in a broken list, an unknown macro that ends its line (ends_statement) ends an item: next line at item column | LineGeometry/WrapPass::assign_list_indents |
| A25 | AlignPass `push_line` / line loop | P:6472-6636 | a "line" = WrapPass break to break (see H) | AlignPass::run |
| A26 | WrapPass `apply_single_statement_control_wrap` / `apply_procedural_block_wrap` | P:5836 / P:5817 | body start of control/`do`/`forever`/`else`/process: break before it (see B) | WrapPass::run |

"Eight deciders" of the spec = A1, A2, A3, A4, A9, C1 (`macro_statement_end`), A11, B1/B4. A10, A13-A26 are the
others found; A15/A16/A17/A18 are hidden statement-start walks with their own stop lists.

### A11 `continues_from_prev()` conditions (P:2296-2480)

Vetoes (return false):
1. V0 `t` is passthrough (P:2299).
2. V1 `t` does not start a line (`must_break_before`/prev `must_break_after`/kept blank line) (P:2303-2307).
3. V2 no previous code token (`ctx.prev[i]==npos`) (P:2307).
4. V3 `t` is a directive (P:2307).
5. V4 `t.macro.suppress_wrapping` (P:2307).
6. V5 `t` in an attribute instance (P:2308).
7. V6 `t` opens a WrapPass list (`list_kind != None`) (P:2308).
8. V7 `t` is a close-block keyword other than `}` (P:2312).
9. V8 `list_boundary`: inside a broken list and prev is its `(` or a `,` (P:2319, 2478).
10. V9 `block_open`: prev is a `{` that `opens_brace_body` (P:2320, 2478).
11. V10 `case_header_end`: prev is `inside`/`matches` with `must_break_after` (P:2324, 2478).
12. V11 `event_star`: prev is `*` after `@` (P:2328, 2478).
13. V12 `empty_close`: `t` closes a bracket holding only non-code incl. a directive (P:2469-2477).
14. V13 prev is in an attribute instance (P:2479).

Continue conditions (any, P:2444-2462):
1. C1 prev is a binary operator.
2. C2 prev is an assignment operator.
3. C3 prev is `?`.
4. C4 prev is `(` `[` `{` `'{` (`open_delim`).
5. C5 `juxtaposed_macro`: `t` is a macro, prev not `ends_statement`/`may_end_macro_statement`/`must_break_after`, `macro_row_in_expression` (P:2440).
6. C6 prev `macro.keeps_line_break`.
7. C7 prev `macro.ends_statement` and not in a broken list and not at statement level.
8. C8 prev is prefix-only `~` `!` `~&` `~|`.
9. C9 `statement_comma`: prev `,` outside every delimiter, not after a broken list's `)`, forward scan finds no top-level `:` before `;`/`?`/assignment (P:2352-2380).
10. C10 `for_header_semicolon`: prev `;` inside the `(` of `for` (P:2384-2388).
11. C11 `declaration_head`: statement level, comment between, head (decl keyword / net type / `var` / `]` / identifier not after `:` and not `ends_statement`), tail (`=`, `[`, type keyword, identifier not a call/instance), not inside a function/task header (12-token back scan) (P:2399-2435).
12. C12 `ctx.after_conditional_colon[i]`.
13. C13 `event_or`: prev `or` inside parens or property.
14. C14 `leads_conditional_colon`: `t` is `:` with an open `?`.
15. C15 `leads_conditional_question`: `t` role TernaryQuestion.
16. C16 prev `,` inside some delimiter.
17. C17 `t` is a binary operator not in prefix position (`in_prefix_position`).
18. C18 `t` is `or` inside parens or property.

## B. Brace-less body extents

| # | Function | Where | How it computes the extent | Consumers |
|---|---|---|---|---|
| B1 | `statement_end_walk<Macros>()` | P:588-727 | `begin`→B3; block macro → matching block-end macro (+ its args `)`); `randsequence`→`endsequence`; `do`→inner end, then `while (..) ;`; `unique/unique0/priority`→qualified stmt; `case*` (not PropertyOperator)→`endcase`; `if`→then end, `else` end; single-stmt control→body via B6 (`forever` skips timing); else first depth-0 `;` or `macros.ends_statement(i)` | B2, `simple_statement_end_from` |
| B2 | `statement_end_before_macro_pass()` (+ `StatementMacrosBeforeMacroPass` P:731) | P:737 | B1 with no macro opening/closing/ending anything | SyntaxPass DoWhileWhile loop P:4150 only |
| B2b | `simple_statement_end_from()` (+ `StatementMacrosAfterMacroPass` P:743) | P:750 | B1 with `lex.macro_role` block macros and `mutable_.macro.ends_statement` | `controlled_body_extents` P:6041, 6075, 6083, 6085, 6088, 6097, 6104 |
| B3 | `begin_end_statement_end_from()` | P:545 | `begin`/`end` depth count from `begin` | B1 P:593 |
| B4 | `controlled_body_extents()` | P:6025-6108 | map body-start → [end]: Process body (B5, fallback `stmt_end`), `else` body (not `else if`), `forever`, `do` body, CaseItemColon body (not `;`, not in property), single-stmt control body (not DoWhileWhile) via B6; `add` skips attributes, block bodies (`begin`/ForkBlock/`{`), closers, format-off-opened blocks; extends via B7; starts at preceding own-line comments | IndentPass::run_blocks P:6189 |
| B5 | `procedural_body_start()` | P:488 | first token after a Process keyword and an optional `@`/`#` control | WrapPass::apply_procedural_block_wrap P:5821; B4 P:6072 |
| B6 | `single_statement_control_body_start()` | P:515 | after `forever`, or after the header `)` of if/for/foreach/while/repeat | B1 P:705; B4 P:6102 |
| B7 | `extend_over_conditional_branches()` | P:5974 | body opened by an `` `ifdef `` between control and body: extends end to last code before matching `` `endif `` when `` `else ``/`` `elsif `` follows | B4 P:6057 |
| B8 | IndentPass `run_blocks` body stack | P:6189-6319 | `++level` per extent at body start (P:6263-6268), pop when `open_bodies.back() <= i` (P:6316-6319); unit restore trims (P:6223, 6258) | IndentPass |
| B9 | IndentPass header-part overrides | P:6273-6283, 6288-6296 | header `import` = header keyword indent + 1 level; header `#` = header indent; PortList `(` = header indent (`find_header_keyword_before`); design-unit close = opener indent; outermost unit open = 0; conditional directive = 0 | IndentPass (spec: stay) |
| B10 | WrapPass `apply_single_statement_control_wrap` | P:5836-5914 | `do`/`forever`: break before non-block body; `else`: break before non-block/non-`if` body; control header `)` (not DoWhileWhile, P:5899-5909) → break before next token unless block/closer | WrapPass::run |
| B11 | WrapPass `apply_procedural_block_wrap` | P:5817 | break before a Process body that is not `begin`/`fork` | WrapPass::run |
| B12 | SyntaxPass DoWhileWhile loop | P:4147-4154 | B2 from `do`'s body; `while` right after → DoWhileWhile | readers P:4883 (WrapPass `;`), P:4963 (`end` before while), P:5905 (B10), P:6100 (B4) |

## C. Macro statement-end machinery

| Item | Where | What | Readers |
|---|---|---|---|
| `LexemeFacts::ends_source_line` | T:275, set L:357-369 (backwards over trailing comments) | no code after token on its source line | SyntaxPass P:4523; MacroPass P:4754 |
| `LexemeFacts::macro_role` | T:280, set L:177 (`mc.role(text)`) | `[format.macros]` role | B1 via P:745-746; MacroPass P:4739; WrapPass P:4832; B4 P:6049; B10 P:5859; IndentPass P:6245, 6308 |
| C1 `macro_statement_end()` | P:962-1016 | same-line shape: skip following attribute (not in case body); `continues_operand` → no; in case item → yes; next macro (bare `` `T `M(d); `` → no); A9 or `$sys` → yes; A10 → only with args; identifier: with args yes unless `x;`/`x,`, bare only if assigned/`++`/`--` | SyntaxPass P:4537; MacroPass P:4758 |
| `TopologyFacts::may_end_macro_statement` | T:494, set P:4540 | SyntaxPass's macro end | A1 P:4275 (same walk, feeds next macro); A11 C5 P:2442; MacroPass P:4738, 4750 |
| `TopologyFacts::macro_line_continues` | T:500, set P:4532 | user break after macro stands (next line continues) | MacroPass P:4746 only |
| SyntaxPass macro walk | P:4500-4544 | per macro, in order: start=A2, statement_start=A1, item_start = A1 ∨ after BraceBlock/StructBody `{` ∨ after `,` ∨ A3; if `ends_source_line`: A20 → nothing; ¬item_start ∨ A21 → `macro_line_continues`; else end; elif statement_start → C1; end → `may_end`, case item can start | SyntaxPass::run P:4141 |
| MacroPass `mark_statement_ends` (re-query loop) | P:4732-4776 | ends=may_end; keeps=macro_line_continues; if ¬ends and prev token `ends_statement` but not `may_end` (config made it end) → re-ask A21 / C1 (P:4747-4760); role overrides: TerminatorLike→true; Expr/ControlFlow/BlockBegin→false; `forces_line_break` (Statement/Declaration/BlockBegin/BlockEnd, T:161) → true unless `;` follows | MacroPass::run P:4723 |
| `MacroMetadata::ends_statement` | T:588, set P:4773 | final macro end | ends_operand P:226; B2b P:747; list_indent_rule P:1697; tail_width P:1879; list_line_placement P:2129; A11 P:2411, 2441, 2451; A18 P:2666; A17 P:2774; A7 P:3032; MacroPass P:4749; WrapPass P:4842; AlignPass port rows P:7190 |
| `MacroMetadata::keeps_line_break` | T:588, set P:4774 | keep user break before an operator, role None | A11 C6 P:2448; WrapPass P:4846 |
| `juxtaposed_macro` | P:2440-2443 | A11 C5 | — |
| `is_macro_item_boundary` | P:3029 | A7 | — |
| WrapPass macro breaks | P:4832-4847 | role forces break after invocation end unless `;`; `ends_statement` → break after (unless `;`); `keeps_line_break` → break after | — |

Decision order today: lexer (role, ends_source_line) → SyntaxPass forward walk (A1/A2/A3 then A20/A21 or C1; config not read) → SyntaxPass DoWhileWhile (B2, ignores `may_end` and role) → MacroPass (may_end + re-query + role override) → WrapPass breaks → later readers above.

Bug `do \`MY_STMT(x) while (c);` with `statement_like=["MY_STMT"]` (also unconfigured, and `` do `STEP(i) while (i < 4); ``): B12 (P:4147-4154) walks the body with B2, which lets no macro end a statement, so the body runs to the `;` after `while (c)`; the token after that is not `while`, so `while` gets no DoWhileWhile. Then B10 (P:5892-5911) treats `while (c)` as a loop header and breaks before its body `;` (P:5861), and B4 (P:6098-6104) indents that `;` as the body. (The macro end itself is right: C1 sees `while` in A9 → `may_end`; for MY_STMT `forces_line_break` → `ends_statement`.) A fix only needs B12 to read the macro end (`may_end_macro_statement` or `macro_role`, both written before it).

## D. Item-dependent roles deferred to ③

| Role | Current logic (one line) | Writer / site | Readers |
|---|---|---|---|
| CaseItemColon | first `:` at case-body depth after an item-start point, `?` pairs skipped, BlockNameColon skipped | P:4593-4602 (A16) | P:1341 (is_var_decl_line), P:2668 (A18), P:3074 (A8), P:4162, 4198, 4275 (SyntaxPass), P:6089 (B4), P:6542 (AlignPass), P:8306, 8381 (spacing_gap) |
| LabelColon (statement label) | `:` not case/block, paren/bracket depth 0, after Identifier where A1 holds; runs after the case walk | P:4159-4171 | P:8307, 8385 (spacing_gap); A2 P:4198 re-derives it inline |
| `<=` nonblocking vs relational | `is_relational_less_equal()` P:2658: inside any delimiter → relational; else walk back (A18) to statement start; an earlier depth-0 assignment op → relational | — (no role yet) | AlignPass P:6567; spacing_gap P:8200; SyntaxPass P:4130 reads raw `<=` for IntraAssignRepeat |
| instance-port `(` | `is_instance_port_open()` P:3237: `instance_module_before` (P:3202) then chain head (`instance_chain_head`, P:3269) or A4 on token before module, or bind walk A19 | — | LineGeometry::tail_width P:1884; WrapPass P:5532; spacing_gap P:8093, 8098; inside `is_instance_parameter_open` P:3306, `is_instance_connection_open` P:3343 |
| gate terminals | `is_gate_terminal_open()` P:3154: name before `(`, chain head, skip delay `#..`, strength `(..)`, gate keyword not in property, A4 before it | — | WrapPass P:5538; spacing_gap P:8023, 8124, 8132 |
| `#(` delay vs parameter | `finish_roles` P:3437-3441: `#` before `(` → ParameterHash, else DelayHash; the `(` gets ParamList P:3859 | SyntaxPass | DelayHash: spacing_gap P:8297; ParamList: `closes_control_header` P:2651 (so every `#(...)` closes a "control header"), A1 via Hash `StatementHeaderOwner` T:781, mintypmax P:4375, WrapPass P:5451 (lays out delay `#(` as a parameter list), `is_instance_parameter_open` P:3292, `is_instance_connection_open` P:3342 |
| unary vs binary | `in_prefix_position()` P:237 = prev is not `ends_operand()` P:222 (literals/ids/closers; `ends_statement` macro → not an operand) | — | ends_operand P:229 (`++`/`--`); A11 C17 P:2457; spacing_gap P:7992, 8215 |
| trailing dimension `[` | `is_var_declaration_trailing_dimension_open()` P:2701: after identifier, not covergroup/Repetition, followed by `;` `,` assignment or port-list `)`, element start (A17) is a declaration | — | spacing_gap P:8079 |
| instance parameters / named connection | `is_instance_parameter_open()` P:3291 (ParamList followed by name + port `(`); `is_instance_connection_open()` P:3340 (`named_item_list` is ParamList or instance ports) | — | WrapPass P:5473; spacing_gap P:8014 |

## E. Guard `item_allowlist` (tests/test_formatter_invariants.cpp:1477-1486, closed by CHECK at :1489)

25 counted calls (in consumer code, outside allowlisted bodies). Calls inside allowlisted bodies are not counted.

| Name | Counted call sites | Replacing item fact |
|---|---|---|
| at_statement_start | 0 (SyntaxPass member) | `starts_item` (parser) |
| follows_module_item_boundary | 0 (only in allowlisted P:3188, 3246, 3255) | item kind `Instance` |
| is_instance_port_open | 4: P:1884 LineGeometry::tail_width, P:5532 WrapPass::run, P:8093, P:8098 spacing_gap | `BracketKind::InstancePorts` |
| is_gate_terminal_open | 4: P:5538 WrapPass::run, P:8023, 8124, 8132 spacing_gap | `BracketKind::GateTerminals` |
| is_instance_parameter_open | 1: P:5473 WrapPass::run | ParamList whose owner item is `Instance` (or a role on `#`) |
| is_instance_connection_open | 1: P:8014 spacing_gap | `named_item_list` + InstancePorts/ParamList kind |
| is_relational_less_equal | 2: P:6567 AlignPass::run, P:8200 spacing_gap | role `NonblockingAssign`/`LessEqual` |
| in_prefix_position | 3: P:229 ends_operand (reached only via the allowlist), P:7992, 8215 spacing_gap | role `UnaryOperator`/`BinaryOperator` |
| is_var_declaration_trailing_dimension_open | 1: P:8079 spacing_gap | item kind `Declaration` + `BracketKind::Dimension` after declarator (new role/kind) |
| starts_new_statement_keyword | 0 (in C1) | parser keyword dispatch / `keyword_traits` StartsItem |
| macro_statement_end | 0 (SyntaxPass P:4537; MacroPass body exempt) | item boundary (parser) |
| continues_after_macro_line | 0 | item boundary (parser) |
| continues_from_prev | 0 (only via line_continues) | break inside item |
| line_continues | 2: P:1949 LineGeometry::compute_indent, P:5813 WrapPass::mark_expression_continuations | break inside item (`!starts_item` at line start) |
| macro_row_in_expression | 1: P:5623 WrapPass::run | item membership (macro not `starts_item`) |
| macro_in_expression | 0 | same |
| procedural_body_start | 1: P:5821 WrapPass::apply_procedural_block_wrap | first token of the Process item's child item |
| controlled_body_extents | 1: P:6189 IndentPass::run_blocks | item `level`/`parent` (brace-less body) |
| single_statement_control_body_start | 0 (P:705 in B1, P:6102 exempt) | child item of control header |
| simple_statement_end_from | 0 (all 7 inside B4) | item `last` |
| starts_variable_declaration | 0 (P:1259 inside is_var_decl_line) | item kind `Declaration` |
| is_var_decl_line | 0 (P:1551 inside var_decl_item) | item kind `Declaration` |
| var_decl_item | 1: P:6701 AlignPass::run | item kind `Declaration` |
| is_modport_typed_declarator | 0 (P:2825 inside A17 body) | item kind `Declaration` |
| mark_statement_ends | 1: P:4723 MacroPass::run | deleted (parser decides macro ends) |
| starts_qualified_declaration | 1: P:6484 AlignPass::run (push_line) | item kind `Declaration` |
| counts_as_declared_name | 1: P:6607 AlignPass::run | item kind `Declaration`/`Statement` |

By function: spacing_gap 11, WrapPass 6, AlignPass 5, LineGeometry 2, IndentPass 1, MacroPass 1, ends_operand 1 (=27 entries, 25 calls).

## F. Merged stream (B:203-300)

- Branch runs: each run copies tokens, sets `branch_resolved` on its directives (B:237-238), runs `run_layout_passes` (R:317: Syntax, Macro, Indent blocks, Wrap, Comment, Spacing, Indent lines).
- Copy-back: only `mutable_` from the owning run (B:248-265; owner = first run holding the token, directives with their next token B:214-223); index fields remapped: `wrap.list_open`, `wrap.indent_anchor`, `indent.anchor_token` (B:262-264). Nothing of `immutable` is copied.
- Continuation/list lines re-anchored to the line above in the owning run, up to 8 render rounds (B:226-296).
- Then `SyntaxPass` on the merged stream (B:297-298): every `immutable.syntax/topology` fact recomputed with unresolved directives (only `mark_pattern_key_colons` P:4403 handles directives; case walk, label loop, DoWhileWhile, macro walk see all branches at once). It reads copied MacroPass output nowhere (annotator test tests/test_formatter_annotator.cpp:443).
- Then `run_finish_passes` (R:327): AlignPass rounds + `lines_to_give_way` (R:200), BlankLinePass (P:8484). Renderer reads `immutable.comment.source_column` only (R:160-161).
- Per-token facts read on the merged stream:
  - AlignPass (P:6369-7865): `syntax.matching_token` (13), paren/bracket/brace depth, `role == LoopHeaderOpen` (P:6461), `role == CaseItemColon` (P:6542), `in_clocking_block`, `bracket == StructBody`, `comment.role`, `lex.*`; mutable `macro.suppress_alignment`, `macro.ends_statement` (P:7190), all `wrap.*`, `space.spaces_before`, `indent.base_indent`.
  - AlignPass helpers: `is_relational_less_equal` (P:2658: depths, `closes_control_header` → `bracket`, CaseItemColon, `ends_statement`; walks back across all branches), var-decl helpers P:1152-1578 (`enclosing_open`, `bracket == StructBody`, CaseItemColon P:1341, depths, matching_token), `starts_qualified_declaration`, `counts_as_declared_name` (kinds only), `top_level_list_items`.
  - BlankLinePass: `is_blank_line_boundary` P:30 (`input_trivia`, paren/brace depth).
- For "copy non-index facts from the owning run": candidates are `syntax.role`, `syntax.bracket`, `in_clocking_block`, `in_property_expr`, `in_production`, `in_covergroup`, `in_modport`, depths (index-free but stream-relative; recompute is safe), `topology.may_end_macro_statement`/`macro_line_continues`, `comment.*`. Index facts to recompute: `matching_token`, `enclosing_open`, `stmt_end`, `header_keyword`, `instance_chain_head`, `gate_chain_head`, `named_item_list`, `item`. Directive tokens have two owners today (B:216-219); a role copy must use the same owner rule.

## G. ③ checklist sites (spec "As built (part ②)")

1. Indirect neighbour reads, 106 (46 of a walked variable): AlignPass::run 33, WrapPass::run 29, callee_chain_start 11, WrapPass::apply_single_statement_control_wrap 7, spacing_gap 6, list_line_placement 4, previous_decl_name 3, apply_procedural_block_wrap 2, first_comma_outside_brackets 2, list_indent_rule 2, var_decl_semicolon 2, MacroPass::run 1, first_top_level_delim 1, is_empty_brace_pair 1, top_level_list_items 1, var_decl_group_end 1. Walked-variable sites: P:1604, 1607, 1610, 1616-1618 (callee_chain_start), 1689, 1692 (list_indent_rule), 4711 (MacroPass), 4797, 4880, 4891-4892, 4944-4947, 4953, 4960, 5008, 5097, 5230-5231, 5313, 5316, 5527 (WrapPass::run), 5829-5830, 5873-5875, 5884-5887 (B10/B11), 7245, 7547, 7566 (AlignPass), 7950, 8048 (spacing_gap).
2. `has_trait` on a bracket owner: none left (CaseHeaderOpen P:4887, LoopHeaderOpen P:6461).
3. Roles vs kinds on one `(`: written in `finish_roles` P:3456 MacroArguments, P:3460 ArrayNewInit, P:3462 LoopHeaderOpen, P:3466 CaseHeaderOpen; read P:7925 (MacroArguments, spacing), P:8119 (ArrayNewInit, spacing), P:6461 (LoopHeaderOpen, AlignPass), P:4887 (CaseHeaderOpen, WrapPass).
4. Statement-block brace readers: `opens_statement_block` T:627 (P:2096, 4941, 5032, 5140), `opens_brace_body` T:636 (P:2292, 2320, 2402, 5445), raw `BraceBlock || StructBody` P:4515-4518; `BraceBlock` set P:3954, later ConstraintBrace by `mark_list_bodies` (P:4173).
5. `header_keyword` two writers: `mark_header_keywords` P:2534 (write P:2543, called P:3692) and `SyntaxPass::mark_header_owners` P:3555 (writes P:3569 `import`, P:3571 `#`, called P:4175).
6. Lexer scope walk: L:~1000-1115 (`pairs` closer table L:1005, `is_closer` L:1041, `walls_generic_closer` L:1073, generic list L:1105) duplicates `closer_matches` P:6121, `keyword_role`, `GenericCloser`.
7. `KeywordTrait` unscoped `uint32_t`: T:646 (`has_trait` T:791), 30 of 32 bits.
8. Demoted brace's `;` keeps BlockItemSemicolon: written P:3955; no demotion clears it (ConstraintBrace etc. in `mark_list_bodies`).
9. `in_property` loop P:3724 duplicates `in_arguments_of` P:3714 (both in SyntaxPass::run).
10. do-while macro bug: see C (B12 P:4147-4154 → B10 P:5892-5911, B4 P:6098-6104).

## H. AlignPass line rebuild (P:6372-6636)

- `line_starts()` P:6374: line start = `must_break_before` ∨ `force_own_line` ∨ prev `must_break_after` ∨ verbatim end ∨ disabled-region body (used for `yields`).
- Line loop P:6623-6636: new line at `must_break_before`/prev `must_break_after`/prev disabled-region body; passthrough skipped (note: no `force_own_line` here, unlike `line_starts`).
- `inside_control_begin` P:6450-6471: `begin` after a LoopHeaderOpen `)` → lines inside not aligned.
- `push_line` P:6472-6621 decides what a line is: disabled if yielded, qualified declaration (`starts_qualified_declaration`), port direction, `parameter`/`localparam`/`type` in parens, inside control begin, **continuation line** (P:6497), `import`/`export`, paren depth > 0 (not `)`), enum body; prefix `assign ` (P:6522-6536) and case label up to CaseItemColon (P:6539-6552); first depth-0 assignment op not `is_relational_less_equal` (P:6566-6567); ≥2 declared names (`counts_as_declared_name`) unless parameter decl (P:6596-6616).
- Consumers of `lines`: statement aligner P:6638-6687 (group = consecutive enabled lines, same indent), var-decl aligner P:6694 (`var_decl_item(ln.first, ln.end)` per line, groups by `var_decl_group_end` P:1560), non-ANSI port aligner P:6815-6937 (`parse_non_ansi_port_line`), list aligners P:7144, 7519, 7646 (by `top_level_list_items`, with the `ends_statement` row split P:7189-7203).

## I. Expected-output-change cases (③ rows)

Binary: `C:/Users/g1004/orca/workspaces/lazyverilog/aligner-merge/build/lazyverilog-fmt.exe` at **3d81d49** (items not built; b2859e0 = 3d81d49 + #280, whose intended changes do not touch these inputs). Run from `C:/Users/g1004/AppData/Local/Temp/claude/s/214189196818/scratchpad/inv3/` with empty `lazyverilog.toml`.

1. `localparam // p` / `P = 1;`
```
module m;
  localparam // p
  P = 1;
  wire // n
    e;
endmodule
```
Path: A11 C11 `declaration_head` head set (P:2408-2411) holds decl-leading keywords, net types (`wire` → continues), `var`, `]`, identifier — not `localparam`/`parameter`; no other condition → statement indent.

2. `#5 // wait` / `y = 1;`
```
module m;
  initial begin
    #5 // wait
    y = 1;
  end
endmodule
```
Path: prev is IntegerLiteral; no A11 continue condition (C11 head excludes literals) → statement indent.

3. `l1: // first` / `x = 1;` (with a case item for contrast)
```
module m;
  initial begin
    l1: // first
    x = 1;
    case (s)
      A: // c
        x = 2;
    endcase
  end
endmodule
```
Path: prev is LabelColon; no A11 condition and B4 adds bodies only for CaseItemColon (P:6089-6097), so `x` stays at statement indent; the case item's body is indented by B4, not by continuation.

4. `` do `STEP(i) while (i < 4); ``
```
module m;
  initial begin
    do
      `STEP(i)
    while (i < 4)
      ;
    x = 1;
  end
endmodule
```
Same output for `` do `MY_STMT(x) while (c); `` with and without `statement_like = ["MY_STMT"]`. Path: section C bug (B12 → B10 → B4). Reference: `do x++; while (c);` → `do` / `x++;` / `while (c);` (B10 P:5869 breaks before every `do` body).

## J. cst-oracle (tests/test_formatter_cst_oracle.cpp)

- Statement/member starts: not compared today. `collect()` (:42) maps each file-located, non-macro token offset to its owner node kind and grandparent; macro-expanded tokens and inactive branches are skipped (:54, :206-208).
- Compares 10 facts on the merged stream after `format_tokens` (:200-201): DesignUnitOpen, Prototype, PortList, CaseItemColon, Replication, EnumBody (`wrap.list_kind`), BlockNameColon, PatternKeyColon, ArgList-ish (one-way), parameter list (one-way). Second test (:240) checks `enclosing_open` and StructBody against backward walks.
- Fixtures: `tests/fixtures/formatter_corpus` (26), `tests/rtl/hpc60` (61), `tests/rtl/lazyverilog_formatter_corpus/rtl` (1), plus `LAZYVERILOG_FORMAT_CORPUS` dirs (nightly: ibex, cva6, cv32e40p, ~830 clean files); only files slang parses with no error (`formatter_corpus_tree.hpp:90-92`); `CHECK(checked_files - external >= 80)`.
- Known differences a `starts_item` ⇔ slang statement/member start comparison will face:
  - Prefix labels `l1:` and attributes `(* *)`: slang's statement/member starts at the label/attribute; the spec makes them separate prefix items, so the following token is also `starts_item`.
  - Timing controls: slang `TimingControlStatement` nests the controlled statement (two starts: `#`/`@` and `y`); the spec keeps one item.
  - Footers/headers: `end*`, `join*`, `endcase` are items (BlockFooter) but no slang statement start; `else`, do-while `while` are not statements in slang.
  - Case items: slang `CaseItem` starts at the label and its statement is nested; label colon item vs body item.
  - Macros: a macro item's `` `M `` token has no syntax node (expansion location); slang starts sit on expanded tokens.
  - Directive/comment lines: not slang nodes; comments are not code tokens.
  - Generate regions, ANSI port declarations (not members), `for` header declarations, class-item qualifiers (`static`, `local`, `rand` before the member), DPI `import "DPI-C"`.
  - Merged stream: today the oracle reads facts SyntaxPass recomputed on the merged stream; with copied item facts it must read those (spec: check runs and copied facts).

## K. Counts and migration order

Call sites (excluding definitions and recursion):

| Decider | Sites |
|---|---|
| at_statement_start | 4 (SyntaxPass) |
| prefixed_item_start | 2 |
| after_timing_control | 1 |
| follows_module_item_boundary | 3 (`is_basic_sv_item_boundary` lambda 3) |
| starts_new_statement_keyword | 1 |
| macro_statement_end | 2 |
| continues_after_macro_line | 2 |
| continues_from_prev | 2 (via line_continues) |
| line_continues | 2 |
| continuation_context | 1 |
| wrap_starts_line | 1 (+1 inline copy in A11) |
| statement_end_walk | 2 wrappers + 6 recursive |
| statement_end_before_macro_pass | 1 |
| simple_statement_end_from | 7 (all in B4) |
| begin_end_statement_end_from | 1 |
| controlled_body_extents | 1 |
| extend_over_conditional_branches | 1 |
| procedural_body_start | 2 |
| single_statement_control_body_start | 2 |
| `macro.ends_statement` readers | 14 |
| `keeps_line_break` / `may_end_macro_statement` / `macro_line_continues` / `ends_source_line` readers | 2 / 4 / 1 / 2 |
| item_allowlist calls in consumers | 25 |

Suggested migration order (least output risk first):
1. StructureParser writes `item`/`starts_item`/kind/level/parent, read by no consumer; add the cst-oracle `starts_item` fact with the J known differences; zero output change.
2. Move roles that need item starts into the parser, same readers: LabelColon (P:4159), CaseItemColon (P:4475), DoWhileWhile (P:4147, fixes ③ row 4 and the macro do-while bug: the only expected change here).
3. Replace classification predicates with facts, mostly spacing: `<=` role (2 readers), unary/binary (3), InstancePorts/GateTerminals bracket kinds (8 + 2 helpers), `#(` DelayHash (closes_control_header, WrapPass P:5451), trailing dimension (1). Byte-identical expected; checked by corpus drift.
4. Macro statement end in the parser (delete C machinery, MacroPass keeps config flags); 14 `ends_statement` readers switch to item boundaries. Medium risk: the re-query loop and list rules (A24, P:7190) depend on it.
5. Brace-less bodies: B4/B5/B6/B7/B1 → item level/parent in IndentPass; B10/B11 from items. Medium risk (`ifdef` bodies B7, format-off regions, attribute-led bodies).
6. Continuations: A11/A12/A13 → "break inside item"; keep list/brace/`case inside`/`@*`/empty-close rules as item-internal layout. Highest risk: brings ③ rows 1-3 and must keep the 18 conditions' cases (`declaration_head`, `statement_comma`, conditional `:`, `endif` restore) the same.
7. AlignPass `push_line` by item (continuation-line exclusion P:6497, declaration detection), then empty the allowlist.
