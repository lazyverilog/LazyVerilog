# Part A, tasks 1 and 2

**fix/type-name-end (2467170): READY for a PR of its own. One sentence of its PR text is not true.**
**Task 1 (7c66b82, engine) and task 2 (5b6abb7, roles): READY. No blocking finding. Fix items 1 and 2 below before task 8.**

## fix/type-name-end
- 15 heads that end with a macro x 46 next lines x 4 separators, against 418a54f: only declarations and instances after a macro change, all for the better. Expressions (`C#(int)::X + 1;`, `C#(int)::f();`, `a.b(c);`) stay. None newly unsettled. Lines without a macro before them: no change.
- Its test fails 4 times on main's source, as the text says.
- "`type_name_end()` is the only reader" is not true: `modport_typed_declarator()` in the same file still reads `my_if.mp name` itself, for port lists. The text should say "the three readers of an item's type", or that function should go too.
- Not repaired, as on main (record only): `my_if.mp `N;` and `` my_if.`MP i; `` after a macro still continue it.

## Important, before the task that needs it
1. **The shadow build is not at zero difference** (tasks 8, 9). 11000 random programs over all aligners, main against `passes.shadow` with task 1's engine: 39 differ, every one with an escaped name, all in ports. The mapping names one other difference only.
   - 36: non-ANSI, several names, adaptive or minimum widths. The names after an escaped first name are one column off:
     `input T \esc+a , bb  ;` (main) / `input T \esc+a , bb   ;` (engine). Main counts from the `,` without the name's blank.
   - 2: ANSI, `section5_min_width = 0`: with no comma column the escaped name's blank is lost, `ccc    [2]` / `ccc   [2]`.
   - 1: ANSI, `\esc+a /* m` / ` mm */ ,`: the `,` moves by one.
   No statement, var, enum, instance or modport output differs, so tasks 3 to 7 can go on.
2. **A row must have exactly `cells.size()` cells, and nothing says or checks it.** A shorter row reads past the vector. One line in the comment of `AlignRow::cells` and an assert.

## 1. Model
Holds. Rules used by more than one aligner: `min_width`, `gap`, `adaptive`, `lead`, `ends_at`, `fixed_sections`, `grid`, `trailing`.
There for one aligner each:

| option | aligner | goes when |
|---|---|---|
| `min_rows` | statement | a single row is placed as everywhere else (shows only with tab_align) |
| `GridSnap::Minimum` | port dimension | one snap rule |
| `GridSnap::End`, `end_room` | enum value | one snap rule |
| `GapRoom::Group` | var | one rule for the blank |
| `RowLead::Shifts` | instance | one meaning of the lead |
| `pushed_off` | var | ports follow the attribute rule too; then it is no option |
| `tail` | non-ANSI port | all names are the name field, as in var and ANSI |
| `stretch`, `span` | port | stays: an interface port has no sections |

- `GapRoom::Filled` with `closes_up()` is a real rule (a line with no value attaches its `,`), used by enum only. The whole open/closed pair exists for it; the comment on `closed_` should say so.
- Missing: a RowBreak for a format-off region. The mapping says so; A2 has to decide it.
- Redundant today: no whole option that I could show; the conditions nothing exercises are listed under 4.

## 2. Engine
- 400000 random rows (negative leads, empty cells, spans to the end, adjacent yields, one row, mixed indents) with address and undefined-behaviour checks: no anchor before the end of its text plus blank, none missing, a shift of all indents shifts all columns. Linear: 20000/40000/80000 rows take 40/86/180 ms with the checks on.
- `pushed_off` measured twice is not enough in every case. Main does the same, so it is not for this PR:
```systemverilog
logic a                              ;
(* aaaaaaaaaaaaaaaaaa *) logic [WWWWWWWWWWWWWWWWWWWWW:0] b;
(* aaaaaaaaaaaa *) logic c = 111111111111111111111111111;
```
  `c` is pushed off only once `b` no longer widens the dimension, so it still widens the `;` column.
- Minor: an empty field before an anchor that needs a blank asks for no width, so such rows can stand one column apart. I found no aligner that builds one.
- Minor: the comment on `AlignField` still says snapping stays with the caller; the engine does it now.
- Readable. The hardest place is `need(..., closed)`; an example at `closes_up()` (`A,` / `BBBB = 1,`) would help.

