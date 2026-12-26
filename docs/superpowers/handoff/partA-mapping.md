# Part A, task 1: the six aligners on one model

Base main 1ec2601, engine `src/features/formatter_align.hpp`. Code is named, not numbered.
**The mapping was run, not only written**: `S/partA/shadow.py` replaces every column computation of `AlignPass` by
specs + rows + the engine (apply it to task 1's `formatter_passes.hpp`; `S/partA/passes.shadow` is the result). That
file is the starting point of tasks 3-9. It keeps today's readers (`read_var_decl_line()`, `parse_non_ansi_port_line()`,
the ANSI `Decl` loop, ...) and the second ANSI writer; those are what the tasks still have to turn into facts.

The numbers of the shadow build are at the end.

## Model

- **Row**: `indent`, `lead` (columns before the first field, may be negative after a multi-line comment), `scope` (list
  opener), `before` (what stands between it and the row above, `RowBreak` bits), `yields`, `cells`, `tail`, `trailing`.
- **Cell** = field + the anchor AFTER it. `width` (text), `rest` (rendered text before the next anchor that widens
  nothing), `anchor`, `gap` (own blank before the anchor), `span`, `counted` (false: the field goes on past the line).
- **CellSpec**: `min_width` (blank counted), `gap`, `adaptive`, `room`, `snap`, `end_room`.
- **AlignerSpec**: `cells`, `ends_at`, `lead`, `fixed_sections`, `grid`, `pushed_off`, `stretch`, `tail`, `min_rows`.
- Columns are measured from the first row's indent. No token is read; anchor roles are the row builder's (tasks 3-9),
  so `CellSpec` has no `TokenRole` field (the draft had one): there would be no reader for it yet.

## Per aligner

| | statement | var | port non-ANSI | port ANSI | instance | enum | modport |
|---|---|---|---|---|---|---|---|
| rows | lines with a top-level assignment op | lines with DeclarationStart | lines led by a direction, depth 0, not clocking | elements of ModulePorts; names sharing a row are one row | `.name(...)` elements | elements of EnumBody | elements of ModportBody with a 2nd token |
| cells | LHS \| op | type \| `[` / `[..]` \| name / name \| `=` / `= init` \| `;` | dir \| type / type \| `[` / `[..]` \| name / name \| `[` / `[..]` \| `,;` | same as non-ANSI | `.name` \| `(` / `( sig` \| `)` | name \| `=` / `= value` \| `,` | dir \| name / name \| `,` |
| lead | Counts: label, `assign ` | Pushes: attribute | none (0) | Pushes: `/* c */` | Shifts: `/* c */`; a leading `,` is part of the field | not measured (acts as Pushes 0) | not measured |
| adaptive columns | own | fixed sections | fixed sections | fixed sections | own fields add up | own fields add up | direction never adaptive |
| group ends | comment, directive, foreign, continuation, indent | directive, foreign, indent | all but blank line | nothing in the list | nothing in the list | nothing in the list | nothing in the list |
| min blank (`gap`) | op_gap | 1, 1, 0 (own), 0 | 1,1,1,1,0 | 1,1,1,1,0 | 1, 0 | eq_gap (tab: 1), 0 | 1, 0 |
| `room` | Own | name: Group | Own | Own | Own | name: Filled | Own |
| `snap` | Own | type, dim: Own; name, init: Shared | Shared; dim: Minimum | same | Own | name: Own; value: End | Shared |
| extra | min_rows 2 when min is 0 | pushed_off = name | tail = name | stretch = type; trailing comment | | trailing comment | |

Every aligner: a row that gives way leaves and splits the group (`yields`).

Exclusions, and the fact that should own them:

