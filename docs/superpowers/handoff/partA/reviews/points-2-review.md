# Review: q1 to q4 (5eb9f1f4, 60fa2668, c2ae0a1a, 4d7c3351 on 6d1ac521)

q5 and q6 are left out (owner decided against them).

| Commit | Verdict |
| --- | --- |
| q1 5eb9f1f4 text before a row widens nothing | **READY** together with q2 |
| q2 60fa2668 columns start after the shortest text | **NOT READY**: findings 1 and 2 |
| q3 c2ae0a1a no column for a missing direction | **READY** |
| q4 4d7c3351 a modport signal without a direction | **READY** |

All four: 0 lost text, 0 newly unstable, 0 new lines past the limit, 0 default-output changes. New tests fail on their parents.

## q2 - NOT READY

A, B and C are there, and with minimums 0 the result is what was wanted. The trial behind A was mine; I had seen that wide minimums lose
at limit 80, but not findings 1 and 2.

### Finding 1 (Important): with `tab_align` the columns leave the grid
They start after the attribute, and only the width from there is rounded. An attribute is seldom a multiple of `indent_size` wide.
```systemverilog
// tab_align, indent_size 4, minimums 0
    (* keep *) logic               a           ;     // `a` at column 35; `(* keep *) ` is 11 wide
    (* keep *) logic       [3:0]   bbbbbb      ;     // `[` at 27
    (* keep *) my_type_t           c       = 1 ;
```
The owner decided today: with `tab_align` everything goes on the grid. This breaks it.

### Finding 2 (Important): with wide minimums, lines that were aligned move far right or lose their columns
The minimums are now counted from after the attribute. Corpus, all aligners on (`cdc_4phase.sv`; `cdc_2phase.sv`, `ibex_counter.sv` alike):
```systemverilog
// before
  (* dont_touch = "true" *) logic     async_req                     ;
  (* dont_touch = "true" *) T         async_data                    ;
// after
  (* dont_touch = "true" *) logic                               async_req                     ;
  (* dont_touch = "true" *) T                                   async_data                    ;
```
- Before, these names stood at the minimum column, under those of plain declarations in other groups. Now they stand 26 further right.
- At limit 80 the same lines no longer fit and lose all columns: 6 files, 24 lines.
- A single declaration with an attribute moves too, though nothing beside it needs it.
- With `align_adaptive = true` 7 files change, for the same reason. Nothing should change there: such a line has its own columns.

### One root fix for both
**Count columns and minimums from the indent, as always. Only the text starts after the attribute.** The shortest text before the rows is
then part of what the first field needs. A column stands at the larger of:
- where the minimums put it, counted from the indent;
- where the group's texts put it, counted from after the shortest text.

Rounding is from the indent, so the grid holds. I tried it in two steps in my own copy (trials, not reviewed code):

| Step | Finding 1 | Finding 2 |
| --- | --- | --- |
| a. the shortest text counts in the first column | gone | adaptive: 0 files change against q1. Fixed widths: not mended |
| b. a, and the texts also use up the later minimums | trial wrong with `tab_align` (rounds twice) | gone: at fixed80, limit 80, 18 lines gain columns and 2 lose them; q2 loses 26 |

With minimums 0 both steps give exactly q2's corpus output.

### Finding 3 (Minor): after a label, a wide field still widens a column it never reaches
```systemverilog
    lab: /* c */ yyyyyyy = 1;
    zz           = 2;               // pushed out by `yyyyyyy`, which is not on this column
    1 : a        = 1;
```
The text after a label is `RowCell::rest`, which the start test does not see. The skill says "also after a label" and "the first one
included", so this case does not follow it.

### Finding 4 (Minor): a split group can keep a mark that is no longer true
A row marked "off its column" in the wide group can be on it again after a split, when an interface port's type (`stretch`) moves a column
right. The rows are looked at again, but the marks are renewed only when the start moved. The layout is then not the one the same rows get
as a group of their own. I compared both in the engine: 51 differences in 800000 random row sets, all port-like with a limit, no line past
the limit. Not seen in formatted source. Renewing the marks whenever a column moved right leaves 25.

### What I checked and found right
- Splitting: apart from finding 4, every group left by the limit has the layout of a fresh group, also when A moves the start.
- Mixed groups: one plain row keeps the columns at the indent. The two examples in `options.md` come out exactly as written.
- Wide first field behind an attribute: `cdc_reset_ctrlr.sv` gets its narrow columns back.
- Time: 16000 rows with 40 to 50 different leads, growing, shrinking and cyclic, limit 0 and 60: within the noise of 6d1ac521 for
  variables and ports. Connections at limit 60 grow faster than linear, but already did: 16000 took 3.8 to 5.5 s before, 4.9 to 6.2 s now.
- Tests: 8 cases fail on the parent.

## q1 - READY
- Same patch as c4c3d654 but for two additions. Its own weak spots (lines that all have an attribute; a first field nobody can line up
  with) are mended by q2, so merge them together or name them in the text of q1.
- **Columns computed again when a row turns out to be off one:** right and needed. A spanning type takes from its first cells what a later
  cell no longer has, so the columns before can move. It ends, because every restart needs a row marked for the first time.
- **The amend** (`end_after_comments()` stops at the cell before): right. A comment over lines in an earlier cell now ends only that cell;
  the later ones follow from where the earlier anchor really stands. No output differs: corpus at 3 settings, 1000 texts rich in such
  comments. Cost: each token of a row is looked at once.
- q1 alone, with a limit and rows of different indents in one list, can give a group a wrong start (273 in 400000 random row sets, one
  past the limit). q2 mends it. Another reason to merge both together.
- Tests: 3 cases fail on the parent, and the engine test file does not compile there (new fields).

## q3 - READY
- Does what point 5 says: `my_t  x` becomes `my_t x`. Only lists without any direction change.
- Corpus 0 files. 1000 built header and modport texts: 72 differ, all one column narrower in those I read. The new test fails on the parent.

## q4 - READY
```systemverilog
// before                                    // after
    input  clk, rst, // c                      input  clk, rst, // c
    data, // d                                 data                   , // d
    recv, // r                                 recv                   , // r
```
- It is point 12's rule. Corpus 0 files; 499 of 1000 built texts change, nothing lost or unstable.
- **Gets worse, name it in the text:** a long signal without a direction now pushes every `,` out:
```systemverilog
    input  a                    , // c
    a_very_long_signal_name_here, // only this long
    c                           , // y
```
- Adaptive is right: such a signal uses the minimums and does not follow the group's direction column.

## Texts
- There are no PR texts for q2 to q4 yet. `prA-one-lead.md` fits q1 only: its "What gets worse" (the long name behind an attribute) is no
  longer true after q2.
- `options.md` and the skill are true but for finding 3. The sentence "the columns start after the shortest" has to change with the fix.

## How checked
- Corpus, 1376 files, each commit against its parent: default, all on, minimums 0 (no limit, 60, 80), fixed80 at 80, `tab_align`, adaptive.
- Random texts: 1000 per commit and generator from two new generators (attributes and comments before every kind of row, comments over
  lines, several names; interface ports and modports without directions), half with a limit. The whole stack with 11 older runs
  (about 2800 texts).
- The engine alone, with random rows: result under a limit against a fresh engine on the same groups.
- `[formatter]` (872 cases) and `[scaling]` pass on 4d7c3351.
- Most runs were on the old hashes; the new ones differ only in the amend, which gave no different output.

## Not checked
- The full `ctest`, Windows and macOS.
- q5 and q6 beyond first runs (nothing lost or unstable there).
- My trial fixes beyond the runs named here.
