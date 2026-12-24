# A. One alignment engine (audit rank 3)

Status: draft for owner approval. Base: origin/main d63b323. Read with
.claude/skills/formatter-alignment-rules (delimiters aligned, no extra gap
before `,`/`;`, adaptive = max(min, own), min widths honoured, 0 = no minimum
only, fixed sections, alignment never breaks a line).

## Why

clang WhitespaceManager: one AlignTokens(Style, Matches, Changes); groups,
columns, shifting in the engine; aligners are matchers. lazyverilog
AlignPass::run() is ~1,380 lines (4742-6121); six aligners each rebuild lines,
re-parse, exclude, compute columns their own way.

## Current state (formatter_passes.hpp)

Shared: line_starts() 4718-4728; push_line/Line 4816-4957; yield_line()/
yielded_ 4733-4740, 6200; align_runs 4752-4765; AlignField 572-579;
snap_to_grid 554, option_width 559, empty_or_gap 566, rendered_width 617,
escaped_name_gap 647; give-way lines_to_give_way() formatter_renderer.hpp:200-304,
run_finish_passes() loop 327-344; shift_column_anchored_lines() 6135-6198.

| Aligner | Code | Rows | Own exclusions / parsing |
|---|---|---|---|
| statement | push_line 4816-4942, group loop 4959-5008, inside_control_begin 4794-4815 | rebuilt lines | 9 exclusions (DeclarationStart/port dir/param in parens 4829-4837, loop begin body 4838, continuation 4842, import/export 4846, in parens 4854, enum member 4859-4864, verbatim before op 4918, LabelColon 4935, yields 4822); prefixes assign 4867-4881, case label 4884-4897; op scan 4899-4916 |
| var_declaration | 5015-5134 + helpers 654-947 | rebuilt lines | own declaration walks (dup of parser); attribute pushed rows 5046-5084; continued rows |
| port non-ANSI | NonAnsiPortDecl/parse_non_ansi_port_line 5155-5410 | rebuilt lines | direction depth 0, not clocking; 5 sections; later declarators relative 5383-5406 |
| port ANSI | 5412-5448 and align_declaration_items 5465-5838 | ModulePorts items + shares_row 5454-5463 | struct body, spans lines, `.x(...)`, undirected/interface, MacroItemEnd; TWO writers (5412-5448 then 5649-5836); s5 = 0 turns off comma alignment (5808, 5813, 5824) |
| instance | 5846-5960 | InstancePorts/InstanceParams | `.name(`; comment/comma shift 5877-5915; multiline |
| enum | 5970-6067 | EnumBody | `=` scan, has_values, multiline, tab_align comma 6043-6049, last trailing comment at comma + 2 |
| modport | 6069-6118 | ModportBody | multiline prototypes, shared rows; direction shared, non-adaptive |

## Design

Row = one rendered line, owned by at most one aligner, owner from facts:
item rows (starts_item, item_kind Statement/Declaration + anchor role) or list
rows (element of a broken list by list_kind; elements sharing a line = one
row). Row has a lead (unpadded text before first cell: indent offset,
`assign `, case label, attribute, leading comment or `,`) and cells.
Cell = anchor token by role; field = rendered width from previous anchor; may
be absent (fixed_section) or excluded (multiline value, continued initializer,
pushed attribute row).
Group = consecutive rows, same owner, same scope (list opener; or item_parent
+ base indent, after C block_level); broken by ownerless row, directive line,
yielded row, per spec comment line (A2); blank lines break nothing.

```cpp
struct CellSpec { TokenRole anchor; int min_width; bool adaptive; int gap;
                  bool fixed_section; bool delimiter; bool snap; };
struct AlignerSpec { std::vector<CellSpec> cells; bool across_comment_lines; bool single_row_min; };
```

Per group per cell AlignField{min,adaptive}.add(field); preferred boundary =
previous + width (+gap); row target = max(preferred, own text end + gap);
option_width snaps; writes align.enabled/target_column; yields and give-way
unchanged; shift_column_anchored_lines post-step.

Specs:
- statement: Statement items with assignment-role anchor (not RelationalLessEqual); lead = assign / case label; one LHS cell (lhs_min_width, gap = spacing before op); single_row_min; exclusions become ownership facts; LabelColon group break; loop-begin rule via item_parent (A3).
- var_declaration: type | packed (PackedDimensionOpen) | name (new DeclaratorName) | `=` (new InitializerAssign) | `;` delimiter; sections 1-4 from section*_min_width; parser declares_variable() writes roles once.
- port: direction | type | packed | name | unpacked (TrailingDimensionOpen) | `,`/`;`. Non-ANSI rows = Declaration items led by direction at depth 0 outside clocking; later declarators relative. ANSI = ModulePorts elements; undirected rows' lead covers cells 1-3.
- instance: `.`..`(` (instance_*_name_width, +2) | `(`..`)` (*_between_paren_width) | `)`; lead includes leading comment/comma.
- enum: name | `=` | value | `,`; last member trailing comment at delimiter + 2 (virtual delimiter, shared with ANSI ports); tab_align comma via snap.
- modport: direction (shared, non-adaptive) | signal | `,`.

Delimiter rule: widest field end, no extra gap; after value column on value
rows; adaptive per row max(min, own); 0 only "no minimum" (s5 = 0 special case goes, A1).

## Mapping

line_starts/push_line/Line → row builder; inside_control_begin → item_parent
filter (A3); statement loop → engine + spec; 654-947 helpers → parser roles +
var spec + attribute lead; var loop 5015-5134 → engine; NonAnsiPortDecl → port
spec; 5412-5448 → deleted; shares_row/align_declaration_items → row builder +
port spec; instance/enum/modport loops → specs; primitives kept/moved;
shift_column_anchored_lines, lines_to_give_way, give-way loop kept.

## Deleted / added

~1,800 out, ~900 in (new formatter_align.hpp + parser roles).

## Risks

Refactor first: zero drift per migration task. Exceptions only with owner
approval, separate commits: A1, A2, A3, second ANSI writer removal (struct-body
and spanning ports lose columns; check "a port whose type is a struct body is
written as it is"). align-miss: no target a row overruns. Performance inside
[scaling].

## Verification

[invariants] align-miss/align-loose/align-past-limit/matrix/contracts;
[align-oracle]; [cst-oracle] for DeclaratorName/InitializerAssign; drift per
task (format_corpus_sweep.py --baseline, default/all_align/adaptive-all/limit
60): zero; mutants; changed expectations listed in PR body.

## Tasks

1. Engine core in formatter_align.hpp with unit tests, not wired.
2. Parser roles DeclaratorName/InitializerAssign; [cst-oracle]; resolve classify_named() vs declares_variable().
3. modport → spec. 4. enum → spec. 5. instance → spec. 6. statement → spec (A3).
7. var_declaration → spec; delete 654-947. 8. port non-ANSI. 9. port ANSI; delete second writer.
10. Guard (no kind_is/prev_code in AlignPass); docs; owner-approved A1/A2 as separate commits.

## Owner questions

A1 s5 = 0 commas; A2 group boundaries; A3 loop begin bodies.