- statement: DeclarationStart line, port direction, `parameter/localparam/type` in parens, loop-owned `begin` body,
  `wrap.continuation`, `import/export`, starts inside parens (not at a `)`), element of an EnumBody, verbatim text before
  the op, RelationalLessEqual, `macro.suppress_alignment`, gives way. **Ownership must ask DeclarationStart, not
  `item_kind`**: an item led by a macro type (`` `T x; ``) is a DeclarationStart whose item_kind is Statement, because a
  macro's expansion is unknown (changing that would change where a macro ends its item).
- var: a line that starts with a comment (`/* c */ logic a;`) is read as a comment line; `continued` = broken initializer.
- ANSI: left out but ending no group: a struct body, an element over several lines, an element with no name; an element
  after a MacroItemEnd row starts after it.
- instance: `.*`, `.name` alone, positional. modport: one-token elements; broken prototypes and names sharing a row keep
  the direction column only. enum: a broken value keeps the name column only.
- A row is not always the whole line: the first element of a hanging `#(` list stands on the opener's line, so its
  indent is its own token's, not the line's.

Anchors that have no role today: enum `=`, modport name, instance `.name` `(`/`)` (reachable from the bracket kinds),
port type/dimension/name (DeclaratorName, PackedDimensionOpen and TrailingDimensionOpen cover declarations with
DeclarationStart, which ports are not). Tasks 8-9 have to extend those roles to ports in the item parser.

## Where today's aligners disagree

Each is one option of the spec. Removing the disagreement removes the option.

1. **Group ends.** statement/non-ANSI: any other line; var: goes past comment lines; the four list aligners: past
   comments, directives and elements they leave out. A2 (comment + blank line + directive) makes it one mask.
2. **A broken statement.** The later lines of `s.b = x +` / `yyy;` end a statement group; a broken declaration's do not
   end a var group. A2 does not say which.
3. **Format-off region.** Ends no statement, var or non-ANSI group (`a = 1;` / region / `bbbb = 2;` align together).
   Nothing in the spec says so; there is no RowBreak bit for it yet.
4. **Lead**, three meanings: Counts (statement), Shifts (instance comment), Pushes (var attribute, ANSI comment). The spec
   file says "its width counts in the row's extent" for labels only. An ANSI leading comment widens the group for a port
   with no direction (its type field starts at the comment) and not for one with a direction; enum and modport do not
   measure theirs, so `/* c */ BB = 1` stands off the column.
5. **A row pushed off by its lead** stops widening the group in var (`pushed_off`), not in ports.
6. **Adaptive.** Fixed sections stand at the minimums and recover after an overrun (var, port); enum and instance add up
   the row's own fields. Only visible when a field is past a non-zero minimum.
7. **Room for the blank before an absent anchor** (`GapRoom`): var, every row once one has `=`, also when the only `=`
   row's initializer is broken, which leaves a blank before `;`; enum, only while there is a value column; port, only
   rows with the dimension.
8. **tab_align** (`GridSnap`), four rules: enum alone puts the column AFTER the comma on the grid, with one indent to
   spare; the unpacked dimension of a port is snapped only at its minimum; modport and a value-less enum member keep an
   adaptive delimiter off the grid; statement, instance, `=` of enum snap a row's own column. Enum also adds the blank
   after snapping the name minimum, so a minimum that is a multiple of indent_size gets one more indent.
9. **Minimum and blank.** statement and enum name: the blank comes on top of the minimum; all others: it is counted in.
   The spec builder adds it, so the engine knows one rule.
10. **A single row.** statement with `lhs_min_width = 0` leaves it alone; every other aligner places it (tab_align shows it).
11. **Several names on a row.** var and ANSI: all names are the name field. non-ANSI: each later name gets its own
    columns (`tail`). modport: no delimiter column. So `input a, bb;` differs from `input logic a, bb,`.
12. **Last element's trailing comment** at delimiter + 2: enum and ANSI ports, not instance or modport.
13. **ANSI with section5_min_width = 0** gives no delimiter column (A1); non-ANSI does.
14. **An ANSI group with no directed port** still reserves 1 column for a direction when not adaptive
    (`max(section1, widest_direction + 1)`): the shadow sets the minimum of cell 0 to at least 1. Task 9 needs that
    for zero drift; it is worth dropping in task 10.
15. **Default value.** ANSI: in the name field, or uncounted `rest` after a dimension. non-ANSI: its reader takes the last
    name before the `,`/`;`, which is in the default (findings, 2).

## Two writers for one column

- **ANSI ports**: the loop after the non-ANSI one ("Module ports only") writes type and first `[` of every direction-led
  row, then `align_declaration_items()` overwrites them, except where its own reading has no such anchor. Left over:
  - `[` in a default value or an explicit port's expression, `[` of a name sharing a row (findings, 1);
  - type and `[` of a port broken over lines (`input logic [` / `` `ifdef W ``), which the list aligner leaves out.
  Deleting it changes those shapes: task 10, not 9.
- **var over statement**: statement writes first, var clears and rewrites its lines. Since DeclarationStart lines are
  disabled in statement nothing is left over; the clearing loop can go with the second writer.
- **non-ANSI over var**: same clearing loop; `declares_variable()` turns away port directions, so it clears nothing.

## Known difference of the model

A list whose rows have different indents (seen only with a stray `` `else `` in a port list): the engine measures a row's text
from its own indent, today from the first row's. The last port's trailing comment then moves by one column.

## Numbers of the shadow build (final engine, before task 2)

- `S/corpus`, 1376 files, 13 configs of `S/partA/cfg` (all, adaptive, adaptive60, fixed60, zero, zeroad, tab, tabad, tabmin,
  tabminad, min, minad80, spnone): 0 refused, 0 not idempotent, 0 differ from base in each.
- Random configs on mutated text: 11000 runs, 8 differ; 5000 of them on corpus files, 0 differ. Six of the eight were
  printed and all six are the difference above; the other two were not looked at.
- The formatter tests passed on an earlier shadow build; not run again after the last engine edits.

## Escaped names (review of tasks 1 and 2; for tasks 8 and 9)

The random texts had no escaped name longer than one letter. With them the shadow build differs in ports only (39 of
11000). Two causes, and one shape not looked into:

- **The row builder's, task 9** (`section5_min_width = 0`: no delimiter column). The blank after `\esc+a ` was handed over
  as the delimiter's own blank (`RowCell::gap`), so it is lost where the row has no such anchor. The blank belongs to the
  name: the builder adds it to the name's `width`, in every row, whatever follows. The engine needs nothing new.
- **Main's, task 8** (non-ANSI, several names, a minimum or adaptive): `input logic \esc+aaaa , \b , c;`. Main counts the
  second name from where the `,` would stand without the blank, so its delimiter is one column short of the minimum;
  the engine counts from where the `,` stands. The engine is right. Zero drift would need main's mistake in the model:
  fix it on main first, or accept it as a named difference.
- Not looked into: a `,` after a comment of two lines after an escaped name (1 of 39).

## Task 3: the known difference, seen again

Two of 3000 random list texts differ (modport), both a list whose rows have different indents. Reduced, both are invalid in
every branch: a modport opened inside another one that is still open, across `` `else ``. Main measured the text from the first
row's indent, the engine from the row's own, so `, input z` is no longer padded for a list 11 columns further right.

## Tasks 4 and 5: what the random texts corrected

- **A row past its column keeps its own blank** (`RowCell::gap`, SpacingPass's), not the spec's `gap`, which is only what a
  field leaves on the columns. The engine used the larger of the two, so with `tab_align` and
  `assignment_operator_spacing = "none"` a member standing right of the columns got `A =1` for main's `A=1`, in valid code
  (a macro, a directive, a member). The builders of tasks 6 to 9 hand over `gap` where a row can be pushed.
- **A connection is an element that starts with `.`**, not one with `NamedItemDot`. The role misses the `.` after a macro that
  ends with its own comma and a directive (`` `PORTS `` / `` `ifdef X `` / `.b (y),`), again valid code. A regression test holds it.
- Left: an element whose name field is broken over lines, `` `M(1) `` / `CCCC = 3`, at another indent than the group's first
  row. Main measures the macro's line into the name field and pads the `=` too far; the engine two or more columns further.
  Neither is right (findings, 13).
