# Review: r1 (81ff3e64, with q1 + q2 one PR) and r2 (d10d54a1)

## Part 1: the PR q1 + q2 + r1, against 6d1ac521

**81ff3e64 was NOT READY because of finding 1. With r1b (e5c8608e) the PR is READY**, see "Part 1b" below.

Findings 1, 2 and 3 of the last review are gone:
- `tab_align`: `(* keep *) logic` now has `[` at column 28 and the names at 36, on the grid.
- Wide minimums: `cdc_4phase.sv` and `ibex_counter.sv` are as on main again. Fixed80 at 80 loses no line any more.
- Adaptive output is as after q1 again.
- `lab: /* c */ yyyyyyy = 1;` no longer pushes `zz = 2;`.

### Finding 1 (Important): labelled lines that all have a comment or an attribute lose their column
Valid, common code, minimums 0:
```systemverilog
// main                                      // this PR
      4'h0: /* NOP */ y     = 1;                   4'h0: /* NOP */ y = 1;
      4'h1: /* ADD */ carry = 2;                   4'h1: /* ADD */ carry = 2;
      4'h2: /* SUB */ zz    = 3;                   4'h2: /* SUB */ zz = 3;
```
- The PR text says "lines that all have one still line up", also after a label. Here they do not. q2 has it too.
- **Cause:** the one special case left. `assignment_row()` sets `.counted = skipped == 0`, so such a field counts for no column, whatever
  the others do. The text after the label is in `RowCell::rest`, which the shortest-text rule does not see.
- **Root fix:** it is text before the field that is no part of the row, so it belongs in `row.lead`:
  `row.lead += skipped;`, and `.rest = skipped` and `.counted = skipped == 0` go. The row's columns are a sum, so it does not matter that
  the label stands in front of it.
- Tried in my own copy: the example above lines up as on main, `lab: /* c */ yyyyyyy` still pushes nobody, all 873 formatter cases pass,
  the corpus does not change at 3 settings, 800 texts with labels: nothing lost, unstable or past the limit.

### Finding 2 (Minor, known): marks that are no longer true after a split
Finding 4 of the last review is still there: 55 of 800000 random row sets, port-like, with a limit, never past it.

### Finding 3 (Minor): the text
- "New tests ... for every aligner" is true. "No line loses padding" is true for the corpus, not for finding 1.
- The comment before `row.cells =` in `assignment_row()` is followed by a line of about 150 characters; `end_on_grid()` has one, too.

### The author's table: right
I get the same files, gained and moved lines in every row: 7/18/39 all on, 4/0/54 adaptive, 8/31/42 minimums 0, 7/24/42 at limit 60,
4/18/36 wide minimums, 10/58/22 `tab_align`; 0 at default.

### `cdc_2phase.sv`: "minimums from the indent" holds
```systemverilog
  (* dont_touch = "true" *) (* async_reg = "true" *) logic req_dst_q, req_q0, req_q1, ack_dst_q;
  (* dont_touch = "true" *) T     data_dst_q                    ;
```
The name stands at 34: indent 2, type `T ` 2, the 30 of section 2. A lone `T data_dst_q;` with no attribute stands at 34 as well. The
row above is on no column, so its `logic` counts for nothing. The 4 columns are the difference between `logic ` and `T `.

### One rule?
Yes, but for finding 1. Widths, minimums and grid are summed from the indent, the texts a second time after the shortest text, and a column
is the larger of the two. The part for spanning types (`span_end`, `span_lead`) is the hardest to read, but it is the same rule: the text
in front uses up the room the type leaves before anything moves.

### The unstable header text
You gave no seed. I looked for such texts myself: 2 of 4000 random headers are unstable, **both on main as well**, with the same result.
Both are about where a comment goes, not about columns: `/* o */` before a format-off region inside a header, and `/* c */ /* d */` after
an `` `ifdef `` in a header. The short forms I wrote by hand are stable. I cannot say that yours is one of them.

### Checked
- Corpus, 1376 files, 11 settings against 6d1ac521 and against 4d7c3351: 0 lost, 0 unstable, 0 past the limit.
- Random: 4000 texts in the runs with attributes, labels, interface ports and modports against 6d1ac521, 3200 with older generators:
  the same.
- Engine: 800000 random row sets with a limit; every group but the 55 has the layout of a fresh group.
- Time, 16000 rows, 4 mixes of attribute lengths: declarations and connections as before; ports up to 0.09 s more (0.44 to 0.53 s at
  limit 60).
- `[formatter]` 873 cases and `[scaling]` pass; 4 cases of r1 fail on its parent.

### Not checked
- The full `ctest`, Windows and macOS.

## Part 1b: r1b (3d41a552), and the whole PR e5c8608e against main ab359f13

**READY.** r1b does what I proposed and nothing else (two comments and one line break in `end_on_grid()` besides).

I looked for shapes it makes worse and found none:
- Mixed groups: `l1: carry = 1;` / `long_label: /* n */ y = 2;` / `zz = 3;`: the commented line pushes nobody.
- An attribute before the label and one after it, two labels on one line, labels of different length, a comment over lines after a label,
  with and without a limit: 2800 random texts at limits 0, 30, 45, 70 and 500 others: 0 lost, 0 unstable, 0 past the limit.
- Corpus, 7 settings: the same output as 81ff3e64, and against main the author's numbers.
- `[formatter]` (873) and `[scaling]` pass.

### Main's own bug, seen here (record only)
After a label, a comment over several lines is measured as if the label stood on its last line. The output is stable:
```systemverilog
    l1: /* a                                 l1: /* a
                b */ y = 1;                              b */ y     = 1;
    l2: /* a                                 l2: /* a
                b */ carry = 1;                          b */ carry = 1;
    // main and this PR                      // wanted
```
Main prints the same, so it does not block. But the PR text says such a comment "follows the same rule"; after a label it does not.
Root fix: `end_prefix()` measures with `rendered_width()`. Measure the text up to the target once with `lead_width()`, which knows line
breaks, and take off the prefix. Tried in my own copy: gives the right side above, corpus the same at 3 settings, 1200 random texts clean.
I did not run the tests with it.

## Part 2: r2 (d10d54a1), fixed sections in every aligner, against 81ff3e64

**READY**, once it stands on r1b. I judged it on 81ff3e64.

- It does what the owner decided and no more. Without `align_adaptive` nothing changes, but for one file under `tab_align`, which the PR
  names. Its connections behind an attribute go on the grid, as the owner's rule for `tab_align` wants.
- Special cases: it removes one (`fixed_sections`) and adds none.
- What gets worse is what the PR says: a value behind a long name loses its padding (`.data_valid (vld ),`, `.very_long_text (),`).
  The column of `)` and `,` is kept wherever the text does not run past it, so enum lists line up better than before.
- The documented instance example is what the formatter prints.

### Finding (Minor): one number in the text
At limit 80 with adaptive minimums I count 1695 lines that lose padding, the text says 1686; under `tab_align` 462, not 461. Files and
gained lines are the same (335, 269; 0, 45). Probably another way to count.

### Checked
- Corpus, 12 settings: 0 lost, 0 unstable, 0 past the limit; 0 files at default, all on, minimums 0 and adaptive without minimums.
- 3850 random texts, with and without a limit: the same.
- Engine, 800000 random row sets: never past the limit; 55 differ from a fresh group, as many as before (finding 2 of part 1).
- `[formatter]` (873) and `[scaling]` pass; 4 cases fail on the parent.
- Time: the same as 81ff3e64.

### Not checked (1b and 2)
- The full `ctest`, Windows and macOS; r2 rebased on r1b.
- r1b's new test on its parent.
