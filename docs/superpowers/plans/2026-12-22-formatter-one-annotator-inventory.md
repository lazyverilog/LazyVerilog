# Annotator inventory (spec part ②) — origin/main 3d81d49

Files: `P` = src/features/formatter_passes.hpp, `T` = formatter_token.hpp, `X` = formatter_lexer.hpp, `B` = formatter_branches.hpp, `Rn` = formatter_renderer.hpp.
Consumer code = consumer class bodies + the 100 free functions reachable only from consumers (call graph over P/Rn/B/X; script in this scratchpad: cg.py, cg2.py, cg3.py).
Fact stage = SyntaxPass, TokenCollector + 14 fact-only helpers (`mark_header_keywords`, `mark_subroutine_formals`, `mark_instance_chains`, `mark_named_items`, `mark_use_clause_colons`, `list_open_before_comma`, `is_prototype_at`, `opens_design_unit_at`, `opens_constraint_block`, `is_unit_level_sync_keyword`, `is_statement_sync_keyword`, lexer format-marker helpers).
71 helpers are shared (both stages call them), among them `prev_code`, `next_code`, `opens_indent_scope_at`, `is_fork_block_open`, `is_procedural_block_at`, `closes_control_header`, `is_struct_or_union_body_brace`, `simple_statement_end_from`, `macro_statement_end`, `find_header_keyword_before`, `instance_name_before`, `instance_module_before`, `chains_instance`.
Notes on the call graph: `in_prefix_position`/`ends_operand(tokens, i)` look shared only because of a name clash with a SyntaxPass lambda `ends_operand(TK)` (P:3871). Both are really consumer-only.

## A. Role/bracket facts today

Rc = reads in consumer code (direct field reads; reads through a wrapper are listed with the wrapper). W = writer.

