Two things that stand between rows were invisible to the aligners. Both now end a group.

```systemverilog
// before                                  // after
  logic a         ;                          logic a   ;
  int   bbb    = f(a, b) + // why            int   bbb = f(a, b) + // why
                 x;                                      x;
  my_t  dddddd    ;                          my_t dddddd    ;
  int   e      = 1;                          int  e      = 1;
```

- **The later lines of a broken row** end the group in every aligner that goes by lines: declarations and ports in a body. Statements did this already.
- **A `verilog_format: off` region** counts as a comment line, and so ends a group of statements, but not of declarations or ports.
- **A `` `define `` over several lines** counts as the directive it is. A one-line one ended a group of statements already.

Lists (header ports, connections, enums, modports) go by element and stay as they are.

**Cause.** `rendered_lines()` left out every line of verbatim text, and `align_lines()` skipped the later lines of the row before.

**Change.** Every rendered line is there, and each line that is no row says in one place (`break_of()`) what it ends.

## Output changes in the corpus (1376 files)

| Setting | Files | Lines that lose padding | gain | move |
| --- | --- | --- | --- | --- |
| default | 0 | 0 | 0 | 0 |
| minimums 0 | 5 | 5 | 0 | 38 |
| minimums 0, limit 60 | 28 | 56 | 13 | 114 |
| minimums 0, limit 80 | 12 | 25 | 1 | 114 |
| minimums set | 4 | 0 | 0 | 41 |
| default minimums, limit 60 | 0 | 0 | 0 | 0 |
| default minimums, limit 80 | 2 | 0 | 2 | 3 |

Lines lose padding where a declaration's neighbours are broken, too: it is a group of its own then.

## Checked
- A test for regions, `` `define `` and broken rows, in statements, declarations and body ports. Two older expectations changed by the rule.
- The tightness check takes a later line of a broken row as the end of a block now.

## Not checked
- Windows and macOS, before CI.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

https://claude.ai/code/session_01FgJFLnQfoeGEDsaZ3tzDYT
