With `tab_align` every column stands on a tab column: a multiple of `indent_size`, counted from the line's indent. It no longer matters which aligner sets the column, or whether the group, a minimum width or the line's own text (`align_adaptive`) decides it.

```systemverilog
// align_adaptive = true, before           // after
    input logic clk_i,                       input   logic   clk_i   ,
    input idx_t rr_i,                        input   idx_t   rr_i,

// before                                  // after
    PRIV_LVL_HS = 2'b10    ,                 PRIV_LVL_HS = 2'b10 ,
    XLEN_32 = 2'b01    ,                     XLEN_32 = 2'b01 ,

    parameter INSTR_CVELW = {...};           parameter INSTR_CVELW   = {...};
```

A `,`, `;` or `)` that ends a section is such a column. Text that ends on a tab column has its `,` right there (`rr_i,`). The `;` of a statement and the end of a last port without a `,` close no section and stay at the text.

**Cause.** Each aligner had its own answer to what stands on the grid: the group's width, only the minimum, the line's own text, or the column after the delimiter. So an enum's `,` stood one column off it, and adaptive ports and declarations were off it altogether. A statement alone in its group had no column at all.

**Change.** One rule in the engine: the text and its blank, rounded up once, from the indent. `GridSnap`, `end_room`, `min_rows` and `option_width()` are gone.

## Output changes in the corpus (1376 files)

Nothing changes without `tab_align` (default, all aligners on, adaptive, minimums 0, adaptive with minimums 0: 0 files each).

| With `tab_align` | Files | Lines that lose padding | gain | move |
| --- | --- | --- | --- | --- |
| minimums 0 | 811 | 16 | 9404 | 5690 |
| minimums 0, adaptive | 1150 | 169 | 22959 | 16104 |
| minimums set | 155 | 27 | 3 | 4199 |
| minimums set, adaptive | 663 | 286 | 74 | 7869 |

**What the 811 files are** (sorted by a script that looks at each line's text, so the numbers are approximate): 7979 of the 15110 changed lines are statements, and in 401 files nothing else changes. Most are a statement alone in its group: `x = 1;` becomes `x   = 1;`. The rest are enum members and other lines ending in `,` (3261), declarations (2069), ports (1292), parameters (492) and connections (17).

**Lines that lose padding.**
- With minimums 0 all of them (16 and 169) are enum members, and the cause is the one above: the old rule put the column *after* the `,` on the grid and kept room for one more indent. `RNE = 3'b000   ,` becomes `RNE = 3'b000,`, because the value ends on a tab column.
- With minimums set and adaptive, 282 of the 286 are the same. The other 4 are the last member's comment: `MuBi16False = 16'h6969   // disabled` gets one blank. Its value runs past the value column, and a comment follows the column only while the field is padded.

## Checked
- A test with all six aligners, adaptive and not, with a minimum and with a limit.
- A new check over the test corpus, "align-off-grid", in every option mix: each aligned token stands on the grid. A hanging parameter list (`#(.A(1),` with the rest below it) counts from its own text.
- 1750 random texts with a limit: no code changed, none newly unstable, no more lines past the limit.
- `[scaling]`.

## Not checked
- Windows and macOS.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

https://claude.ai/code/session_01SJpMDZk4v3TCQeZh9fkAYA
