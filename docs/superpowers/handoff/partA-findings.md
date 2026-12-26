# Part A: bugs of main 1ec2601 found on the way (not fixed)

Checked with `S/tools/fmt-partA-base`. "all min 0" = every `section*_min_width = 0`, `section5 = 1`. Widths of padding
depend on the minimums, so the shape is what counts in the outputs below.

1. **A blank before a subscript in an ANSI port** (second ANSI writer), `port_declaration.align`, all min 0:
   `input int a = P[3],` -> `input int a = P [3],`; `output .o(y[1])` -> `output .o(y [1])`. Expected: no blank.
   Seen with `align_adaptive = true`; without it only when the padded direction and type leave the leftover column right
   of the text (`input int a = P[3], input int bbbb`, not beside an `output`). Large minimums hide it too.
2. **A non-ANSI port's default value is read as its name**, `port_declaration.align`, all min 0:
   `output reg q = DEF; input logic v = K, w;` -> `output reg q =   DEF ;` / `input  logic v = K   , w   ;`.
   Expected: the name column at `q`, the default after it.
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
