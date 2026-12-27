A port's default value has a section of its own, after the names, as `options.md` says for section 5 and as a variable's initializer has.

```systemverilog
// before                                  // after
  output reg q = 1       ,                   output reg q   = 1       ,
  output reg abc         ,                   output reg abc           ,
  output reg a = 1, b = 2                    output reg a   = 1, b = 2
```

**Cause.** The default was text of the name field: `q = 1` widened the names, and a long default moved the `,` of every port. After an unpacked dimension it counted in no column at all.

**Change.** `set_name_cells()` measures the names and what trails them, for ports in a header, in a body and for declarations. The default stands in section 5 with the unpacked dimension, if there is one.

## Several names on one line
`a = 1, b = 2` keeps `a` in the name section and puts `= 1, b = 2` in section 5 (last line above). It is what declarations do.

## Output changes in the corpus (1376 files)
None, in 11 settings: no header port there has a default.

## Checked
- Tests for header and body ports, fixed and adaptive.
- Random port lists with defaults, dimensions and several names.

## Not checked
- Windows and macOS, before CI.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

https://claude.ai/code/session_01FgJFLnQfoeGEDsaZ3tzDYT
