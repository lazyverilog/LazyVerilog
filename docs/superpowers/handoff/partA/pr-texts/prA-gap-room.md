Once one line of a group has a `=` or an unpacked dimension, every name leaves room for the blank before it, in every aligner.

```systemverilog
// before                                  // after
  input  logic aaaa   ,                      input  logic aaaa    ,
  input  logic b   [2]                       input  logic b    [2]
```

**Cause.** Three rules for one question. Declarations did this already, and `options.md` documents it for them. Port lists counted the blank only for the lines with a `[`, so a `[2]` could stand right after the widest name. Enums counted it only while some value had a width on its line.

**Change.** The documented rule, for all. The engine loses `GapRoom` and the second width it kept for each field. With `align_adaptive` a line without the `[` or `=` leaves no blank, as before.

An enum's `enum_name_min_width` is now the name's alone (`CellSpec::min_text`), and the engine puts the blank on top of it. A minimum for the value (`enum_value_min_width`) is a column every member has, so every member leaves the blank before it, also in a list where none has a value.

## What gets worse
In a port list with one unpacked dimension, every `,` moves right by one column. In the corpus this is the whole change with minimums 0.

## What stays
`int a  ;` beside a longer name whose initializer is broken over lines keeps its second blank: the `=` of that line is in the column, too. Without the blank the widest name's own `=` stood one column right of the others.

## Output changes in the corpus (1376 files)

| Setting | Files | Lines that lose padding | gain | move |
| --- | --- | --- | --- | --- |
| default, all aligners on, adaptive | 0 | 0 | 0 | 0 |
| minimums 0 | 39 | 0 | 1 | 1704 |
| minimums 0, limit 60 | 28 | 2 | 2 | 492 |
| minimums set | 28 | 0 | 0 | 1625 |
| wide minimums, limit 80 | 19 | 5 | 0 | 427 |
| adaptive, `enum_name_min_width = 14`, no value minimum | 0 | 0 | 0 | 0 |

Measured with the enum fix, against the parent of this change. The lines that move with minimums set are nearly all ports of the same kind.

## Checked
- New tests for ports, enums and declarations, and for the enum's name minimum. Two older port expectations moved by one column, and the tightness check accepts the blank.
- 1500 random texts with a limit: no text changed, none newly unstable, no more lines past the limit.

## Not checked
- Windows and macOS.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

https://claude.ai/code/session_01SJpMDZk4v3TCQeZh9fkAYA
