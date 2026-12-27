# Part A: where today's aligners disagree

**Owner, 2026-12-27: "추천대로".** Every point below is decided as its "Rule" says. Point 4: fixed sections for all. Point 6: keep both.
Point 9: the alternative (the comment follows the column only while the field is padded). Point 14: the code follows the docs.
**Points 3 and 7 are replaced (owner, 2026-12-27):** with `tab_align` every section's column stands on the grid, whoever decides it (group, minimum, the row's own text under `align_adaptive`), also for a row alone, and the `,` `;` `)` that end a section too.
Point 19: F+W. A2 is DROPPED (owner, 2026-12-27): a comment line and a directive end a group
of statements only; blank lines end nothing. New: a directive no longer ends a group of declarations. A format-off region (point 10) counts
as a comment line.

Each point is an option of the engine that exists only because two aligners do different things today. The refactor keeps
all of them. Outputs are main's (tab width 4, minimums 0 unless said). "Rule" is the one I would keep.

"Decided" means the owner's rule already says it (skill `formatter-alignment-rules` or the design file).

## 1. Text before the row (`RowLead`, `pushed_off`)

```systemverilog
a       = 1;                          // statement: the label counts, every row moves
lbl: cc = 2;

(* keep *) logic     a ;              // variable: the attribute counts for nothing;
my_long_type_t [3:0] bb;              //   the row uses the shared columns it can reach

.A    (1),                            // parameter override: the row keeps its own columns,
/* dd */ .BBBB (2),                   //   moved right by the comment

A     = 1,                            // enum, modport: the comment is not measured at all
/* c */ BBBBB = 2,

input  logic a      ,                 // ANSI port: as the variable, but a row that is pushed off
/* c */ output logic bbbbbb,          //   the columns still widens them
```

- Docs/skill: a label and `assign ` count (decided). An attribute is no part of the declaration, and a row it pushes past
  the name column widens nothing but the type column (decided). Nothing is said about a comment.
- **Rule**: two kinds of text. A label or `assign ` belongs to the statement and counts. An attribute or a comment does
  not, and follows the attribute rule in every aligner.
- Goes: `RowLead::Shifts`, `pushed_off` as an option (it holds for every aligner). Changes: rows led by a comment in
  parameter overrides, enum, modport and ports; ports with an attribute.

## 2. The blank before an absent `=` or `[` (`GapRoom`)

