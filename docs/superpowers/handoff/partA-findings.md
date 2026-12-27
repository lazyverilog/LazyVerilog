# Part A: bugs of main 1ec2601 found on the way (not fixed)

Checked with `S/tools/fmt-partA-base`. "all min 0" = every `section*_min_width = 0`, `section5 = 1`. Widths of padding
depend on the minimums, so the shape is what counts in the outputs below.

1. **A blank before a subscript in an ANSI port** (second ANSI writer), `port_declaration.align`, all min 0:
   `input int a = P[3],` -> `input int a = P [3],`; `output .o(y[1])` -> `output .o(y [1])`. Expected: no blank.
   Seen with `align_adaptive = true`; without it only when the padded direction and type leave the leftover column right
   of the text (`input int a = P[3], input int bbbb`, not beside an `output`). Large minimums hide it too.
   The patch for it is ready (120b291, branch fix/ansi-second-writer), but the loop must not just go. It also places ports the
   list aligner gives no row (a single port after a macro line, for example): without it `output a [2]` becomes `a[2]` and
   `my_t [7:0]` becomes `my_t[7:0]`. The PR that removes it first needs a row in the engine (`align_header_ports()`) for those.
2. **A non-ANSI port's default value is read as its name**, `port_declaration.align`, all min 0:
   `output reg q = DEF; input logic v = K, w;` -> `output reg q =   DEF ;` / `input  logic v = K   , w   ;`.
   Expected: the name column at `q`, the default after it.
   Wider than that: the first `,` outside `[...]` ends the first declarator, so `= {a, b}`, `` `CAT(a, b) `` and
   `my_cls#(int, 3)::t x` are cut inside the group: `r = { a        , b};`. Valid code.
3. **`;` with an extra blank when the group's only initializer is broken**, `var_declaration.align`, column_limit 60:
   `int a;` / `int bb = f(<long>);` -> `int a  ;` / `int bb = f(`. Expected `int a ;` (widest name `bb`, no `=` column for `a`).
4. **An enum member after a macro and a comment line loses its indent** (not alignment):
   `enum { A, `` `E `` <newline> /* c */ BB = 3, C }` -> `BB` one level left of `A`. Expected: at the members' indent.
5. **enum / modport: a leading comment is not measured**: `enum { A, /* c */ BB = 1, CCC = 22 }` -> `A       ,`,
   `/* c */ BB = 1,`, `CCC = 22`: the row runs past the column. Expected: one of the lead rules, as other aligners have.
6. **Escaped names in an enum**, `enum_declaration.align`:
   - a value ending in an escaped name is not counted: `a = 1, bbbbbb = \zz , c = 2` -> `a      = 1  ,` /
     `bbbbbb = \zz ,`: the commas are one column apart. Expected: one column.
   - with `assignment_operator_spacing = "none"` the first valued member decides the gap of all:
     `bb = 2, \escaped = 1, c = 3` -> `bb      =2,` / `\escaped =1,` / `c       =3`. Expected: the `=` in one column.
7. **`interconnect ic;` is not lined up** with the declarations beside it: `declares_variable()` does not know the keyword
   (it splits the group too). Found by the new `[cst-oracle]` row, which leaves it out.
8. **An ANSI group with no directed port is one column too wide** (section1 = 0, section3 = 5): `my_t x` ->
   `my_t  x`. Expected `my_t x`.
9. Not a bug, to decide: a `verilog_format: off` region ends no group (mapping, 3).
10. **A short row gives way in place of the long one when a line without columns stands between them**: column_limit 60, all
    aligners on, minimums 0. ANSI ports `input my_long_package_name::my_long_type_t fu_data_i,` / `// comment` /
    `output logic res_o` -> `output logic res_o` with no columns. Without the comment -> `output      logic                   res_o`.
    Expected: the same with and without it. `lines_to_give_way()` takes a run of neighbouring lines past the limit for a group;
    the aligners' groups go past comments and broken rows. The engine knows its groups, so it can say which rows are one.

