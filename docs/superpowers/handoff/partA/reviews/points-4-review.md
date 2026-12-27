# Review: point 9 (9189739b), point 2 (16784130), tab_align (6a48de83)

## 1. Point 9, the last element's comment (9189739b, parent 9ae6d85c): READY
- All four lists hand the comment over; it stays as spaced where the row's text is past its column.
- Corpus, 12 settings: 0 lost, 0 unstable, 0 past the limit, 0 files at default. File counts match the author's table.
- 1200 random texts with trailing comments and 2000 with older generators are clean, with and without a limit.
- By hand: leading comma, directives around the element, broken connection, row behind an attribute, `/* */`, modport `import` and two
  names on one line.
- Worse only as the text says: two blanks before the comment in a list of one.
- `[formatter]` passes; 3 cases fail on the parent. Time as before.

## 2. Point 2, room for the group's `=` or `[` (16784130, parent 9189739b): NOT READY, finding 1
### Finding 1 (Important): adaptive enums gain a blank, and the text says they do not
`align_adaptive = true`, `enum_name_min_width = 14`, from the corpus (3 files, 97 lines; the same with `tab_align`):
```systemverilog
    FIFO_READ_ERR  = 0,                      FIFO_READ_ERR  = 0,
    FIFO_WRITE_ERR,                          FIFO_WRITE_ERR ,
    // before                                // after
```
- The text says "With `align_adaptive` a line without the `[` or `=` leaves no blank, as before". The decision for point 2 says the same.
  The author's settings do not show it, for in them the value has a minimum, too.
- **Cause:** `align_enums()` adds the blank to the minimum itself, for every row, if any member of the whole list has a value
  (`value_column`). The engine knows neither.
- The same scan gives a second oddity: with `enum_value_min_width = 5` and no value in the list, `BBB       ,` moves one column right when
  `enum_name_min_width` goes from 2 to 3, though the name is 3 wide.
- **Root fix:** the enum's minimum is the name's, without the blank. Say that in the cell and let the engine add the blank where it adds
  it to the text: `room_` for a shared field, the row's own `gap` for an adaptive one. `value_column` and the scan's part of it go.
  I did not build this.

### The rest is right
- Ports and declarations do what the text says. The author's file counts match at 6 settings.
- Corpus, 12 settings: 0 lost, 0 unstable, 0 past the limit. 1200 + 2000 random texts are clean.
- With wide minimums and a limit, 5 lines leave their group because of the extra column. The text says so.
- `[formatter]` (875) passes; 6 cases fail on the parent. Time as before.

## 3. tab_align (6a48de83, parent 4b1efacf): NOT READY, finding 2
### Finding 2 (Important): the exception is not right, and it is not the only one
"Always on the tab column" does not hold for a line whose indent is itself no tab column:
```systemverilog
// indent_size = 4, this commit                 // with the fix below
    sub #(.A          (1  ),                        sub #(.A            (1  ),
          .LONG_NAME  (22 ),                              .LONG_NAME    (22 ),
          .BB         (333)) u (                          .BB           (333)) u (
```
- Left, `(` stands at 22 and `)` at 26. Neither is a multiple of 4. Right they stand at 24 and 28.
- The later lines of a broken statement have the same fault, `i]  = 1'b1;` under a hanging index (with the fix `i]    = 1'b1;`). The text does not name them, and the
  new check passes them, for it counts from the line's own indent.
- **Root rule:** the grid counts from the left margin. For every line on the grid that is the same as counting from its indent.
- **Fix**, in `measure()`, after `origin_ = rows_[first].indent;`:
```cpp
if (spec_.grid > 0)
    origin_ -= origin_ % spec_.grid;
```
  Nothing else: the texts already start where they stand, so they are rounded up from there. The exception goes from the text, the docs
  and the check, which becomes `target_column % indent_size != 0`.
- Tried in my own copy: all 876 formatter cases pass with the strict check and no exception. The strict check fails on this commit, at
  hanging lists. Corpus: 4 files change at no limit, 15 at 80, 0 without `tab_align`; 0 lost, unstable or past the limit. 1750 random texts (few with such lines)
  are clean.

### Finding 3 (Minor): what the new check cannot see
It checks the tokens the engine places. A `,` no aligner hands over is not seen:
- several names on one modport line: `input   a, bb,` beside `output  c   ,`;
- a connection without parentheses: `.clk_i,`.

Both stay at the text, as they do without `tab_align`. The skill says "No exception by aligner", so name them there and in the text, or
give them a column.

### The rest is right
- Nothing changes without `tab_align`: 10 settings, 0 files.
- Under `tab_align`, 6 settings: 0 lost, 0 unstable, 0 past the limit. File counts match the table (811, 1150, 155, 663).
- 2500 random texts, with and without a limit, are clean. A row that leaves its group at the limit has no column, as the owner wants.
- A row alone, a minimum, a row behind an attribute, an escaped name and `assignment_operator_spacing = "none"` are on the grid.
- It removes four special cases (`GridSnap`, `end_room`, `min_rows`, `option_width()`).
- `[formatter]` (876) and `[scaling]` pass, 5 cases fail on the parent. Time as before.

## Not checked
- The full `ctest`, Windows and macOS.
- The engine's random row sets on these three commits.
- The fix for finding 1; `[scaling]` with the fix for finding 2.
