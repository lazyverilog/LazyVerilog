# Review: points 8, 13, 1 + 15 (7c618b21, 8a435c4f, c4c3d654 on a18569ed)

| Commit | Verdict |
| --- | --- |
| 7c618b21 names are one field | **READY** |
| 8a435c4f escaped enum name | Code **READY**. The PR text has a false sentence; fix it before merge |
| c4c3d654 one rule for text before a row | Code correct and safe. **Hold for the PR text and one owner question** (finding 1) |

All three: 0 lost text, 0 newly unstable, 0 new lines past the limit, 0 default-output changes.

## 1. 7c618b21 - READY
- Does what point 8 says and nothing else. `tail` and `RowTail` are gone, not moved.
- Corpus: 0 files at 8 settings. 600 built texts with several names, escaped names, dimensions, defaults: 351 differ, none bad.
- "What gets worse" in the text is true and complete as far as I can see. Docs line is true.
- Tests: 5 cases (10 checks) fail on the parent, as the text says.

## 2. 8a435c4f - code READY, text wrong
- `has_values` is gone, not moved. The new test fails on the parent.
- **False sentence:** "only enums with a value that is an escaped name change". Two other kinds change:
```systemverilog
// a member has a value, no value is escaped (assignment_operator_spacing = "none", adaptive): one wider
    n12 =0         ,                    n12 =0         ,
    \b_a_aa+13           ,              \b_a_aa+13            ,

// no member has a value, enum_value_min_width = 8: one narrower
    \escaped            ,               \escaped           ,
    bb                  ,               bb                 ,
```
  Both follow from the rule and look fine. Only the text has to say it.

## 3. c4c3d654
It does what points 1 and 15 say. `RowLead` and `pushed_off` are gone: a label is now `RowCell::prefix`, and "pushed off" holds for
every aligner. `RowCell::ends` is new; it is needed for point 15.

### Finding 1 (Important): lines that all have an attribute or a comment lose their columns. The text does not say so.
Valid code, all minimum widths 0:
```systemverilog
// before                                    // after
  (* k *) assign a         = 1;                (* k *) assign a = 1;
  (* k *) assign long_name = 1;                (* k *) assign long_name = 1;
  (* k *) assign bb        = 1;                (* k *) assign bb = 1;

    .Z         (0  ),                          .Z         (0),
    /* 1 */ .A         (1  ),                  /* 1 */ .A (1),
    /* 2 */ .LONG_NAME (22 ),                  /* 2 */ .LONG_NAME (22),
    /* 3 */ .BB        (333)                   /* 3 */ .BB (333)
```
- It follows from the decided rule, so it is no coding error. But point 1 listed as changes only comments before parameters, enum
  and modport members and ports, and attributes before ports. Statements with an attribute were not in that list.