11. **Non-ANSI port, several names, the first one escaped**, a section minimum set with `align_adaptive`: the second name's
    delimiter is one column short of its minimum (mapping, "Escaped names"): all minimums 6, `input logic \esc+aaaa , \b , c;`
    -> `\b    , c      ;`. Expected `\b     , c      ;`, as wide as `c`'s field.
12. **`pushed_off` is measured twice, which is not always enough**, `var_declaration.align`, all min 0:
    `logic a;` / `(* aaaaaaaaaaaaaaaaaa *) logic [WWWWWWWWWWWWWWWWWWWWW:0] b;` / `(* aaaaaaaaaaaa *) logic c = 111111111111111111111111111;`
    -> `logic a                              ;`. Expected `logic a;`: both other lines are pushed off, but `c` only shows it
    once `b` widens nothing any more. The engine keeps it (zero drift).

Fixed before the refactor, on branches of their own: a modport element without a direction (`.      b(y)`), and the `=` in
a macro's arguments between enum members. The two never had a number here.

13. **An enum member after a macro on its own line, with no comma between them**, `enum_declaration.align`: the macro's width
    counts in the name field: `` enum { `M(1) `` / `CCCC = 3, B = 1 }` ->
    `CCCC   = 3,` / `B          = 1`: neither shares a column nor is tight. Expected: the field starts at `CCCC`, or has no width.
14. **The `,` column pushes a trailing comment past the limit and the line does not give way** (review of #359/#360; enum and
    modport aligners, column_limit 40): only the code's width is compared, not the `// t` after the `,`. Main does it too.
15. **`function` in a second prototype after one `import` has no `is_prototype` fact** (`import task t(), function int f()`),
    although slang says it is one. Seen on 7f07812, which does not touch that fact.