| Fact (struct) | Maps to (spec value, or new value: X) | Writer(s) | Rc | Notes |
|---|---|---|---|---|
| `opens_struct_body` (SyntaxFacts) | BracketKind `StructBody` | P:3500 `SyntaxPass::mark_struct_bodies` | 0 direct; 13 via `is_struct_or_union_body_brace` (P:1232) | wrapper also called once in SyntaxPass (P:4280) |
| `opens_brace_block` (Topology) | BracketKind `BraceBlock` (else `Concat`/`Pattern`/…) | P:3733, 3745, 3753 (SyntaxPass::run), reset P:3592 (`recover`) | 13 (+3 `is_expression_brace` P:4401, `closes_indent_scope_at` P:566, `is_statement_block_list` P:1728) | |
| `is_replication_brace` | BracketKind `Replication` | P:3904 | 1 (P:8475) | |
| `is_repetition_bracket` | BracketKind `Repetition` | P:3777 | 4 (P:2796, 7977-7979) | spacing_gap re-derives the innermost `[` by hand (P:7963) |
| `starts_argument_list` | BracketKind `ArgList` | P:3666 | 4 (P:1976, 5303, 5568, 8053) | `new(` is not marked; spacing_gap P:8055/8141 re-detect it |
| `ends_argument_list` | BracketKind `ArgList` on the `)` | P:3720 | **0** (dead) | delete |
| `starts_parameter_list` | BracketKind `ParamList` — covers header `#(`, class `#(`, instance override, type specialization | P:3639 | 6 (P:1976, 3071, 3394, 3444, 5304, 5389) | consumers split it again: new value `InstanceParams` (P:3393, 5411), class header (P:4391) |
| `starts_port_list` | BracketKind `PortList` | P:3669 | 5 (P:2809, 5457, 6249, 8050, 8164) | |
| `opens_subroutine_formals` | BracketKind `SubroutineFormals` | P:2702 `mark_subroutine_formals` | 1 (P:2720 `is_function_task_declaration_open`, called 2×) | |
| `after_subroutine_keyword` | BracketKind `SubroutineFormals` (decl formals) | P:2704 | 1 (P:5494) | WrapPass P:5498-5506 adds sequence/property/let/covergroup/checker formals by hand |
| `header_keyword` (index) | not a role: owner index, keep (or fold into `PortList`/`ParamList` + owner) | P:2631 `mark_header_keywords` | 0 direct; via `find_header_keyword_before` 4 | |
| `instance_chain_head` (index) | helper for BracketKind `InstancePorts` | P:3381 `mark_instance_chains` | 1 (P:3343) | classification itself is consumer-only (`is_instance_port_open` P:3339) |
| `gate_chain_head` (index) | helper for BracketKind `GateTerminals` | P:3385 | 1 (P:3265) | classification consumer-only (`is_gate_terminal_open` P:3256) |
| `named_item_list` (index) | keep index; the `(` itself → new value `NamedConnection` | P:3432 `mark_named_items` | 3 (P:3443, 5443, 8048) | |
| `is_case_item_colon` | TokenRole `CaseItemColon` | P:4363 | 7 | |
| `is_block_name_colon` | `BlockNameColon` | P:3857 | 5 | |
| `is_item_label_colon` | `ItemLabelColon` **and** `StatementLabelColon` (one boolean today) | P:3950 | 2 (P:8338, 8414) | no consumer distinguishes the two |
| `is_pattern_key_colon` | `PatternKeyColon` | P:4233 | 3 | |
| `is_use_clause_colon` | `UseClauseColon` | P:3454 `mark_use_clause_colons` | 2 | |
| `is_min_typ_max_colon` | `MinTypMaxColon` | P:4175 | 1 | `TernaryColon`/`RangeColon`/`BitSelectColon` have no fact: spacing_gap derives range from `bracket_depth` (P:8241, 8282) |
| `separates_brace_block_items` | new value: `;` roles `BlockItemSemicolon` / `ForHeaderSemicolon` (spec has none for `;`) | P:3754 | 1 (P:8433) | continues_from_prev P:2472 re-detects the `for` header `;` |
| `is_prototype` | new value: keyword role `Prototype` | P:3540 | 0 (read by shared `opens_indent_scope_at` P:524) | |
| `opens_design_unit` | new value: keyword role `DesignUnitOpen` | P:3541 | 4 (P:5918, 6252, 6259, 6268) | |
| `ends_do_while` | new value: keyword role `DoWhileWhile` | P:3933 | 4 (P:4801, 4886, 5869, 6064) | writer depends on MacroPass output (see D) |
| `is_intra_assignment_repeat` | new value: keyword role `IntraAssignRepeat` | P:3917 | 1 (+2 shared: P:163, 2733) | |
| `opens_indent_scope` | new value: keyword role/trait `ScopeOpen` | P:3633, 3834, 3837 | **0** — IndentPass recomputes `opens_indent_scope_at()` (P:6274) | field = `opens_indent_scope_at() ‖ opens_design_unit`; IndentPass treats design units separately |
| `closes_indent_scope` | new value: `ScopeClose` | P:3634, 3835, 3838 | **0** — consumers call `closes_indent_scope_at()` 3× (P:6215, 6012, 8180) | |
| `may_end_macro_statement` | ITEM (③) | P:4302 | 3 (P:2530, 4657, 4669) | |
| `macro_line_continues` | ITEM (③) | P:4294 | 1 (P:4665) | |
| `in_covergroup`, `in_modport`, `in_clocking_block`, `in_property_expr`, `in_production` (SyntaxFacts) | context flags, keep (the context stack's output); `in_property_expr`/`in_production` feed new keyword role `PropertyOperator` | P:3624, 3625, 3626, 4103, 3629 | 1, 2, 1, 5, 1 | `is_property_operator_keyword` (P:260, shared) is the role in all but name; consumers call it 6× |
| `in_attribute_instance` (Lexeme) | context, keep (or BracketKind new `Attribute` for `(*`) | X:387 | 25 | |
| `continues_vector_literal`, `is_table_row` (Lexeme) | lexer facts, keep | X:186/190, X:820 | 4, 1 | |
| `MacroMetadata::{ends_statement, opens_indent_scope, closes_indent_scope}` (MutableData, MacroPass) | read as roles by role predicates (`is_relational_less_equal` P:2753, `ends_operand` P:317, `follows_module_item_boundary` P:3133, `is_var_declaration_trailing_dimension_open` P:2860) | P:4633/4635/4692 | many | order hazard if those predicates move to SyntaxPass (see D) |

Roles with **no fact at all** (classified only in consumers): `InstancePorts`, `GateTerminals`, `InstanceParams`(new), `ModportPorts`(new), `EnumBody`(new, WrapPass P:5363-5372), `ControlHeader`, `EventList`, `Strength`(new), `NamedConnection`(new), stream `{<<`(new), constraint/dist/bins braces (new), `UnaryOperator`/`BinaryOperator`, `NonblockingAssign`/`LessEqual`, `DelayHash`/`ParameterHash`, `EventControl` vs sampling `@` (new `SamplingEvent`), named-item `.` (new `NamedItemDot`), `ForkBlock`/`Process`/`PropertyOperator` keyword roles (new).

## B. Consumer classification calls

Scope: every `prev_code(`/`next_code(` and every call to a `bool f(const TokenStream&, …)` predicate inside consumer code. 247 call sites.
**Totals: ROLE 120, ITEM 61, LAYOUT 66.**

#### MacroPass — 5 calls (ROLE 1 / ITEM 4 / LAYOUT 0)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 4619 | MacroPass::run | next_code | macro has an argument list `(` -> BracketKind ArgList (macro args) | ROLE |
| 4667 | MacroPass::mark_statement_ends | prev_code | previous macro ended a statement -> does an item start here | ITEM |
| 4672, 4674 | MacroPass::mark_statement_ends | next_code, continues_after_macro_line | user break after macro continues the expression? | ITEM |
| 4689 | MacroPass::mark_statement_ends | next_code | own `;` follows the macro statement? | ITEM |

#### WrapPass — 58 calls (ROLE 32 / ITEM 6 / LAYOUT 20)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 4715 | WrapPass::run | next_code | macro invocation followed by its own `;` | ITEM |
| 4775 | WrapPass::run | is_struct_or_union_body_brace | `;` inside a struct body -> BracketKind StructBody of enclosing_open | ROLE |
| 4797, 4800 | WrapPass::run | prev_code×2 | `;` after the `)` of a do-while `while` -> keyword role DoWhileWhile (new) / ControlHeader | ROLE |
| 4805 | WrapPass::run | prev_code | `)` closes a case/randsequence header -> BracketKind ControlHeader (case header) | ROLE |
| 4814 | WrapPass::run | next_code | `inside`/`matches` after a case header -> keyword role CaseHeaderSuffix (new) | ROLE |
| 4844, 4890, 4914 | WrapPass::run | is_fork_block_open×3 | `fork` opens a block (not `wait/disable fork`) -> keyword role ForkBlock (new) | ROLE |
| 4850, 4916, 4919, 4949, 4961 | WrapPass::run | is_empty_brace_pair×5 | empty `{}` (matching == brace+1): structure, not classification | LAYOUT |
| 4852, 4901, 4915 | WrapPass::run | is_expression_brace×3 | expression brace vs block brace -> BracketKind != BraceBlock | ROLE |
| 4854 | WrapPass::run | next_code | next code token kind for break placement (`} name`, `} ;`, `} else`) | LAYOUT |
| 4865, 4951, 4960, 5299, 5382, 5433, 5545 | WrapPass::run | is_struct_or_union_body_brace×7 | brace opens a struct/union body -> BracketKind StructBody | ROLE |
| 4907 | WrapPass::run | prev_code | token after `begin :`/`end :` is the block name -> role BlockName (new) / BlockNameColon on prev | ROLE |
| 4918, 5379 | WrapPass::run | is_multiline_brace_construct×2 | constraint/dist/coverpoint-bins brace -> BracketKind ConstraintBody/DistList/CoverpointBins (new) | ROLE |
| 4926 | WrapPass::run | next_code | `;` right after a brace construct close | LAYOUT |
| 5089 | WrapPass::run | prev_code | item preceded by a leading comma | LAYOUT |
| 5226, 5227, 5230, 5235, 5238 | WrapPass::run | next_code×5 | shape of a list item (`.d(x)` / bare name) inside a known list | LAYOUT |
| 5400 | WrapPass::run | is_class_header_parameter_list | `#(` of a class header -> BracketKind ParamList (declaration) | ROLE |
| 5411 | WrapPass::run | is_instance_parameter_open | `#(` of an instance override -> BracketKind InstanceParams (new) | ROLE |
| 5417, 5421, 5556 | WrapPass::run | list_edge_is_directive×2, parameter_list_contains_directive | directive at list edge / inside list | LAYOUT |
| 5462, 5468 | WrapPass::run | prev_code×2 | modport item parens -> BracketKind ModportPorts (new) | ROLE |
| 5478 | WrapPass::run | next_code | comma after a modport item close | LAYOUT |
| 5485 | WrapPass::run | is_instance_port_open | instance port list -> BracketKind InstancePorts | ROLE |
| 5491 | WrapPass::run | is_gate_terminal_open | gate terminal list -> BracketKind GateTerminals | ROLE |
| 5498, 5500 | WrapPass::run | prev_code×2 | sequence/property/let/covergroup/checker formals -> BracketKind SubroutineFormals | ROLE |
| 5579, 5582 | WrapPass::run | prev_code, macro_row_in_expression | macro call juxtaposed in an expression (continuation) | ITEM |
| 5702 | WrapPass::run | is_blank_line_boundary | blank line / line start (input trivia, layout) | LAYOUT |
| 5772 | WrapPass::mark_expression_continuations | line_continues | line continues the statement | ITEM |
| 5778 | WrapPass::apply_procedural_block_wrap | is_procedural_block_at | procedural block keyword (not property `always`, not `assert final`) -> keyword role Process (new) | ROLE |
| 5820 | WrapPass::apply_single_statement_control_wrap | is_fork_block_open | `fork` opens a block (not `wait/disable fork`) -> keyword role ForkBlock (new) | ROLE |
| 5835, 5845 | WrapPass::apply_single_statement_control_wrap | next_code×2 | first token of the controlled statement body | ITEM |
| 5868 | WrapPass::apply_single_statement_control_wrap | prev_code | `)` closes a do-while header -> keyword role DoWhileWhile (new) | ROLE |
| 5915, 5917 | WrapPass::freeze_attribute_instances | next_code×2 | token after an attribute instance | LAYOUT |

#### WrapPass/Align helpers (list layout) — 21 calls (ROLE 3 / ITEM 1 / LAYOUT 17)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 1670 | wrap_starts_line | is_blank_line_boundary | blank line / line start (input trivia, layout) | LAYOUT |
| 1683, 1685, 1687, 1690, 1693, 1695 | callee_chain_start | prev_code×6 | start of the callee chain (indent anchor) | LAYOUT |
| 1743, 1748, 1778, 1780, 1783, 1785 | list_indent_rule | prev_code×5, next_code | name/first item/module name column for the list indent | LAYOUT |
| 1977 | LineGeometry::tail_width | is_instance_port_open | instance port list -> BracketKind InstancePorts | ROLE |
| 2008 | LineGeometry::starts_line | wrap_starts_line | blank line / line start (input trivia, layout) | LAYOUT |
| 2042 | LineGeometry::compute_indent | line_continues | line continues the statement | ITEM |
| 2082, 2094, 2109 | top_level_list_items | next_code×3 | list item boundaries | LAYOUT |
| 2169 | list_line_placement | is_struct_or_union_body_brace | brace opens a struct/union body -> BracketKind StructBody | ROLE |
| 2179 | list_line_placement | is_statement_block_list | statement-block brace list -> BracketKind BraceBlock | ROLE |

#### IndentPass — 2 calls (ROLE 2 / ITEM 0 / LAYOUT 0)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 6215 | IndentPass::run_blocks | closes_indent_scope_at | closer of an indent scope -> keyword_traits closes + BracketKind BraceBlock + PropertyOperator role (already frozen as topology.closes_indent_scope) | ROLE |
| 6274 | IndentPass::run_blocks | opens_indent_scope_at | opener of an indent scope -> keyword_traits opens + context (frozen as topology.opens_indent_scope minus design unit) | ROLE |

#### IndentPass helpers — 16 calls (ROLE 4 / ITEM 9 / LAYOUT 3)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 580 | procedural_body_start | is_procedural_block_at | procedural block keyword (not property `always`, not `assert final`) -> keyword role Process (new) | ROLE |
| 583, 591, 597, 600 | procedural_body_start | next_code×4 | first token of the controlled statement body | ITEM |
| 5953 | extend_over_conditional_branches | prev_code | directive nesting between control and body | LAYOUT |
| 6001, 6045, 6049, 6051, 6059 | controlled_body_extents | next_code×5 | first token of the controlled statement body | ITEM |
| 6009 | controlled_body_extents | is_fork_block_open | `fork` opens a block (not `wait/disable fork`) -> keyword role ForkBlock (new) | ROLE |
| 6012 | controlled_body_extents | closes_indent_scope_at | closer of an indent scope -> keyword_traits closes + BracketKind BraceBlock + PropertyOperator role (already frozen as topology.closes_indent_scope) | ROLE |
| 6017 | controlled_body_extents | prev_code×2 | range before body (disabled-region keywords) | LAYOUT |
| 6035 | controlled_body_extents | is_procedural_block_at | procedural block keyword (not property `always`, not `assert final`) -> keyword role Process (new) | ROLE |

#### AlignPass — 24 calls (ROLE 5 / ITEM 3 / LAYOUT 16)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 6399, 6401 | AlignPass::run | prev_code×2 | `begin` after a for/foreach/while/repeat header -> BracketKind ControlHeader + keyword_traits loop control | ROLE |
| 6436, 6438 | AlignPass::run | next_code×2 | `local`/`protected` starts a declaration (not `local::`) | ITEM |
| 6479, 6499, 6884, 7135, 7214, 7266, 7315, 7318, 7523, 7564, 7565, 7584, 7641, 7695, 7757 | AlignPass::run | next_code×11, prev_code×4 | field extraction inside an already-classified line/item | LAYOUT |
| 6524 | AlignPass::run | is_relational_less_equal | `<=` nonblocking assign vs less-equal -> TokenRole NonblockingAssign/LessEqual | ROLE |
| 6561 | AlignPass::run | prev_code | identifier counts as a declared name (not member/timing operand) -> declaration vs statement | ITEM |
| 7120 | AlignPass::run | prev_code | line is an item of a module port list -> BracketKind PortList via enclosing_open | ROLE |
| 7242 | AlignPass::run | is_struct_or_union_body_brace | brace opens a struct/union body -> BracketKind StructBody | ROLE |
| 7828 | AlignPass::shift_column_anchored_lines | is_blank_line_boundary | blank line / line start (input trivia, layout) | LAYOUT |

#### declaration helpers (Align/Spacing) — 23 calls (ROLE 5 / ITEM 15 / LAYOUT 3)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 1203 | escaped_name_gap | prev_code | token before an escaped name delimiter (width) | LAYOUT |
| 1253 | starts_variable_declaration | is_struct_or_union_body_brace | brace opens a struct/union body -> BracketKind StructBody | ROLE |
| 1255 | starts_variable_declaration | next_code | line is a variable declaration / declaration shape | ITEM |
| 1342, 1364, 1372, 1377, 1390, 1392, 1402, 1407 | is_var_decl_line | starts_variable_declaration, next_code×7 | line is a variable declaration / declaration shape | ITEM |
| 1500 | is_var_decl_line | prev_code | declaration field end | LAYOUT |
| 1615 | skip_attribute_instances | next_code | skip attribute instances | LAYOUT |
| 1635 | var_decl_item | is_var_decl_line | line is a variable declaration / declaration shape | ITEM |
| 2783 | is_modport_typed_declarator | next_code | `my_if.mp name` declarator shape | ITEM |
| 2810 | is_var_declaration_trailing_dimension_open | is_function_task_declaration_open | function/task formals `(` -> BracketKind SubroutineFormals | ROLE |
| 2853, 2855 | is_var_declaration_trailing_dimension_open | prev_code×2 | `)` closes a parameter override `T #(..)` -> BracketKind InstanceParams/ParamList | ROLE |
| 2859 | is_var_declaration_trailing_dimension_open | closes_control_header | `)` closes a control header/timing control -> BracketKind ControlHeader/EventList | ROLE |
| 2877, 2885, 2937 | is_var_declaration_trailing_dimension_open | prev_code×2, next_code | element start / declared-name count for a declarator dimension | ITEM |
| 2911 | is_var_declaration_trailing_dimension_open | is_modport_typed_declarator | `my_if.mp name` declarator shape | ITEM |

#### SpacingPass (spacing_gap) — 44 calls (ROLE 38 / ITEM 2 / LAYOUT 4)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 7945 | spacing_gap | prev_code | `)` closes macro arguments (macro size) -> BracketKind ArgList | ROLE |
| 7957, 7958 | spacing_gap | prev_code×2 | neighbour is an SVA repetition `[` -> BracketKind Repetition | ROLE |
| 7998, 8004, 8117 | spacing_gap | next_code×3 | sole content between parens/braces | LAYOUT |
| 8017 | spacing_gap | prev_code | (feeds L_prefix) -> TokenRole UnaryOperator | ROLE |
| 8018, 8247 | spacing_gap | in_prefix_position×2 | operator in prefix position -> TokenRole UnaryOperator/BinaryOperator | ROLE |
| 8042 | spacing_gap | is_instance_connection_open | `(` of a named connection `.p(` -> BracketKind NamedConnection (new; named_item_list today) | ROLE |
| 8051, 8147, 8159 | spacing_gap | is_gate_terminal_open×3 | gate terminal list -> BracketKind GateTerminals | ROLE |
| 8055, 8141 | spacing_gap | prev_code×2 | `(` after `new`/`new[]` -> BracketKind ArgList (constructor) | ROLE |
| 8074 | spacing_gap | dot_keeps_space_after | `.` of a named connection/port expression/pattern var -> TokenRole NamedItemDot (new) | ROLE |
| 8097 | spacing_gap | closes_strength | `)` closes a drive/charge strength -> BracketKind Strength (new) | ROLE |
| 8101, 8104 | spacing_gap | next_code, is_var_declaration_trailing_dimension_open | `[` after a name is a declarator dimension (needs declaration vs statement) | ITEM |
| 8118, 8123 | spacing_gap | is_instance_port_open×2 | instance port list -> BracketKind InstancePorts | ROLE |
| 8124 | spacing_gap | is_function_task_declaration_open | function/task formals `(` -> BracketKind SubroutineFormals | ROLE |
| 8153, 8154 | spacing_gap | prev_code×2 | production `rand join (` -> keyword role ProductionJoin (new) | ROLE |
| 8180 | spacing_gap | closes_indent_scope_at | closer of an indent scope -> keyword_traits closes + BracketKind BraceBlock + PropertyOperator role (already frozen as topology.closes_indent_scope) | ROLE |
| 8191 | spacing_gap | is_empty_brace_pair | empty `{}` (matching == brace+1): structure, not classification | LAYOUT |
| 8218 | spacing_gap | prev_code | `'{` after `tagged Name` -> BracketKind Pattern (tagged value, not cast) | ROLE |
| 8232 | spacing_gap | is_relational_less_equal | `<=` nonblocking assign vs less-equal -> TokenRole NonblockingAssign/LessEqual | ROLE |
| 8273, 8457, 8466 | spacing_gap | prev_code×3 | `(` after `@` -> BracketKind EventList | ROLE |
| 8323 | spacing_gap | prev_code | `@` after `#d` delay -> TokenRole DelayHash on prev | ROLE |
| 8325 | spacing_gap | prev_code | `)` of an intra-assignment repeat -> keyword role IntraAssignRepeat / ControlHeader | ROLE |
| 8328 | spacing_gap | closes_control_header | `)` closes a control header/timing control -> BracketKind ControlHeader/EventList | ROLE |
| 8335, 8342, 8354, 8360 | spacing_gap | is_covergroup_event_at×4, is_named_clocking_event_at | covergroup/clocking sampling `@` -> TokenRole SamplingEvent (new) | ROLE |
| 8483, 8484, 8485, 8486, 8488 | spacing_gap | prev_code×2, is_stream_operator_at×3 | stream concatenation `{<<` -> TokenRole StreamOperator (new) / BracketKind Stream (new) | ROLE |

#### BlankLinePass — 1 calls (ROLE 0 / ITEM 0 / LAYOUT 1)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 8526 | BlankLinePass::run | is_blank_line_boundary | blank line / line start (input trivia, layout) | LAYOUT |

#### continuation helpers (-> ③) — 14 calls (ROLE 5 / ITEM 8 / LAYOUT 1)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 2357, 2358 | macro_row_in_expression | prev_code, macro_in_expression | macro call juxtaposed in an expression (continuation) | ITEM |
| 2388 | continues_from_prev | is_blank_line_boundary | blank line / line start (input trivia, layout) | LAYOUT |
| 2405, 2490 | continues_from_prev | is_struct_or_union_body_brace×2 | brace opens a struct/union body -> BracketKind StructBody | ROLE |
| 2412 | continues_from_prev | prev_code | `*` of `@*` -> TokenRole ImplicitEvent (new) | ROLE |
| 2472 | continues_from_prev | prev_code | `;` inside a for header -> BracketKind ControlHeader (for) / TokenRole ForHeaderSemicolon (new) | ROLE |
| 2503, 2512 | continues_from_prev | next_code, prev_code | declaration head split by a comment / function header scope | ITEM |
| 2531 | continues_from_prev | macro_row_in_expression | macro call juxtaposed in an expression (continuation) | ITEM |
| 2545 | continues_from_prev | in_prefix_position | operator in prefix position -> TokenRole UnaryOperator/BinaryOperator | ROLE |
| 2572, 2582, 2583 | line_continues | continues_from_prev×2, next_code | line continues the statement | ITEM |

#### consumer-only predicates — 39 calls (ROLE 25 / ITEM 13 / LAYOUT 1)

| passes.hpp line(s) | enclosing | call(s) | question | verdict |
|---|---|---|---|---|
| 292, 293 | is_named_clocking_event_at | prev_code×2 | `@` after `clocking name` -> TokenRole SamplingEvent (new) | ROLE |
| 453, 459 | dot_keeps_space_after | prev_code×2 | `.` of a named connection/port expression/pattern var -> TokenRole NamedItemDot (new) | ROLE |
| 933 | closes_strength | next_code | `)` closes a drive/charge strength -> BracketKind Strength (new) | ROLE |
| 2751 | is_relational_less_equal | prev_code×2 | `<=` role walk back to the statement start (needs stmt start: SyntaxPass context) | ROLE |
| 2754 | is_relational_less_equal | closes_control_header | `<=` nonblocking assign vs less-equal -> TokenRole NonblockingAssign/LessEqual | ROLE |
| 3006 | module_header_import_owner | is_module_header_import_semicolon | `import` inside a module header -> keyword role HeaderImport (new) | ROLE |
| 3069 | module_header_parameter_hash_owner | next_code | `#(` of a module header -> BracketKind ParamList (header_keyword) | ROLE |
| 3115, 3120, 3121, 3156, 3163, 3179, 3187 | follows_module_item_boundary | prev_code×7 | module item boundary before the instance | ITEM |
| 3262, 3271, 3273, 3275, 3277, 3282 | is_gate_terminal_open | prev_code×6 | gate terminal list -> BracketKind GateTerminals | ROLE |
| 3290 | is_gate_terminal_open | follows_module_item_boundary, prev_code | module item boundary before the instance | ITEM |
| 3342 | is_instance_port_open | chains_instance | instance port list -> BracketKind InstancePorts | ROLE |
| 3347, 3348, 3357 | is_instance_port_open | prev_code×2, follows_module_item_boundary×2 | module item boundary before the instance | ITEM |
| 3398, 3400, 3403, 3406, 3408 | is_instance_parameter_open | next_code×4, is_instance_port_open | `#(` of an instance override -> BracketKind InstanceParams (new) | ROLE |
| 3445 | is_instance_connection_open | is_instance_port_open | instance port list -> BracketKind InstancePorts | ROLE |
| 4375 | class_header_parameter_list_owner | prev_code | `#(` owner is a class header -> BracketKind ParamList | ROLE |
| 4452 | is_multiline_brace_construct | is_in_inline_brace_block | inside an inline constraint kept on one line (comment-dependent) | LAYOUT |
| 4460 | is_multiline_brace_construct | follows_coverpoint_expression | coverpoint bins brace vs expression concat -> BracketKind CoverpointBins (new) | ROLE |

#### B-supplement (not in the 247): classification without prev_code/next_code or a TokenStream predicate

| Site | Enclosing | Question | Verdict |
|---|---|---|---|
| P:4806, 4835, 5844, 5855, 561, 6032 | WrapPass::run ×2, apply_single_statement_control_wrap ×2, closes_indent_scope_at, controlled_body_extents | `is_property_operator_keyword(Tok)` — `if/else/case/repeat` as property/production operator | ROLE (new keyword role `PropertyOperator`) |
| P:5855, 6062 | apply_single_statement_control_wrap, controlled_body_extents | `is_single_stmt_control(Tok)` (reads `is_intra_assignment_repeat`) | ROLE (traits + `IntraAssignRepeat`) |
| P:5363-5372 | WrapPass::run (list dispatch) | backward walk to `enum` at the same brace depth | ROLE (new BracketKind `EnumBody`) |
| P:7960-7967 | spacing_gap | hand walk to the innermost `[` | ROLE (`enclosing_open` + `Repetition` on bracket) |
| P:274-282 | is_covergroup_event_at | backward walk to `covergroup` before `;` | ROLE (`SamplingEvent`) |
| P:2999-3009 | module_header_import_owner | backward walk to the module-like header | ROLE (new keyword role `HeaderImport`) |
| P:4378-4386 | class_header_parameter_list_owner | backward walk to `class`/`extends`/`implements` | ROLE (`ParamList` vs `InstanceParams`) |
| P:4454-4463 | is_multiline_brace_construct | backward walk to `coverpoint`/`dist`/`constraint` | ROLE (new brace kinds) |
| P:3352-3356 | is_instance_port_open | walk back over the instance chain | ITEM (module item boundary) |
| P:6392-6420 | AlignPass::run | `begin` owned by a for/foreach/while/repeat header (begin stack) | ROLE (`ControlHeader`) |
| size_t helpers called from consumers | WrapPass P:4740, IndentPass P:6242 (`module_header_import_owner`); IndentPass P:6245 (`module_header_parameter_hash_owner`); WrapPass P:5399, IndentPass P:6250, list_indent_rule P:1798 (`find_header_keyword_before`); list_indent_rule P:1777 (`instance_name_before`); controlled_body_extents P:6005-6068 ×8 (`simple_statement_end_from`, `single_statement_control_body_start`); WrapPass P:5780, controlled_body_extents P:6036 (`procedural_body_start`) | owner lookups (ROLE: owner index or BracketKind) and statement extents (ITEM) | header/owner: ROLE; extents: ITEM |

## C. Keyword sets spelled out more than once

| Logical set | Copies (file:line, function) | Differences between copies |
|---|---|---|
| Control keywords (with header) | P:64 `is_control_keyword` {if,for,foreach,while,case,casex,casez,repeat}; P:156 `is_single_stmt_control` {if,for,foreach,while,repeat,forever}; P:2737 `closes_control_header` = both ∪ {wait,`@`,`#`,case,casex,casez}; P:4074 `at_statement_start` (owner of `)`) {if,for,foreach,while,repeat,wait,`@`,`#`,randsequence}; P:6403 AlignPass `control_owned` {for,foreach,while,repeat}; P:3172-3182 `follows_generate_control` {if,for}+else+case-item colon; P:1027 `opens_constraint_block` {foreach,if}+else | `case*` in control/closes_control_header, not in single_stmt/at_statement_start; `forever` only in single_stmt; `wait` only in closes_control_header/at_statement_start; `randsequence` only in at_statement_start; AlignPass lacks `if`; generate lacks `foreach`(n/a) and `case` header |
| Case openers | P:744 `simple_statement_end_from::opens_case` {case,casex,casez,randcase}; P:4320 `mark_case_items…`; P:6093 `closer_matches`(endcase); X:998 lexer `pairs`; P:69 `is_open_block`; P:736 `unique/priority` qualified {if,case,casex,casez}; P:4808 WrapPass header break {case,casex,casez,randsequence}; P:2737 `closes_control_header` {case,casex,casez}; X:1040 lexer `opens` | randcase absent from P:736, 2737, 4808 (no header — correct for 2737/4808); randsequence in 4808 only |
| Block closers | P:84 `is_close_block` (19: end, endclass, endfunction, endtask, endcase, `}`, endgenerate, endgroup, endproperty, endsequence, endchecker, endclocking, endconfig, endprimitive, endspecify, endtable, join, join_any, join_none); P:3082 `is_basic_sv_item_boundary` {`;`,begin,end,generate,endgenerate,endtask,endfunction,endclocking,endgroup,endproperty,endsequence,endchecker,endspecify,endclass}; P:6130 `scopes_closed_by` generic {end,join*, `}`,endcase}; P:110 `is_unit_level_sync_keyword` closers {endmodule,endinterface,endpackage,endprogram,endclass,endchecker,endprimitive,endconfig,endfunction,endtask}; P:2833 `element_start`: (`is_close_block` − `}`) ∪ outer ∪ {begin,fork,generate,else}; P:872 `starts_new_statement_keyword`: `is_close_block` − `}` ∪ outer | **item boundary lacks endcase, join/join_any/join_none, `}`, endtable, endconfig, endprimitive, endmodule/endinterface/endpackage/endprogram**; sync list lacks endgroup, endclocking, endproperty, endsequence, endspecify, endtable, endgenerate |
| Closer → opener pairing | P:6085 `closer_matches`; X:993 lexer `pairs`; X:1022 lexer `kOpeners` | lexer adds endmodule→{module,macromodule}, endinterface, endpackage, endprogram; `kOpeners` lacks casex/casez/randcase/randsequence/macromodule (harmless via `pairs`) |
| Scope openers | P:69 `is_open_block`; P:519 `opens_indent_scope_at` (+context); X:1037 lexer `opens` (+context) | lexer adds package, program, module/macromodule, interface (P handles them via `opens_design_unit`); lexer checks covergroup `with function` by prev token only, P via `is_covergroup_sample_function_header` P:406 |
| "end cannot reach past" scopes | P:6114 `is_declaration_scope` {function,task,generate,covergroup,property,sequence,clocking,specify,table,class}; X:1066 `walls_generic_closer` | **P lacks checker, config, primitive** (lexer has them, plus design units) |
| Design-unit openers | P:80 `is_outer_open` {module,interface,package,macromodule,program}; P:835 `starts_module_like_header` {module,interface,macromodule,program}; P:110 `is_unit_level_sync_keyword` openers {module,macromodule,package}; P:99 `is_block_design_unit_open` {class,checker,primitive,config}; X:1058-1062 | header set lacks package (by design); **sync set lacks program** (interface excluded with a comment, program not) |
| Design-unit closers | P:93 `is_outer_close`; P:103 `closes_design_unit` = outer ∪ {endclass,endchecker,endprimitive,endconfig}; P:110 | consistent |
| Procedural block keywords | P:165 `is_procedural_block_keyword` {initial,final,always,always_comb,always_ff,always_latch}; P:110 sync | **sync lacks `final`** |
| Assertion keywords | P:4098 `is_assertion` {assert,assume,cover,restrict,expect}; P:541 `opens_indent_scope_at`; X:1053; P:887 `starts_new_statement_keyword`; P:368 `is_procedural_block_at` {assert,assume,cover}; P:3563 `in_property` {property,sequence,expect} | P:368 subset is intentional (`final` only after those) |
| Declaration-leading keywords | P:223 `is_var_decl_leading_keyword` (types+automatic,static,const,rand,randc); P:817 `is_declaration_keyword` (dirs,types,parameter,localparam,var,const); P:905 `starts_declaration_keyword` (leading,dirs,var,struct,enum,union,tri,uwire,nettype); P:2892 `declares` (leading,dirs,parameter,localparam,typedef,net types,var,interconnect,local,protected,struct,union,enum); P:6432 AlignPass `qualified_declaration` (leading,var,local/protected¬`::`); P:2496 continues_from_prev `head` (leading,net types,var) | P:817 lacks automatic/static/rand/randc/net types; P:905 has only tri/uwire of the net types (lacks tri0/tri1/triand/trior/trireg/wand/wor/supply0/1 that P:228 lists); typedef/interconnect only in P:2892 |
| Prototype qualifiers | P:482 `is_prototype_at`; X:1089 lexer; P:2518 continues_from_prev `scope_indents` {extern,pure,import,export} | P:2518 has no skip list (virtual/static/…), and stops after 12 tokens |
| Item starters | P:872 `starts_new_statement_keyword`; P:4043 `at_statement_start`; P:3082 `is_basic_sv_item_boundary`; P:110/119 sync keywords | four different answers to "an item starts after/at this token" → ITEM (③) |

## D. Order hazards (fact stage reads consumer metadata)

| Site | Reads | Path | Effect |
|---|---|---|---|
| P:3930 SyntaxPass::run (`ends_do_while`) → P:683, 688, 690, 811 `simple_statement_end_from` | `mutable_.macro.opens_indent_scope`, `.closes_indent_scope`, `.ends_statement` | MacroPass runs after SyntaxPass, so in `run_layout_passes` (Rn:318) these are all false; in `format_tokens` SyntaxPass runs again on the merged stream (B:297) after the branch runs copied MacroPass output back (B:265) | `ends_do_while` can differ between the plain path and the merged re-run, and a configured block macro body is ignored on first run |
| Prospective (if moved to SyntaxPass as roles) | `macro.ends_statement` read by `is_relational_less_equal` P:2753, `ends_operand`/`in_prefix_position` P:317, `follows_module_item_boundary` P:3133 (→ `is_instance_port_open`, `is_gate_terminal_open`), `is_var_declaration_trailing_dimension_open` P:2860, `list_indent_rule` P:1789 | `ends_statement` is decided by MacroPass `mark_statement_ends` (P:4651-4694) from `[format.macros]` | `NonblockingAssign`/`LessEqual`, `Unary`/`Binary`, `InstancePorts`, `GateTerminals` cannot be filled in SyntaxPass unless `ends_statement` moves to the fact stage (the spec keeps it in MacroPass until ③) |
| Lexer | none | — | — |

## E. Hand-written depth loops in consumers

| Site | Counts | Purpose | enclosing_open / matching_token? |
|---|---|---|---|
| P:5147-5158 WrapPass `declares_port` | pd/bd/brd | top-level names in a port item | yes: `enclosing_open == list open` |
| P:5799-5810 WrapPass `apply_single_statement_control_wrap` | paren_depth | close of the control header | yes: `matching_token` of the header `(` (or BracketKind ControlHeader on the `)`) |
| P:6149 IndentPass `run_blocks` `level` | indent scopes | indent level | no (keyword scopes, not brackets) |
| P:6392-6420 AlignPass `control_begin_depth` | begin/end stack | inside a loop-owned `begin` | no (keyword pairs; needs a begin/end matching fact or ③) |
| P:6476-6526 AlignPass | pd/bd/brd | first top-level assignment op | yes: `enclosing_open == tokens[line first].enclosing_open` |
| P:6550-6566 AlignPass | ident_bd/pd/brd | top-level identifiers before `=` | yes (same) |
| P:6812-6830 AlignPass `previous_port_declarator_name` (backward) | local_pd/brd | last top-level name | yes |
| P:6851-6862, 6871-6878 AlignPass `parse_non_ansi_port_line` | pd/bd/brd, bd | top-level `;`, first top-level `,` | yes |
| P:7084-7092 AlignPass | bd2 | next top-level `,` | yes |
| P:7285-7298 AlignPass (backward) | pd/bd/brd | top-level name in a port item | yes |
| P:1269-1285 `var_decl_semicolon` | pd/bd/brd | top-level `;` and `=` | yes |
| P:1290-1311 `previous_decl_name` (backward) | local_pd/brd | last top-level name | yes |
| P:1317-1330 `first_top_level_delim` | bd/pd/brd | first top-level `,` | yes |
| P:1419-1432 `is_var_decl_line` | pd/bd/brd | top-level assignment / select | yes |
| P:2084-2119 `top_level_list_items` | pd/bd/brd | list items | yes: `enclosing_open == open` (directive case unchanged) |
| P:2450-2462 `continues_from_prev` | depth | statement-level `:`/`;`/`?` after a comma | yes (forward to `matching_token`) — whole function goes to ③ |
| P:5952-5960, 5967-5978 `extend_over_conditional_branches` | depth, nest | `` `ifdef `` nesting | no (directives, not brackets) |
| P:7960-7967 spacing_gap (walk, no counter) | — | innermost `[` | yes: walk `enclosing_open` chain |

Caveat for "yes": the loops ignore unmatched closers (`pd > 0` guard); `enclosing_open` past an unmatched close is npos (T:236), so a line that starts inside an unclosed group compares differently. Comparing `paren_depth/bracket_depth/brace_depth` equality to the line's first token is the drop-in that matches today's recovery.

## F. Suggested migration order (each chunk leaves tests green)

| # | Chunk | Introduces | Migrates | Risk | Lines touched (est.) |
|---|---|---|---|---|---|
| 1 | `keyword_traits(TK)` table | constexpr table: opens, closes(+what), control(header), single-stmt, item-start, design-unit open/close, decl-scope, sync level, assertion, procedural; one bit per today's set so membership is preserved exactly | P:64-170, 835, 872-911, 6085-6122, inline lists P:3082, 3172, 4043/4074, 6403, 744, 4320, 4808, 2737; lexer X:993-1078 | none (pure refactor); a follow-up commit per real bug in C (item boundary missing endcase/join, decl-scope missing checker/config/primitive, sync missing final/program), each with a test | ~300 |
| 2 | BracketKind from facts that exist | `BracketKind bracket` on both partners; filled at the end of SyntaxPass from `opens_struct_body`, `opens_brace_block`, `is_replication_brace`, `is_repetition_bracket`, `starts_argument_list`, `starts_parameter_list`, `starts_port_list`, `opens_subroutine_formals`, `'{`→Pattern, rest Concat/Grouping/Dimension | `is_struct_or_union_body_brace` 13 + 1, `is_expression_brace` 3, `is_statement_block_list`, `is_function_task_declaration_open` 2, brace part of `closes_indent_scope_at`, direct field reads (~35); delete the booleans + dead `ends_argument_list` | low | ~250 |
| 3 | TokenRole from facts that exist + macro-independent roles | `TokenRole role`; colon roles from the 7 `is_*_colon` booleans (+TernaryColon/RangeColon); `SamplingEvent`, `NamedItemDot`, `StreamOperator`, `DelayHash`/`ParameterHash`, `EventControl`; BracketKind `EventList`, `ControlHeader`, `Strength`, `Stream`, `Repetition` scope; `;` roles | spacing_gap P:8273-8488 (~30), `dot_keeps_space_after`, `is_covergroup_event_at`/`is_named_clocking_event_at` 6, `closes_control_header` 3 consumer calls, `closes_strength`, `is_stream_operator_at` 3, WrapPass P:4797-4814, 5868, AlignPass P:6399 | low-medium | ~350 |
| 4 | Keyword roles | `ForkBlock`, `Process`, `PropertyOperator`, `Prototype`, `DesignUnitOpen`, `DoWhileWhile`, `IntraAssignRepeat`, `ScopeOpen`/`ScopeClose` (read the frozen fields) | `is_fork_block_open` 5, `is_procedural_block_at` 3, `is_property_operator_keyword` 6, `opens/closes_indent_scope_at` 4 (IndentPass P:6215/6274, controlled_body_extents P:6012, spacing_gap P:8180); delete `is_prototype`, `opens_design_unit`, `ends_do_while`, `is_intra_assignment_repeat` booleans | low | ~200 |
| 5 | Macro roles to the fact stage (fixes D) | `[format.macros]` lookup before SyntaxPass (immutable macro role per token); `ends_do_while` reads it | MacroPass P:4601-4640 split; P:3930 path; MacroMetadata loses config-derived fields | medium (merged-stream re-run output may change; check `[conditional]`/branch tests) | ~150 |
| 6 | Roles that need statement ends | `NonblockingAssign`/`LessEqual`, `UnaryOperator`/`BinaryOperator` (incl. `++/--` prefix/postfix), `InstancePorts`, `GateTerminals`, `InstanceParams`, `ModportPorts`, `NamedConnection`, `EnumBody`, constraint/dist/bins braces, `SubroutineFormals` for sequence/property/let/covergroup/checker | `is_relational_less_equal` 3, `in_prefix_position` 3, `is_instance_port_open` 6, `is_gate_terminal_open` 4, `is_instance_parameter_open`, `is_instance_connection_open`, `is_class_header_parameter_list`, `is_multiline_brace_construct` 2, WrapPass dispatch P:5360-5510, spacing_gap P:8042-8160, LineGeometry P:1977 | medium-high: needs a SyntaxPass statement-start context (`follows_module_item_boundary` is ITEM) — needs chunk 5, or keep MacroPass's `ends_statement` and accept `may_end_macro_statement` as the fact-stage proxy | ~450 |
| 7 | Depth loops + guard | layout helpers renamed (`prev_on_line()`/`next_in_item()`); depth loops in E use depth equality / `enclosing_open`; invariant test listing consumer free functions and retired predicates | E rows marked "yes" (~15 loops); the 66 LAYOUT calls renamed; 61 ITEM calls whitelisted until ③ | low | ~300 |