```systemverilog
int aaaa    ;                         // variable: every row has the blank once one row has `=`
int b    = 1;

AAAA    ,                             // enum: the same, but only while a value has a width in reach;
B    = 1                              //   adaptive: `AAAAA,`

input logic aaaa   ,                  // port: only the rows with a `[` count the blank,
input logic b   [2]                   //   so `[` can stand right after the widest name
```

- Docs/skill: `var_declaration` documents its rule ("the `=` column leaves one space after the widest names, even when
  those names have no initializer"). A line with no value attaches its delimiter when adaptive (decided).
- **Rule**: the documented one for all: once a row of the group has the anchor, every row leaves the blank; an adaptive
  row without the anchor does not. Ports get `b    [2]`, one column more.
- Goes: `GapRoom`. Also mends findings 3 (`int a  ;` beside a broken initializer), if a broken field is no reason for a column.

## 3. `tab_align` (`GridSnap`)

```systemverilog
input   logic   bbbbb   [33]          // port: every column on the grid, but the dimension's own width is not

A       = 1    ,                      // enum: the column AFTER the comma is on the grid, not the comma
BB      = 2

.a  (x  ),                            // adaptive: instance and enum `=` snap each row's own column,
input   a,                            //   modport leaves the `,` at its text
```

- Docs: "alignment column widths are rounded up to the next multiple of `indent_size`". No exception is named.
- `align_enums()` decides two more things for this layout: with `tab_align` the blank before `=` counts as 1 even with
  `assignment_operator_spacing = "none"`, and `end_room` leaves up to `indent_size - 2` columns before the `,`. Both go with
  the rule.
- **Rule**: the shared width and the minimum go on the grid, in every aligner. A width one row's own text decides does not:
  it lines up with nothing, and a delimiter must stay at its text (`input   a,`, decided).
- Goes: `GridSnap`, `end_room`. Changes with `tab_align` only: enum commas; ports with an unpacked dimension; adaptive
  statement, instance, enum and variable rows past their minimum.

## 4. An adaptive row past its minimum (`fixed_sections`)

Minimums 6, `align_adaptive = true`:

```systemverilog
input logic       a      ,            // port, variable: only the columns the text runs into move;
input long_type_t b                   //   the next one is back in its place

.a    (x     ),                       // instance, enum: everything after it moves by the same amount
.long_name (y     ),
```

- Docs: "a section wider than its minimum widens only its own line" (port); the instance example shows the second form;
  the skill's "fixed sections" speaks of declarations.
- **Rule**: fixed sections for all. The columns after a long field then still line up with the rows beside it. It changes the
  documented instance example: `.very_long_text (          ),` becomes `.very_long_text (),`.
- This is the least certain one: with large minimums the difference is easy to see, and the documentation shows today's form.

## 5. An ANSI list with no direction

```systemverilog
module n(/* ... */                    // section1_min_width = 0, section3 = 5:
  my_t  x                             // one blank too many (finding 8); expected `my_t x`
```

- Docs/skill: `0` means only "no minimum" (decided).
- **Rule**: no direction in the group, no column for it. Goes: the 1 column the row builder adds.

## 6. The minimum and the blank

`tab_align`, all minimums 4:

```systemverilog
.a  (x      ),                        // instance: the blank is part of the 4
a       = 1;                          // statement, enum name: it comes on top, 4 + 1, so 8 on the grid
```

- Docs: `lhs_min_width` is the "width of the left-hand side field"; its example (`lhs_min_width = 6`: `a      = 1;`, 6 + 1)
  shows the blank on top. For ports and instances it is counted in.
- **Rule**: keep both. They are documented widths users have set; a change moves every such file. No engine option hangs on it.

## 7. One row alone (`min_rows`)

`tab_align`, minimums 0:

```systemverilog
int a   = 1 ;                         // variable, instance, enum: on the grid
a = 1;                                // statement: left alone
```

- Docs: "consecutive assignment lines" for statements only.
- **Rule**: a row alone is a group of one, for all. Seen with `tab_align` only. Goes: `min_rows`.
- Review of A2: since groups end at blank lines, many more statements are alone, so the rule shows more (443 lines in 152 corpus files with `tab_align`).

- **Not built (2026-12-27).** Tried: with `tab_align` 800 of 1376 corpus files change and 9378 single statements gain blanks that line
  up with nothing: `shuffle_result  = operand_a_i;`, `assign SHUFFLE_MASK_NOT[i]  = ...`. That is common code made worse.
  The other way round (a row alone is left alone in every aligner) is one rule too; also `tab_align` only. To decide.

## 8. Several names on a row (`tail`)

```systemverilog
input logic a, bbb ,                  // ANSI port, variable: all names are one field

input  logic a  , bbb;                // non-ANSI port: each name has a column of its own
output logic cc ;
```

- Docs: "the names of one declaration share the name section" (variable). Nothing for ports.
- **Rule**: the documented one for all. Goes: `tail`.

## 9. The last element's trailing comment (`trailing`)

```systemverilog
input logic a  , // a                 // ANSI port, enum: the comment stands where it would after a `,`
input logic bb   // b

.a  (x ), // a                        // instance, modport: it follows the text
.bb (yy) // b
```

- **Rule**: ports' and enum's, for all. No option goes; instance and modport hand over the comment, too.
- Seen with A1: with `align_adaptive = true` and no minimum nothing lines up, and the rule only adds a blank:
  `input logic pop_i  // pop head` (62 corpus files with `section5_min_width = 0`; enum members do it today). Alternative: the comment
  follows the column only while the field is padded, so an adaptive row past its minimum keeps one blank.

## 10. What ends a group (`ends_at`)

```systemverilog
input logic a      ,                  // lists, variable: a comment line ends nothing
// comment
input logic bbbbbb

a = 1;                                // statement, non-ANSI port: it does
// comment
bbbbbb = 2;
```

- Decided (A2, conditional directives): a comment line, a blank line and a directive end a group, in every aligner.
- Two cases nobody has decided:
  - **The later lines of a broken row** (`c = x +` / `y;`): end a group of statements, not of variables. Rule: they end it, for
    all; the rows are no neighbours.
  - **A `verilog_format: off` region**: ends nothing today, `a      = 1;` / region / `bbbbbb = 2;` line up across it. Rule: it
    ends a group, as a comment line does (its markers are comment lines).

## 11. Which token is a name (role `DeclaratorName`)

```systemverilog
logic a `SUFFIX, b;                   // the macro after `a` stands in the name column
logic   a, b `ATTR;                   // the first word does
```

- The role follows today's columns: the last word before the first delimiter, but the first word of a later name.
- **Rule**: the first word that can be a name after the type, for both. A macro after it is text of the name field. The
  parser cannot know what `` `SUFFIX`` is, but I expect this form to be the common one (`` logic a `KEEP; ``).

## 12. A modport element with no direction

```systemverilog
input  a  , // x
c, // y                               // no column of its own, not even the `,`
output ddd
```

- Skill: with `align_adaptive = false` the `,` of every line in a group share one column (decided). This one does not.
- **Rule**: the whole element is one field over the direction and signal columns, as an interface port's type is over direction,
  type and dimension (`span`, which the engine has): `c         , // y`. Its `,` then stands with the others.

## 13. An escaped name in an enum

```systemverilog
\esc ,                                // no member has a value: the blank that ends the name counts in the column
bbbb ,

\esc      ,                           // one has: it does not count
bbbb = 1,
```

- Every other delimiter column counts it (`escaped_name_gap()`).
- **Rule**: count it always. Goes: `has_values` in `align_enums()`. Changes only enums whose widest name is escaped.

## 14. A port's default value

```systemverilog
output reg q = 1 ,                    // today, both kinds of port: the default is text of the name field (section 4)
output reg abc   ,

output reg q   = 1,                   // the docs: section 5 is "Trailing (unpacked dimensions, `= default`, etc.)"
output reg abc    ,
```

- After an unpacked dimension the default counts in no column: `m [2] = '{0, 1},`.
- Docs (`options.md`, `[format.port_declaration]`) and code disagree, for ANSI and non-ANSI ports alike. The skill says nothing.
- **Rule**: the docs' one. It is what `var_declaration` does with an initializer, and a long default then no longer moves the
  other names' delimiters away from the name column. It changes every port with a default; else correct the sentence.

## 15. A comment over several lines between a header port's type and its name

```systemverilog
my_t /* a                                         // today, no direction: the last line widens the group
                               long last line */ a,
my_t                                           cccc,

input my_t /* a                                   // today, a direction: it does not
                               long last line */ a,
input my_t cccc,
```

- A comment over lines right before a port (`/* a` / `b */ input x`) moves its own row only.
- **Rule**: the last line moves its own row only and widens no group, in both kinds of port. One comment must not push out every
  port of the list. A comment on one line stays part of the type's width in both. Changes only such a port with no direction.

16. `breaks_within()` counts a format-off region as lines of its own. Main left it out for connections only; fixed there first (e1cc73c).
17. The comment after an element without a `,` is that element's own, for header ports as for enum members (main: fix/last-port-comment). One rule in `comment_without_comma()`.
18. A bare macro as a header port's name, at the end of its line before a directive, has the macro's role and no DeclaratorName: the port is left as written (accepted).
19. (Open.) Which line leaves a group whose columns push lines past the limit.
   The give-way PR (fix/give-way-engine) keeps "the widest line past the limit leaves". The engine settles each group to its end,
   so there are no rounds and no bound any more, and the old question 19b (what happens after 16 rounds) is gone.

   1376 corpus files, fixed widths (`align_adaptive = false`). "Kept" is the number of lines that still
   hold a column at the end. With `align_adaptive = true` every choice keeps the same lines.

   | Which line leaves | limit 60, minimum widths | limit 80, minimum widths | limit 100, minimum widths | limit 60, minimums 0 |
   |---|---|---|---|---|
   | lines before alignment gives way | 93116 | 70670 | 45273 | 52556 |
   | main today (old groups, widest) | 65381 | 64880 | 43282 | 48596 |
   | **W** widest text (the PR) | 65692 | 66684 | 44522 | 50293 |
   | **C** the line whose cells set the most column width | 65701 | 66946 | 44532 | 50405 |
   | **P** (*) widest line, padding included | 65700 | 66665 | 44519 | 50232 |
   | **L** (*) the line with the least padding | 65661 | 66666 | 44519 | 50297 |
   | **A** (*) all lines past the limit at once | 63277 | 57433 | 40524 | 42165 |
   | **F+W** lines that would not fit even in a group of their own leave first, all at once; then W | 65700 | 66955 | 44529 | 50293 |
   | **F+C** the same first step; then C | 65713 | 67035 | 44543 | 50405 |

   Files that keep fewer lines than main, over the four settings: W 7, C 11, P 11, L 24, F+W 4, F+C 8; A 818.
   (*) Measured with the old bound of 16 rounds; the others with the engine.
   Lines past the limit in the output: 4649 / 732 / 138 / 2981 for main, W, C, P, L, F+W and F+C alike (not counted for A). They are too long without padding.

   Examples (variables, `column_limit = 30`, all minimum widths 0 unless said). W against C:

```systemverilog
  // W                              // C
  much_longer_type_t bb;            much_longer_type_t bb;
  much_longer_type_t a;             much_longer_type_t a ;
  logic [7:0] count;                logic [7:0] count;
```
   F+W, with `section1_min_width = 16` (`a_longer_name` cannot fit behind a 16 wide type, so it has to leave in any order):
```systemverilog
  // W                              // F+W
  logic a_longer_name;              logic a_longer_name;
  bus_t           a;                bus_t              a;
  much_longer_type_t a;             much_longer_type_t a;
```
   C is worse here (`section1_min_width = 16`):
```systemverilog
  // W                              // C
  bus_t a_longer_name;              bus_t a_longer_name;
  logic           [7:0] bb;         logic [7:0] bb;
  logic a_longer_name;              logic a_longer_name;
```
   A loses lines that fit once one line has left:
```systemverilog
  // W                              // A
  logic              [7:0] a;       logic [7:0] a;
  much_longer_type_t       b;       much_longer_type_t b;
  logic quite_a_long_name;          logic quite_a_long_name;
  bus_t valid_signal;               bus_t valid_signal;
```
   P and L: a search over 6000 small groups found none where the text shows a difference from W in lines kept, only longer files do.
   Both keep fewer lines than C at every setting.

   Large groups, limit 60, random declarations (kept lines):

   | Group | main | W (the PR) and F+W | C and F+C |
   |---|---|---|---|
   | 2000 header ports (3 texts) | 4057 | 4590 | 4604 |
   | 300 variables (12 texts) | 2473 | 2680 | 2775 |
   | 2000 variables (3 texts) | 4126 | 4450 | 4660 |
   | 10000 variables | 6855 | 7381 | not measured |
   | 2000 connections (3 texts) | 4920 | 5586 | 5713 |
   | 4000 variables, types growing and names shrinking evenly, a comment every 5 | 3200 | 1333 | 1333 |

   In the last, built text main keeps more by luck: the comments cut its groups small. No choice above gets there.

   Recommendation: F+W. It keeps as many lines as W or more at every setting (286 more in all) and has the fewest files worse than
   main. In the engine it is one test per row before the others. F+C keeps 219 more than F+W, but 8 files fewer than main against 4,
   it is harder to explain, and it needs a design of its own: which line sets the width changes with every split. (The measured
   version is quadratic.)
20. An enum that starts with a macro line and a directive: the last member's comment is measured from the member's own indent (two blanks), not the macro's (one blank). Accepted in the refactor and named in its PR text.