For the owner, after the refactor PR (goes with the questions of partA-decisions): the skill gives every row of a modport group
one `,` column, but a row without a direction (`c,`, `.b(y),`, since #359 `function int f(),`) has none. The engine could treat
the whole element as one field over the direction and signal columns.

11 and 13 are fixed on branches of their own (fix/nonansi-escaped-name, fix/enum-member-after-macro).

16. **The first element of a list, after a macro on a line of its own, is indented one level too deep** (any list; seen with
    finding 13): `` module m2(`M(1) `` / `input logic bbbb, input d);` -> `` `M(1) `` / `    input logic bbbb,` / `input d`. After a
    comma the same macro leaves the next element at the elements' indent. So the element is not aligned either: a port and
    a connection (`.a(b)`) there stay as they are spaced. Expected: as after a comma. The list's elements are split by commas and
    directives only (`top_level_list_items()`); a macro whose line break is kept would have to end one, in every list.

17. **A macro with an escaped name before a `(` is refused** (`` assign x = `\esc+a (a); ``; the file is left unchanged, nothing is
    lost). Main does it too. Since #359 also in a modport list, where padding had hidden it.
18. **A member after a macro line and a comment line stands one level too far left** (enum; `` `MEMBERS(1, 2) // t `` / `// own` /
    `D[2] = 4,`). Main does it too. Same root as finding 16: list elements split only at commas, so a macro on its own line and
    the element below it are one element. Splitting them there would make the scan for the member's own line (#363) unnecessary.

## 19. A declaration in a nested block after an unclosed `(` joins the outer group (invalid text, mended by task 7)

```systemverilog
(* k *) int h = f(x, // z
initial begin int a; automatic logic [2:0] bb = 1; end
```

Main aligns `int a` with `int h`, a group at another indent, and not with `bb` beside it. The engine ends a group where the
indent changes, so `a` and `bb` share their columns. Valid text cannot have this.

## 20. A declaration's `,` followed by another statement (invalid text, differs since task 7)

`my_t x, assign #3 yyy = a;` -- main takes the `=` for the declaration's and aligns it. The parser gives it no
InitializerAssign: what follows the `,` is no declarator. So the `;` stands where it does for `my_t x;`.

## 21. A macro call as a header port's name is measured by the macro's name only

```systemverilog
input logic `CAT(q, _r)[2],     // align_adaptive = false, all minimums 0
input logic [1:0] s [2][3],
```

Main prints `` `CAT(q, _r)[2] `` with no blank before `[2]`, and `[2]` not in the column of the others: the name's width is that of
`` `CAT ``. Expected: the whole call is the name, as in a port declared in a body (since #364). Task 9 keeps main's output; it takes one
expression (`name_last` in `add_header_port()`) to change it.

## 22. A port's second unpacked dimension counts in no column

`input logic a [2][3], z` and `output reg b [2][3];` -- section 5 is as wide as `[2]`, so with `align_adaptive = false` the `,` or `;`
of the widest row stands right of the others'. Header ports and body ports alike. Expected: all dimensions count.

## 23. A comment on a line of its own before a format-off region in a header joins the line above on the second pass

```systemverilog
module mm (input a,
/* own */
// verilog_format: off
// verilog_format: on

output b);
```

First pass: `/* own */` on its own line. Second pass: `input a, /* own */`. Not idempotent, at default settings. About 1 in 200
random headers with regions in them.

## 24. A port in an `` `else `` far too deep (valid text, default settings, no alignment)

```systemverilog
module m (
`ifdef X
  output f = '{0, 1},
`endif
  output t#(1) a,
`ifdef X
`else
  output z
`endif
);
endmodule
```

Printed, at `indent_size = 2` and nothing else set:

```systemverilog
module m(
`ifdef X
  output f = '{0, 1},
`endif
  output t #(1) a,
`ifdef X
`else
              output z       // 14 blanks; expected 2
`endif
);
endmodule
```

Three things have to come together; take one away and `output z` stands at 2:
- a default with braces (`'{0, 1}`, `'{0}`, `{c, d}`; not `1`) in a conditional branch before it;
- a port with type parameters (`t#(1)`) after that branch;
- `output z` in an `` `else `` (in an `` `ifndef `` it is right). A port in the `` `ifdef `` branch changes nothing.

`z` stands under the `1` of `t #(1)`. The first two alone show a second symptom, with no conditional at all: `t #(1) a` stays on one
line, while without the braced default it is broken into three (`t #(`, `1`, `) a`). So one run lays the parameter list out hanging and
another broken, and the merged stream takes the indent of the first. Not analysed further. Beside finding 16 the only way found to get
two indents in one header.

## 25. A comment over several lines inside a port's name field puts the `,` at a column without meaning

```systemverilog
input a = 1 /* x
   y */ + escd,          // section5_min_width = 1
```

Main counts the field as if the comment had no line break in it, so the `,` stands at a column no other row has. Expected: the text
before the `,` starts at the comment's last line. With an escaped name right before the `,` (`` + \esc , ``) the engine counts the blank
that ends the name here, too, so its `,` stands one blank further right than main's: the one difference task 9 has on valid text.

## 26. Four mutants of `tools/mutate_formatter.py` no longer match the source (tool, not the formatter)

`block-level-inside-item`, `unit-nested-in-block`, `list-struct-body-depth` and `struct-close-empty-body` name snippets that main changed
before this branch; the tool refuses them. The two the refactor itself moved are re-derived on it.

## Token readers the refactor only moved (task 11; for later)

The guard "consumers do not classify tokens" has nothing against them, and each reads as main does. In a row reader they are still
decisions the item parser could write as facts:

- `loop_bodies()`: which `begin` is a loop's, with a stack of its own.
- `can_hold_assignment()`: a list of kinds and roles that keep a line out of the statement aligner.
- `assignment_row()`: the statement's operator, the first top-level assignment operator on the line. The parser has roles for a
  `<=` and for an initializer's `=`, none for a statement's `=` or `+=`.