## 3. Roles
- cst-oracle passes on the repository files and on ibex, cva6 and cv32e40p. It also finds no mismatch in the 17 of 22 files I wrote for this that slang parses cleanly (nets with strength and delay, class members, packages, property variables, `ifdef inside a declaration). 46 more lines printed and read by eye.
- Declarators of `struct {...} s`, `enum {...} e`, `for (int i = 0`, ports and `type(x) a` have no role. That follows DeclarationStart; ports come in tasks 8 and 9.
- Two rules for one role: in ``logic a `SUFFIX, b;`` the first name is `` `SUFFIX`` (the last word), in ``logic a, b `ATTR;`` it is `b` (the first word). Main places the column the same way.
- No second classification in a consumer yet, as nothing reads the roles. `read_var_decl_line()` still finds its names itself; task 7 has to delete it.

## 4. Tests
- 815 formatter test cases pass on 5b6abb7.
- 36 mutants of the engine: 20 fail the unit tests, 16 do not.
- I ran those 16 on 2000 random programs through the shadow build. 9 change output, so the drift sweep would catch them. Unit rows are still missing for: the minimum of a closed-up field, the first field of a pushed row, `Filled` with no anchor, an adaptive `stretch`, an adaptive `End`, `Own` closed up, `Own` with fixed sections, the snapped minimum, the tail's snapped minimums.
- 7 change nothing in either check: `Counts` only in cell 0; `Counts` and `Shifts` with differing indents; `stretch_` on the grid; `pushed_off` only for rows with a lead, and only for its own cell; an empty tail name. Give each a unit row, or drop the condition.

## 5. Mapping, for tasks 3 to 5
- modport: names sharing a row keep the direction column only, and a broken prototype too: true in the code and in output.
- enum: `/* c */ BB = 1` stands off the column; the value-less `,` stays off the grid when adaptive: true.
- instance: a leading `,` is part of the field; `.*` and `.name` end no group: true.

## Main does this too (record only)
- The `pushed_off` case and ``logic a `SUFFIX, b;`` above.
- `rand bit r = 1, s;` in a `checker` starts no item where slang says one starts (not compared with main; the two commits do not touch that decision).
- `` `T(3) z, w = 2; `` and `type(x) a = 1, b;` are no declarations, so their columns are not aligned.

## Not checked
Windows, macOS, full ctest, the scaling guard under load, the mapping's rows for statement, var and ports beyond the output comparison.

# Two output fixes before the refactor (on main 418a54f)

**fix/modport-direction-column (7f07812): READY.** **fix/enum-macro-argument (50df943): READY.**

They conflict with each other in the role lists; the second one to merge needs main merged in first.

## Checked for both
- 6500 random modport lists and 6500 random enum bodies (comments, macros, attributes, `ifdef / `else, format-off regions, leading commas, nested `=`, `==`, `<=`; every aligner, adaptive or not, minimums, grid, limits 0/40/60/80), each against main. Newly unsettled 0, text lost 0, refused 0. The modport fix settles 2 inputs that main does not.
- Changed output only where the text has an element the fix is about: enum 0 of 3500 without such a macro, modport 0 of the 108 lists without such an element.
- The tests of the regression, item, invariant and oracle files pass (466 test cases each). The oracle agrees on ibex, cva6, cv32e40p and on my extra files that slang parses (attributes, `import` with formals, `.e({a, b})`, an `ifdef inside an element, enum in a struct, a parameter and a class).

## modport
- The role is written in one place, on the first token past attributes of each element. Right with comments, attributes, both branches of a conditional, a leading `,`, a region and formals inside a prototype.
- `function int f(),` after `import task t(),`: **right, not worse.** options.md aligns "direction and signal columns", and `function` is no direction. Main put `task` in the signal column on one row and `function` in the direction column on the next, and `function` widened that column for `input` and `output`:
```systemverilog
// main                              // 7f07812
input    a             ,             input  a       ,
import   task t()      ,             import task t(),
function int f()       ,             function int f(),
```
- For the owner, not blocking: the skill says the `,` of every line in a group shares one column, modport named. Such a row now has no `,` column, as main already does for `c,`. The rule has no exception for either. The engine could give both one (the whole element as a field over direction and signal, as an interface port's type).
- It also repairs `(* k *) input a,`, which main prints as `(      * k *) input a,`. The PR text does not say so.
- The rest of the PR text is true.

## enum
- The role is on the `=` directly in the body only: not in macro arguments, parentheses, `'{...}` or a call's arguments, also when the value holds another `=` or `==`.
- The name column can get wider, as `` `M(x = 1) `` is now measured whole. That is right; the PR's example shows it.
- 2 of 6500 inputs have more columns past the limit, by that wider column. The lines that pass it end in a trailing comment; main does that too.
- PR text true.

## Main does this too (record only)
- A `,` column can push a line's trailing `// t` past the limit without the line giving way (enum and modport, limit 40).
- The `function` of a second prototype after one `import` has no `is_prototype` fact, though slang says it is one. Found by the oracle on my file; neither commit touches it.

## Not checked
Windows, macOS, full ctest, scaling tests, the corpus sweep at 14 settings (the author's numbers).

# Tasks 3 to 5: modport, enum, instance on the engine (c62e7c7..b9fb60c)

**NOT READY: two differences on valid code, one line each.** With both lines changed in my copy, 5500 random valid texts give the same output as c62e7c7.

## Blocking
1. **A modport row takes its indent from the direction, not from the element.** After an attribute the direction is in mid-line, where the token's indent is not the line's. As the first row of a group it moves the whole group:
```systemverilog
// c62e7c7                        // b9fb60c, all minimums 0
(* k = 1 *) input a,              (* k = 1 *) input a,
output bbbb,                      output bbbb,
inout  ccc                        inout ccc
```
   `align_modports()`: `element_row(tokens, open, direction, 2)` -> `item.first`.
2. **A connection row asks the `.`'s line whether it gives way; the old loop asked the name's.** They differ with a `//` comment after the `.`. The row then never gives way, and all rows keep a column that runs past the limit:
```systemverilog
// column_limit = 40, b9fb60c (c62e7c7: `aaaaaaaaaa(...)` and `.c (d` as they are spaced)
.// first
    aaaaaaaaaa(bbbbbbbbbbbbbbbbbbb ),
.c          (d                     ),
```
   In `add_connection()`: `row.yields = yields(name)`. Rare text, but valid, and the bar is zero.

A regression test for each is needed; the 14 corpus settings do not reach them.

## Answers
1. **Other differences: none on valid text.** 11000 valid texts (two seeds; modport, enum, instance and parameter lists with everything asked for) give only the two above. Of 16500 texts broken on purpose, 3 more differ, all not valid (a stray `]` or `)` in an enum, `,` before `interface`). 4 corpus settings on 656 files with such lists: 0. 4000 programs over all aligners: 2, both case 1.
2. **Refusals:** 0 on valid text. On broken text the base and b9fb60c refuse the same ones (105, 133, 113 of 5500). Against main 418a54f one more of 16500 is refused, from 18f7b35 (modport direction), not from this range: `` `\esc+a (a) ``, a macro with an escaped name. The blank the aligner put before the `(` had hidden a bug main has everywhere: `` assign x = `\esc+a (a); `` is refused on main. The text stays as it is.
3. **Row builders:** they only measure and read roles, with these exceptions, none blocking:
   - `add_connection()` finds its `(` and the element's `.` by token kind (`NamedItemDot` exists; the `(` has no role). Task 11's guard would stop at it.
   - `align_enums()` still decides: `name_gap` 1 with tab_align, the `end_room` formula, `option_width()` before the blank is added, and the escaped name's blank only without values. They keep today's output and are commented; they should go with the owner's decisions.
   - Nothing of the three old loops is left. `align_runs` stays for the ports. The engine names no aligner.
4. **Options with a user now:** `min_width`, `gap`, `adaptive`, `grid`, `room` Own and Filled, `snap` Own, Shared and End with `end_room`, `lead` Pushes and Shifts, `scope`, `yields`, `counted`, `trailing`.
   **Waiting for tasks 6 to 9:** `room` Group, `snap` Minimum, `lead` Counts, `ends_at` with every RowBreak, `fixed_sections`, `pushed_off`, `stretch`, `span`, `tail`, `rest`, `min_rows`, `RowCell::gap`. By the mapping each gets a user, but `BreakBlankLine`: no aligner needs it before A2.

## ca59c8f as new code
- `reach = text + cell.gap` is right: the row's own blank, not the group's least one. Changing it either way fails the new tests.
- Dropping "only rows with a lead" for `pushed_off` is right too, but nothing uses it until task 7; check it there against attributes and `rest`.
- All 16 mutants that passed before fail now (one condition is gone). The assert needs a build without NDEBUG.
- 773 formatter test cases and the engine tests pass on b9fb60c.

## Not checked
Windows, macOS, full ctest, scaling, the other 10 corpus settings.

# Two fixes on b5e6a97: escaped name on a non-ANSI port line, enum member after a macro

**fix/nonansi-escaped-name (3016c8f): NOT READY, one line.** **fix/enum-member-after-macro (89e2a04): READY** once 1 is repaired under it.

## 1. fix/nonansi-escaped-name
Blocking: a blank before a `,` that needs none, where a block comment stands between (default minimums off, adaptive or not):
```systemverilog
input logic aaaaaaaa, \b+ /* c */, d;    // main
input logic aaaaaaaa, \b+ /* c */ , d;   // 3016c8f
```
- 8 of 50 changed lines in 3000 random texts are this one.
- Cause: `escaped_name_gap()` looks for the name past comments (`layout_prev`), so it asks for a blank that the comment already makes needless. The new use for later names shows it. Fix at the root: read the token right before the delimiter, `tokens[delim - 1].lex.is_escaped_identifier`. With that in my copy the case is gone, and nothing is worse in 5000 random programs; it also takes one needless column from `logic \a+ /* c */ ;`, which main has.
- Otherwise right, and the right place: the start of the next name follows from where the delimiter really stands. PR text true; its new test fails without the change.

## 2. fix/enum-member-after-macro
- 4000 random enums (macros, comments, directives, regions, dimensions, attributes left out, broken values, limits 0/40/60/80, adaptive or not): newly unsettled 0, lost 0; past the limit 2 more, 320 fewer. The 2 and the 29 with more padding are members that now fit and stay in their group.
- `A[2]`, a value broken over lines, a comment line, a directive and a macro broken inside its arguments are right. After an empty format-off region the macro still counts, as on main: the scan does not know `ends_verbatim_line()`, which `line_starts()` does.
- The changed expectation is right: `STORE_LONGER,` is the widest name on its line, so the `,` follows it.
- Root cause: the row's start is the right thing to correct in the aligner. What lies under it is that a macro that ends its line and the member below are one list element (elements split at commas only). The wrong indent of that member has the same source, so a repair there would make this scan needless. Not a reason to wait.
- PR text true, but the corpus example shows one line of 16 that change. Better shown: `LOAD        = 0,` and `STORE          ,`, which had 57 blanks more.

## Main does this too (record only)
- After such a macro and a comment line, the member stands one level too far left:
```systemverilog
    `MEMBERS(1, 2) // t
    // own
  D[2] = 4,
```

## Tests
701 formatter test cases pass on 89e2a04. Both new tests and the changed expectation fail on b5e6a97. Corpus, 656 files with lists, 2 settings: the one file the text names.

## Not checked
Windows, macOS, full ctest, scaling, the other 12 settings.

# adfe782, `escaped_name_gap()` reads the token right before the delimiter: READY
Against main and 94bb799, 5 kinds of lists (variables, ANSI and non-ANSI ports, instance, enum), escaped names followed by comments, directives, format-off regions.
#362 (35d1d49) and #363 (7643bcb) change the same formatter code as the reviewed commits.
Not checked: full ctest, corpus, Windows, macOS.

# Part A tasks 6 and 7, 1281f67 (tip 3e49877 on 7643bcb): NOT READY, two small fixes

## Blocking
**1. Valid connections lose their columns** (`connections()`, 1281f67). `prev_code()` steps over directives and format-off regions, so a comma hidden in a region, or none because two `ifdef`s exclude each other, makes the `.` look like a missing comma's.
```systemverilog
sub u (
`ifdef FPGA
  .clk
`endif
`ifdef ASIC
  .clk_asic (c)   // now `.clk_asic(c)`
`endif
);
```
Also `.b` / region holding only `,` / `ifdef X` / `.a (3)`.
Fix (tried): anything but comments between the token before and the `.` starts a connection. Both shapes equal the base again; 5000 valid-shaped lists 0 differences, and fewer on broken ones (54 -> 33 of 5000).

**2. `variable_row()` is quadratic where the base is linear** (3e49877): `struct { logic a } s;` on every line (no `;` in the braces): 16000 lines 0.20 s -> 3.24 s. The scan looks for a `;` at a depth that is closed already.
Fix (tried): stop when `brace_depth` falls below the declaration's (`semi = tokens.size()`): 0.21 s, no other difference.
The other 27 broken shapes take what the base takes (nested unclosed brackets are quadratic in both).

## Not blocking
- The role is on the wrong `(` for a connection a macro call names: `` .`CAT(q, _r)(x) `` marks the macro's own. And `` sub u(`TB.f(y)) `` is a positional connection but gets the role. Output as on main in both. The oracle cannot see either (macro text).
- `BreakContinuation` in the statement spec does nothing: a statement's row covers its own line only, so later lines are Foreign.
- Only moved, not new: `loop_bodies()` (begin/end stack), the kind list of `can_hold_assignment()`, `assignment_row()` finding its operator by kind, `variable_row()` finding its `;` by depth.

# fix/nonansi-default, c7bb564 on faf6551: READY
Nothing blocking. Seen, not blocking:
- After a dimension, two comments of which one spans lines push the `;` further right than on main:
```systemverilog
  output a   [2] /* m
 mm */ /* c */          ;   // main: 8 blanks less
```
- `static enum {A, B} x;` (also `rand`, `protected`, `local`) takes DeclaratorName; the oracle says an enum's declaration has none. No output change.
Checked: 0 of 4000 port groups differ from the same ports as an ANSI list (up to the `;`); the roles against slang on 2649 random files; linear on 18 broken and long shapes.

# fix/ansi-port-measure, 1df8545 on c7bb564: READY
Not blocking: a comment over several lines between type and name of a port with no direction now widens its whole group by the comment's last line; a port with a direction does not do that, so "as in a port with a direction" holds for one-line comments only.
```systemverilog
  my_t /* a
                               long last line */ a,
  my_t                                           cccc   // main: `my_t cccc`
```
The older second loop writes only for rows the first one skips (one port after a macro line); without it the same 98 of 5000 texts change before and after this PR.

# Whole refactor, tip 4eb5667 against 1df8545

**NOT READY.** Two output changes on valid headers that the PR text does not name. Both come in with d339af6 (f69fb3f prints both like main). The rest is good.

## Blocking

**1. A format-off region inside one header port now makes that port a row.** formatter_passes.hpp:5146 (`add_header_port`) uses `breaks_within()` (5032), which skips passthrough tokens. The old loop looked at the break flags of every token, so it saw the region's lines and left the port alone.

    module m (                                  main                        tip
      input clk,                                  input clk,                  input            clk,
      output my_long_t                            output my_long_t            output my_long_t
    // verilog_format: off                      // verilog_format: off      // verilog_format: off
    // verilog_format: on                       // verilog_format: on       // verilog_format: on
      x,                                          x,                          x,
      input b                                     input b                     input            b

The neighbours are padded to a column that nothing stands at. With minimum widths the `,` moves too. Some lines newly pass the limit: 5 of 8000 and 10 of 12000 random headers, 0 after the fix. Proof of cause: either the old flag test, or "a region marker breaks the row", in `add_header_port` removes the region differences; what is left in the samples I read is 2 or the accepted blank. A region around whole ports is fine.
Fix: decide it in `breaks_within()` (a region between two tokens is a line break), check its three other callers, add this text as a test.

**2. A header port whose type ends right before a directive.** Realistic code:

    output p::cfg_t                 main:  output p::         cfg_t
    `ifdef WIDE                     tip:   output p::cfg_t
      [7:0]
    `endif
      cfg,

`input my_bus_t` / `` `ifdef `` / `[7:0]` ... changes the same way (main pads `my_bus_t` to the name column). The element list ends at the directive; main took the type's last word for the name, the role says there is no name there. Tip is right and main is wrong, so I would not restore it. But it is valid code and "zero change except one shape" is not true. Name it in the PR text and add a test, or ask for the old output. Few texts have it (about 33 of 14000 random headers). A trailing comment or a `,` of the same port can move with it.

The PR's "4000 headers, 15 differ, all the one blank" cannot have had regions or directives inside a port. Correct the numbers.

## Answers

1. **Random texts.** Header ports: 8000 with comments, regions and directives and 12000 plainer ones on the tip, 26000 more on the tip with fix 1, 4000 mutated: nothing lost, nothing newly unstable, broken code not worse. Differences on valid text: only 1, 2 and the accepted blank. Body ports 7000, statements/declarations 6000, instances 6000, all aligners 4000, enum 3000, modport 3000: 0 different.
2. **My two points.** Fixed. Rule "one named makes all named": right on valid code; I found no counter-example, and a list that mixes them is illegal. Against slang the only connections missing or extra are around macros and in branches slang did not take. My earlier texts (exclusive branches, comma in a region) print like main. `;` search: `struct { logic a } s;` x 8000 is 0.10 s on both. 28 long or broken shapes: same speed as main, except an unclosed `'{` repeated in a class: 0.62 -> 0.92 s at 4000 lines, 2.5 -> 3.8 s at 8000. Main is quadratic there too; minor. 1 MB stack: no crash on 7 deep shapes up to 4000 deep.
3. **`header_ports()`.** Only AlignPass reads the four roles. Against slang the names agree on ordinary ports. Wrong but without effect on output: a non-ANSI `module m ({a, b}, bb)` marks `b` and `bb` as declarators, because `read_port()` accepts `{` as a first token, and that also sets `ansi`. After a macro in the list some names are missing or extra. A first port with no type and a default (`(bb = '{1, 2}`) gets no role. Minor, but docs/dev/formatter-contracts.md calls the role exact for header ports. Fix `{`, or say so.
4. **Guard.** It catches `x.align.target_column = 3` and the same through `auto& al = ...align`. It passes: `int& c = ...target_column; c = 3`, a pointer, `++`, `align = AlignMetadata{true, 3}`, and `al.enabled = true` through a reference. Whole-struct assignment is the plausible one; add `\balign\s*=(?!=)`. The docs should say it is lexical, not a proof, as the older guard's text does. The exemptions are right: the older loop is main's text unchanged.
5. **The whole.** The engine reads no token. Dead: `BreakContinuation` (formatter_align.hpp:86) is set at formatter_passes.hpp:4606 and no spec asks for it. No other dead function found. 871 and 398 lines are right. CLAUDE.md says an aligner "classifies no token"; `can_hold_assignment()`, `add_header_port()` and `loop_bodies()` still do (the findings file says so honestly). Write "should" or name them.
6. **Corpus.** 1376 files at all 14 settings: 0 different. The formatter and align-engine tests pass on the tip (827 cases).

## Not checked
Windows, macOS, the full 2295 tests, whether the mutation tool's new snippets fail as they should, regions inside generated corpus files.

# fix/header port names: de2c33c, e1cc73c on 247f2e6

**READY.** No valid code comes out worse than main, but for the shape you accepted.

1. **Roles.** The three mismatches are fixed: `({a, b}, bb)`, names after a macro row, `(a = 1, b)`. Hand cases for ANSI, non-ANSI, interface ports, `.name(expr)`, struct and enum ports, attributes, several names, `` `T `` types agree with slang (9 headers, 0 wrong). 1895 random headers: 7612 names and `=`, 152 mismatches, no effect on output seen. Kinds: a macro on its own line right after a port with a comment between (`my_if.mp bb` / `// own` / `` `M ``: the macro gets the name's role; main reads it the same way), a list that starts with a macro row (documented), a single name with no type and a dimension (`(cat [3:0])`). Variable, statement, class and body port texts: 14000 random, 0 different, so `open >= begin` changed nothing there.
2. **Random texts against main.** Headers 28000 (two runs of 14000), instances 19000, mutated headers 6000, all aligners 3000. Text lost 0; second format as stable as main; headers over the limit no more than main. Every valid header difference has a directive or region in it or a `[` inside parentheses, and changed lines are shorter (padding that is gone); one of about 160 has a longer line, main's own oddity with a comment over several lines before the dimension, now shown because the type is whole. Instances: every valid difference has a region; 3 of 98 have longer lines, all neighbours that now line up again because a wrong width no longer pushed them past the limit.
3. **Speed.** 11 of 12 long headers as main. One is quadratic now: `` `M `` line / `input a` line repeated with no comma at all (formatter_items.hpp, `header_ports()`: `first_top_level_comma()` is searched again from each macro): 16000 pairs 0.12 -> 2.6 s, 1000 pairs 0.008 -> 0.016 s. Minor; keep the comma found and search again only after it.
4. **PR text.** Examples print as shown. Two sentences on format-off regions are not true as a change: a region right after the type, and a region after a bare macro name, print like main already (in a run of 14000 headers none with only a region differs; hand cases too). Name only the directive there. Add: the same fix takes padding out of a default that has a directive inside it (`a ? b :      c`); shape 1 names only type and name.

Formatter tests of the commit pass (807 cases); corpus 1376 files at 7 settings: 0 different.
Not checked: Windows, macOS, the other 7 settings, the full test suite, over-limit counts for instances.

# 7c43103 and 3a4326a

**Both READY.**
- **7c43103**: 9000 random headers (many macros, regions, directives) and 5000 broken ones: 0 different from e1cc73c. The kept comma cannot be stale: it is searched again as soon as `begin` is past it, a macro that ends an element is outside any group and before the comma, and a macro right before the comma leaves an empty element, as before. The quadratic text is linear again (16000 pairs 0.12 s, as on main).
- **3a4326a**: `last == d.last` is right. 18 hand-written headers (several names on a row, `/* */` last, `/* x */ // last`, `.o(y[1])`, `my_if.mp bus`, macro after or as the last port, default, dimension, attribute, branches) print the same at minimums 0 and 8, adaptive or not. 14000 random headers, most with a comment at the end: 11 valid ones differ. In all 11 the last port is no row (it spans lines, starts with `logic`, has a macro after it) and another port that ended at a directive had placed the comment. None loses a column of its own.
- PR text of 3a4326a still has the word SWEEP where the corpus result belongs.
- Corpus, 1376 files, 5 settings, e1cc73c against 3a4326a: 0 different. Not checked: other settings, Windows, macOS, the test suite on these two commits.

# 0d5fe08 (on 3a4326a)

**READY.** The comment after a port without a `,` stands where it would after one, also with `/* c */`, `/* one */ // two`, a macro as the port's last word, several names, both branches of an `` `else ``. An own-line comment and one behind a dimension inside the `` `ifdef `` stay. An enum prints the same picture.
- 14000 random valid-leaning headers, a comment before a directive in many ports: 604 valid ones differ. Nothing lost, nothing newly unstable. No line's code or block comment newly passes the limit: the row gives way (23 rows seen shorter), as a row with a `,` does. Only `//` comments go past it (36 lines), which is not counted by design. 7000 broken ones: nothing lost, nothing newly unstable.
- Corpus at 4 settings: 0 different. The PR text still says SWEEP. Not checked: the other settings, Windows, macOS, the test suite.

# Alignment engine, 8e1f0d7 against main 8218123

**NOT READY.** Two enum shapes on valid code change and the PR text does not name them. Everything else holds.

1. **Enum with no value on its `=` line (blocking; new, worse than main).** `align_adaptive = false`, `enum_value_min_width = 0` (both defaults), `enum_declaration.align = true`:

       IDLE     , // a        tip:  IDLE        , // a
       LONG_NAME =                  LONG_NAME =
       `ifdef W                     `ifdef W
         8          // w              8             // w

   When every member with `=` has a directive right after it, `,` and comments move 3 columns right. `align_enums()` counts a cell of `1 + value_gap + 0` for a value that is not there; main counted 0, so the group had no value column. Fix: do not count the cell when no token follows the `=` in the element. In my copy that one line gives main's output back.
2. **Enum with a format-off region inside a value (tip better, not named).** Came with 35e5fb3: `breaks_within()` now counts region lines for the enum, too, where main's enum loop skips them. Main pads the `,` on the last line (`1      ,`), tip does not. Fix main first like the connection, or name it.

With both put back, 10000 enum texts differ in 1 valid text (a region right after `\e =`), 64 before.

**All valid differences** (about 120000 texts, comments/directives/regions between any two tokens):
- Headers 40000: 14, all the accepted blank.
- Instances 34500: 1. A format-off region at the start of an element, in a list with exclusive branches: the `)` stands one column left of main. Cause not found; harmless.
- Enums 10000 (+ 300): 64 = 62 with a region, 2 of shape 1. Statement/declaration texts 14500: 4, all enums of shape 2.
- Body ports 10000, modports 13500: 0.
Nothing lost, nothing newly unstable, no code newly past the limit. 12000 broken texts: nothing lost.

**New code.** One rule each, no special case: 35e5fb3, 4a33759, 8e1f0d7, f2f605d are clean. 3d01062 catches a whole AlignMetadata written through the token; a write through a reference stays unseen and the docs say so.
**Speed.** About 50 long or broken shapes: as main within noise, unclosed braces too. 1 MB stack: no crash.
**Text.** 842 and 397 are right. "No output changes" is not, see 1 and 2. "Three row readers" is short: `assignment_row()` (the operator), `after_macro_line()` and `unpacked_dimension()` read tokens as well, partA-findings.md lists them.
Not checked: Windows, macOS, and what the author ran.

# fix/region-in-enum, e0bc6da on 8218123

**READY.** Every valid difference has a format-off region in it, or is a comment right after an `=` whose value a directive cuts off. None is worse than main.

1. `starts_line()`: `k - 1` is always valid (every caller starts at `first + 1`, `op + 1`, `> open + 1`, or checks `> 0`). In `statement_lines()` the set is the same in practice: passthrough tokens are skipped, so the token before is the region's last one, and a lone marker is a `//` comment that breaks anyway. The header port, macro-line and modport loops change nothing: 0 of 14000 headers, 4000 modports differ. Connections and enums change as the PR says.
2. Comment after a cut-off `=`: right. The rules file does not mention it. The code's own rule for `BB = // c` / `8,` with no directive already leaves that comment alone on main; now both agree. Not worse: it stands before the value, not after the member.
3. Random texts: enums 16000 (8000 at default minimums): 106 valid differ, all with a region. Instances 23000: 9. Statement/declaration texts 5000: 4, all enums. Body ports 4000, headers 14000, modports 4000: 0. Nothing lost, nothing newly unstable, no code newly past the limit.
4. PR text true. It leaves out one shape: a region inside an enum member's NAME (`NAME` / region / `[2] = 3`), where the row now starts at the line after the region.
Not checked: Windows, macOS, corpus and ctest (author ran them), the sentence that the engine prints the same.

# Alignment engine, 8e30fce against e0bc6da

**READY once the PR text names one more shape** (or it is accepted as is). It is one blank, tip is the more regular of the two.

    enum {
      `M
    `ifdef X
          A // a            tip: `A  // a`
    `else ...
An enum that starts with a macro row, a directive next, and a last member with a comment and no `,`. That member stands one step deeper than the first element. Main measures its comment column from the FIRST element's indent, so the column falls inside the text and one blank is left; the engine measures from the member's own indent and leaves the two blanks every other last member has. Seen with `align_adaptive = true`, or with an escaped name at any setting. 1 of 28000 random enum texts.

- Random texts, comments/directives/regions between any two tokens: enums 28000: 1 (above). Instances 30000, statements/declarations 11000, body ports 4000, modports 3000: 0. Headers 16000: 4, all the accepted blank. My two enum shapes and the instance text print like e0bc6da. Broken 8000: nothing lost.
- Range-diff: every changed commit only takes over `starts_line()` and the cut-off value rule. One rule each. The enum rule stands in `align_enums()` once.
- Text: 830 and 397 are right, the seven row readers exist and are described right. The sentence in #370 holds for its shapes. "No output changes ... but for one blank in one rare shape" needs the shape above.
Not checked: Windows, macOS, corpus and ctest (author ran them).
