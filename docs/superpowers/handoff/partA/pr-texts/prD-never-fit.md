At a `column_limit`, lines that would not fit even in a group of their own leave the group first. More of the others stay aligned.

```systemverilog
// column_limit = 30, section1_min_width = 16
// before                                  // after
  logic a_longer_name;                       logic a_longer_name;
  bus_t           a;                         bus_t              a;
  much_longer_type_t a;                      much_longer_type_t a;
```

**Cause.** The widest line past the limit always left first. `a_longer_name` does not fit behind a type 16 wide, so it leaves in any order. But as long as it stayed, it held the `;` so far right that the widest line left as well, although it fits without it.

**Change.** `rows_that_never_fit()` runs before the walk: a row that fits neither in the group nor alone leaves, all such rows at once. Then the widest leaves, one by one, as before. Each row is measured once more, so the cost stays linear.

## Output changes in the corpus (1376 files)
Nothing changes without a limit.

| Setting | Files | Lines that lose padding | gain | move |
| --- | --- | --- | --- | --- |
| default minimums, limit 60 | 10 | 0 | 10 | 2 |
| default minimums, limit 80 | 104 | 1 | 272 | 406 |
| default minimums, limit 100 | 4 | 0 | 7 | 91 |
| minimums 0, limit 60 | 1 | 0 | 2 | 0 |
| minimums 0, limit 80 or 100 | 0 | 0 | 0 | 0 |

## Checked
- A test on hand-made rows and one on text. One older expectation keeps two more lines aligned.
- `[scaling]`: thousands of rows that leave one by one.

## Not checked
- Windows and macOS, before CI.

🤖 Generated with [Claude Code](https://claude.com/claude-code)

https://claude.ai/code/session_01FgJFLnQfoeGEDsaZ3tzDYT
