A macro after a declarator's name belongs to the name.

```systemverilog
// before                                  // after
  logic a          `KEEP      ;              logic    a `KEEP    ;
  my_t             bb, c `ATT ;              my_t     bb, c `ATT ;
```

**Cause.** The parser took the last word before the `,` as the first declarator's name, macros included. So `` `KEEP `` was the name and `a` widened the type column. On a later declarator (`` c `ATT ``) the first word was the name already.

**Change.** One question for every declarator and port: the last word that is no macro, past the type. A macro is the name only where no word can be (`` my_t `NM; ``, `` logic `CAT(a, _q); ``). `declared_type_end()` is the one place that says where the type ends, with its qualifiers, net type and modport (`` rand pkg::t `NM; ``, `` virtual my_if.mp `NM; ``), for declarations and ports alike.

## What it cannot tell
In a port or a net with a single word, `` input a `KEEP ``, the word may be the type (`` input my_t `NM ``) or the name. It is read as the type, as before.

## Output changes in the corpus (1376 files)
None, in 8 settings, `tab_align` among them. The form does not occur there.


## Checked
- New rows in the parser's own test (variables, body ports, header ports) and a formatting test.
- 600 random texts with a limit: no code changed, none newly unstable, no more lines past the limit.

## Not checked
- Windows and macOS.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

https://claude.ai/code/session_01FgJFLnQfoeGEDsaZ3tzDYT
