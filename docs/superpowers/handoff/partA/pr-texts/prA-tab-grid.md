With `tab_align` every column stands on a tab column: a multiple of `indent_size`, counted from the left margin. It no longer matters which aligner sets the column, or whether the group, a minimum width or the line's own text (`align_adaptive`) decides it.

```systemverilog
// align_adaptive = true, before           // after
    input logic clk_i,                       input   logic   clk_i   ,
    input idx_t rr_i,                        input   idx_t   rr_i,

// before                                  // after
    PRIV_LVL_HS = 2'b10    ,                 PRIV_LVL_HS = 2'b10 ,
    XLEN_32 = 2'b01    ,                     XLEN_32 = 2'b01 ,

    parameter INSTR_CVELW = {...};           parameter INSTR_CVELW   = {...};
```

A `,`, `;` or `)` that ends a section is such a column. Text that ends on a tab column has its `,` right there (`rr_i,`). The `;` of a statement and the end of a last port without a `,` close no section and stay at the text. Two more `,` have no column, with or without `tab_align`, and stay there, too: the one of a connection (`.clk_i,`, `.a (b),`), and the one of a modport line with several names (`input   a, bb,`). The second is open; it would change output without `tab_align`.

A line under a hanging list or a broken statement starts at no tab column itself. Its columns stand on the grid all the same:

```systemverilog
    sub #(.A            (1  ),
          .LONG_NAME    (22 ),
          .BB           (333)) u ();
```
A minimum width counts from the line's indent, and the column is then rounded up.

**Cause.** Each aligner had its own answer to what stands on the grid: the group's width, only the minimum, the line's own text, or the column after the delimiter. So an enum's `,` stood one column off it, and adaptive ports and declarations were off it altogether. A statement alone in its group had no column at all.

**Change.** One rule in the engine: the text and its blank, rounded up once. `GridSnap`, `end_room`, `min_rows` and `option_width()` are gone.

## Output changes in the corpus (1376 files)

Without `tab_align` nothing changes in the corpus (default, all aligners on, adaptive, minimums 0, adaptive with minimums 0: 0 files each). Three rare forms do change without it:
- A statement alone in its group, with `lhs_min_width = 0` and a comment over two lines before its `=`, gets padding after the comment. Other minimums did this already (a known bug: the comment's width counts as text).
- An enum with an escaped name and `assignment_operator_spacing = "none"` keeps its blank.
- An adaptive enum member whose `=` starts a line has one blank less before its `,`.

| With `tab_align` | Files | Lines that lose padding | gain | move |
| --- | --- | --- | --- | --- |
| minimums 0 | 811 | 16 | 9402 | 5690 |
| minimums 0, limit 80 | 828 | 20 | 11809 | 5971 |
| minimums 0, adaptive | 1150 | 169 | 22957 | 16104 |
| minimums set | 159 | 32 | 8 | 4208 |
| minimums set, adaptive | 664 | 291 | 79 | 7878 |

Measured against the parent of this change.

**What the 811 files are** (sorted by a script that looks at each line's text, so the numbers are approximate): 7976 of the 15108 changed lines are statements, and in 401 files nothing else changes. Most are a statement alone in its group: `x = 1;` becomes `x   = 1;`. The rest are enum members and other lines ending in `,` (3262), declarations (2069), ports (1292), parameters (492) and connections (17).

**Lines that lose padding.**
- With minimums 0 all of them (16 and 169) are enum members, and the cause is the one above: the old rule put the column *after* the `,` on the grid and kept room for one more indent. `RNE = 3'b000   ,` becomes `RNE = 3'b000,`, because the value ends on a tab column.
- With minimums set, 27 of the 32 and 282 of the 291 are the same. 5 in each are later lines of a broken statement or lines like them, whose text now ends on a tab column (`mem_req_data [IcachePort] = '0;`). The other 4 are the last member's comment: `MuBi16False = 16'h6969   // disabled` gets one blank. Its value runs past the value column, and a comment follows the column only while the field is padded.

## Checked
- A test with all six aligners, adaptive and not, with a minimum and with a limit.
- A new check over the test corpus, "align-off-grid", in every option mix: each aligned token stands on the grid. No exception.
- 2800 random texts with a limit: no code changed, none newly unstable, no more lines past the limit.
- `[scaling]`.

## Not checked
- Windows and macOS.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

https://claude.ai/code/session_01FgJFLnQfoeGEDsaZ3tzDYT
