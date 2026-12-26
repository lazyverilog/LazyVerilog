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
