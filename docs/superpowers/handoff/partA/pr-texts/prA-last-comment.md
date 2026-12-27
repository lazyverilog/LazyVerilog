The trailing comment of a list's last element, which has no comma, now follows the column in every list, and only where the row does.

```systemverilog
// before                                  // after
    .a  (xx), // a                             .a  (xx), // a
    .bb (y ) // b                              .bb (y )  // b

  output logic [7:0] data_o, // data         output logic [7:0] data_o, // data
  input logic pop_i  // pop                  input logic pop_i // pop       (adaptive, minimums 0)
```

**Cause.** Port lists and enums handed the comment to the alignment engine; connections and modport signals did not. And the engine placed it two columns after the text also where the row had run past its column.

**Change.** All four hand it over, and the engine leaves it as spaced where the row's text reaches past the column.

## What gets worse
A list of one element has two blanks before its comment, `.TRANS_STABLE (0)  // ...`, as a port list of one already had.

## Output changes in the corpus (1376 files)

| Setting | Files | Lines that lose padding | gain | move |
| --- | --- | --- | --- | --- |
| default | 0 | 0 | 0 | 0 |
| all aligners on | 45 | 0 | 5 | 69 |
| minimums 0 | 44 | 0 | 5 | 67 |
| adaptive | 28 | 58 | 0 | 2 |
| adaptive, minimums 0 | 86 | 123 | 0 | 0 |
| wide minimums, limit 80 | 41 | 0 | 4 | 58 |
| `tab_align` | 44 | 0 | 1 | 71 |

## Checked
- A new test for all four lists, shared and adaptive; it fails on the parent. Four older expectations lose the extra blank.
- 600 random texts with a limit: no text changed, none newly unstable, no more lines past the limit.

## Not checked
- Windows and macOS.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

https://claude.ai/code/session_01SJpMDZk4v3TCQeZh9fkAYA