- Declarations have done this before the commit (the owner's older rule). The corpus has it: 6 files, `(* dont_touch = "true" *) logic x;`
  on every line of a group (`cdc_2phase.sv`, `cdc_4phase.sv`, `cdc_reset_ctrlr.sv`). For assignments the corpus has no case.
- **At least** add it to "What gets worse".
- **A possible root fix, for the owner to decide:** the columns of a group start where its rows start, that is after the shortest text
  that stands before any of its rows. With one plain row in the group nothing changes. I tried it in my own copy (3 lines in
  `AlignEngine::align()` and `measure()`):
```systemverilog
  (* dont_touch = "true" *) logic async_req ;
  (* dont_touch = "true" *) logic async_ack ;
  (* dont_touch = "true" *) T     async_data;
```
  Corpus against c4c3d654: 8 files (all on), 6 (minimums 0), 4 (minimums 0, limit 60), 7 (fixed80, limit 80). 0 unstable, 0 past the
  limit; 600 built texts likewise. At fixed80 with limit 80, 6 files lose 24 padded lines: the wide minimums no longer fit behind the
  attribute. It does not repair the parameter example above, because `.Z` is a plain row. My copy is a trial, not reviewed code.

### Finding 2 (Minor): the first field widens a column its own row can never reach
```systemverilog
    .isolate_i          (a),                   // without the last row: `.isolate_i (a)`
    .c                  (b),
    (* async *) .async_next_phase_o (a2b)
```
The widest first field behind an attribute always ends right of the column it sets. So it pushes the others out and nothing lines up
with it. The text says this, and it is the decided "counts for the type column only". Before, connections and parameters did not have it
for attributes. If the owner is asked about finding 1, ask this too: should a row that cannot reach a column count for it at all?
I did not try that change.

### Finding 3 (Minor): an attribute or comment after a label still counts
```systemverilog
    aaaa                        = 1;
    lab2: (* keep_this_one *) c = 2;
```
This is the legal place for the attribute of a labelled statement (`label : (* ... *) statement`). The same holds for a case item
(`2'd1: (* k *) b = 2;`, `2'd2: /* why */ c = 3;`). Output did not change here. The skill says an attribute "widens nothing, in every
aligner"; that is not true for these lines. Fix the code or say it in the skill.

### The changed detail: a row pushed off counts again from the first column it is back on
**1. Better.** Values of about the same length: the `;` lines up.
```systemverilog
// old                                       // new
  logic a_longer_name = 1;                     logic a_longer_name = 1    ;
  (* keep *) logic b  = 12345;                 (* keep *) logic b  = 12345;
  logic c             = 2;                     logic c             = 2    ;
```
**2. Worse to look at.** One long value behind an attribute pushes every `;` out:
```systemverilog
// old                                       // new
  logic a_longer_name = 1;                     logic a_longer_name = 1                ;
  logic c             = 2;                     logic c             = 2                ;
  (* keep *) logic d  = some_call(aa, bb);     (* keep *) logic d  = some_call(aa, bb);
```
Without the attribute both rules give the right-hand picture. So it is the normal price of a `;` column, not a new one.

**3. The same.** A row that does not reach the `=` column again widens nothing, old and new:
```systemverilog
  logic a_longer_name = 1;
  (* keep *) logic b     ;
  (* keep *) logic much_longer_name_here = 12345;
  logic c                ;
```
**My view: the new detail is better.** The row stands on the `=` column, so a reader expects its `;` in line too. In the corpus it
changes no file.

### Other checks
- Corpus against 8a435c4f: default 0 files; adaptive, minimums 0 and the others I ran 4 files at most, all connections behind `(* async *)`, as the
  text says. The table in the text is true for the settings I ran.
- Tests: 3 regression cases fail on the parent, and the engine test file does not compile there (new fields). `[formatter]` on
  c4c3d654: 868 cases pass; `[scaling]`: 21 pass.
- Time: 4000 to 16000 rows, half with attributes, with and without a limit: about the same as before (largest difference 0.33 s to 0.43 s,
  16000 ports, no limit).
- Skill and contracts text: true, except finding 3. `options.md` does not say what an attribute or a comment before a row does; a user
  reads only that page. One sentence there would help.

## Main's own (recorded only)
- In a connection list a leading comment goes to the line above, also with every aligner off. It then describes the wrong connection:
```systemverilog
    /* in  */ .a(x),                           .a(x), /* in  */
    /* in  */ .long_name(yy),         ->       .long_name(yy), /* out */
    /* out */ .bb(zzz)                         .bb(zzz)
```
  A parameter list keeps it in front.

## How checked
- Corpus: 1376 files; each commit against its parent at default, all on, minimums 0 (no limit, 60, 80), fixed80 at 80, `tab_align`, adaptive.
- Random texts per commit with three older generators, comments and directives put between tokens in 8 kinds of lists, and a new
  generator with attributes and comments before every kind of row, several names, escaped names, comments over lines (600 per commit,
  900 more for commit 3 with limits, 500 for the whole stack). Second run, text and limit checked each time.
- Limits 26 to 60 one by one on a file of rows with comments over lines, commit 3 against its parent.

## Not checked
- The full `ctest`, Windows and macOS. Only the formatter and scaling tests were run, on c4c3d654.
- Finding 1's trial fix beyond the runs named there; finding 2's idea at all.
- Whether the owner saw the statement change when deciding point 1.