- `declaration_semicolon()`: the declaration's `;`, by depth. The parser finds the same `;` for declarations and body ports.
- `unpacked_dimension()`: the first `[` after a port's name. `TrailingDimensionOpen` marks it, but not after a macro call as the name.
- `add_header_port()`: a port with no direction starts with `interface` or an identifier.
- `after_macro_line()`: `top_level_list_items()` does not split at a macro line, so the port aligner does; it goes with finding 16.
- `align_header_port_types()`: the older writer (finding 1).

## 27. The statement aligner takes a line that goes on with a declaration (any setting with `statement.align`)

A line that starts inside a statement can hold an `=` of a later declarator. `can_hold_assignment()` leaves out continuation lines, but
not lines of a broken list, nor lines after a directive. Input `int data_q [$] = f(x, y), x [2] = 1;` broken over lines:

```
    int data_q [$]      =
        f(x, y), x [2]  = 1;      // the padding before `= 1` is the statement aligner's
```
Expected: no column. A row should be the statement that starts on the line (`item_first` of the `=` on the line). Tried: one corpus
file changes (tb_obi_atop_resolver.sv), and about one random text in ten. Not in the give-way PR; that one only sees to it that such
a line stays within the limit.

28. (main) A line that starts with `,` after a comment, in an enum or a declaration, is aligned as an assignment:
    `, B                      = 2,` with `lhs_min_width = 24` and enum alignment off.
29. (main) 8000 connections holding broken calls take 1.9 s with `indent_size = 3` and `tab_align`; one stack sample was in the check of the result.
30. No test pins that the engine's walk (`stand()`) and the renderer do the same column arithmetic (review: they agree). Test gap.
31. (main, every setting) A `/* */` comment that starts the line of a connection moves up to the end of the line before:
    `/* out */ .bb(zzz)` becomes `.long_name(yy), /* out */` and `.bb(zzz)`, so it describes the wrong connection. Parameter lists keep it in front.

## A split group can keep "off its column" marks that are no longer true
A row marked off its column in the wide group can be on it again after a split, when an interface port's type (`stretch`) moves a
column right. Found by the reviewer in the engine with random rows (51 differences in 800000, all port-like with a limit); never seen in
formatted source, no line past the limit. Expected: the layout of the same rows as a group of their own. The marks depend on the
columns of the group they were set in; renewing them for each range measured would cost O(rows) per split.
32. (main) A comment over several lines after a label is measured as if the label stood on the comment's last line, so two such lines do not
    line up (`l1: /* a` / `b */ y = 1;`). Root fix tried by the reviewer: `end_prefix()` measures the text up to the target once with `lead_width()`.
33. **A modport line with several names has no `,` column**: `input   a, bb,` beside `output  c   ,`. By point 8's rule ("the names of one
    declaration share one field") the last `,` of the line should stand in the group's column. It changes output without `tab_align`, too, so it is
    not part of the `tab_align` commit. Where: `align_modports()` in src/features/formatter_passes.hpp.

## 28. An attribute after a port's direction splits a scoped type before a macro name (invalid text)
`` input (* z *) pkg::t `NM `` with alignment gives `pkg:: t`. The LRM puts attributes first. Since point 11; main before it kept the type.

## 29. At a limit, the line that leaves first can leave fewer lines aligned (point 19, owner's rule)
Seen only with `section4_min_width` or `section5_min_width` alone set for ports (30, limit 60: 29 files, 33 lines lose padding, 22 gain). A last port
without a `,` still fits while its dimension pushes the others out one by one. Weakness of "the widest leaves", as in the table of point 19.

## 30. `/* verilog_format: off */` opens no region
Only the `//` form does. All builds alike; not looked into whether that is meant.

## 31. A mutant of `tools/mutate_formatter.py` more is out of date
`decl-name-dimension` names `last_top_level_name()`, which point 11 removed (see 26).

Findings 21 and 22 are mended by point 14 (reviewed).
