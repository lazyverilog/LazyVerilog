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
