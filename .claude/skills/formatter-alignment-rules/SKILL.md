---
name: formatter-alignment-rules
description: The owner's decided rules for lazyverilog formatter column alignment (var/port/enum/modport/instance/statement aligners, align_adaptive, min widths, the space before "," and ";", which syntax each aligner owns, column_limit). Read before changing any aligner in src/features/formatter_passes.hpp, before answering a formatter alignment issue, or before editing alignment docs in docs/formatter/options.md.
---

# Formatter alignment rules

Decisions the owner made (2026-12-17 to 2026-12-20). Follow them; ask the
owner before changing any of them. Facts about the code are as of origin/main
8f7117b and may move; check the code before relying on a line number.

## Design intent

- **Delimiters are aligned.** With `align = true` and `align_adaptive = false`,
  the `,` / `;` of every line in a group share one column (var, port, enum,
  modport). This is intended, not a bug. A request to turn it off (issue #223)
  is a feature request, not a defect.
- **No extra gap before a delimiter.** The column is "widest item", not
  "widest item + 1": the widest item has its delimiter attached, shorter items
  are padded to it. Applies to every aligner, both `,` and `;`, adaptive and not.
  ```systemverilog
  int a;
  int b;
  int c;

  STATE_UDP_RX_HEADER        ,
  STATE_UDP_RX_DISCARD       ,
  STATE_UDP_RX_PAYLOAD_HEADER,
  ```
- **align_adaptive = true:** the columns stand at the min widths, in every
  aligner. A field longer than its own moves only the columns it runs into; those
  after it line up again. A line with no value attaches its delimiter directly
  (`NAME,`) where no minimum pads it.
- **Configured min widths are always honored.** Only the implicit +1 gap goes;
  padding up to `section*_min_width`, `enum_*_min_width` etc. stays.
- **The last element's trailing comment**, with no `,` before it, stands where
  it would after one, in every list -- but right after the text where a row is
  past its own column (adaptive).
- **The blank before `=` and before a port's `[2]`**: once one line of the group
  has the `=` or the `[`, every name leaves room for the blank, in every aligner
  (not with `align_adaptive`, where each line has its own).
- **A line with a value** keeps its delimiter after the value column:
  `A       ,` / `BBBB = 1,`.
- **A port's default** stands in section 5, as an unpacked dimension does; the
  names keep their column: `q      = 1,`. With a dimension, section 5 starts at
  the `[` and holds both.
- **A macro after a name** (`` logic a `KEEP; ``) is text of the name's field, on
  the first declarator as on a later one. With no word that can be the name, the
  macro is it: `` my_t `NM; ``.
- **`0` for a min width means only "no minimum"**, as for every option. It never
  selects a different mode.
- **Fixed sections (verible style).** A declaration line is a fixed section
  record: type, packed dimension, name, initializer. A line with no packed
  dimension still leaves that section's width, so the packed dimension of
  every line stands in one column after the widest type:
  ```systemverilog
  input  alu_op_e       op_i,
  input  logic    [7:0] a_i,
  ```
  Not ibex style (dimension right after its own type). The tightness
  invariant allows a section column to start at the previous section's widest.
- **`tab_align`: every column stands on the grid** (owner, 2026-12-27), whether
  the group shares it, a minimum sets it or, with `align_adaptive`, the line's own
  text, and for a line alone. The `,`, `;` and `)` that end a section are columns,
  too: `input   logic   clk ,`, but `data,` where the text ends on the grid. No
  exception by aligner. A statement's `;` and the end of a last port close no
  section, nor does the `,` of a connection (`.clk_i,`, `.a (b),`). A column is its
  text plus its blank, rounded up once. The grid counts from the left margin, also
  under a hanging list; a minimum counts from the indent, then rounds up.
- **What ends a group** (owner, 2026-12-27): a comment line and a directive
  (`` `ifdef ``, `` `include ``) end a group of statements, but not of declarations,
  ports, connections, enum members or modport members. A blank line ends none.
  A line of another kind and another indent end statements, declarations and
  body ports, and so do the later lines of a row broken over lines: the rows around
  them are no neighbours. A `verilog_format: off` region counts as a comment line, a
  `` `define `` over several lines as a directive. Nothing ends a list's group but
  the list and a line that gives way.
- **Alignment never breaks a line** (clang-format style). WrapPass measures
  every line unaligned; AlignPass then gives way at `column_limit`: the
  lines that would not fit even in a group of their own leave first, all at once
  (owner, 2026-12-27), then the widest overflowing line of the group, and the rest
  realign, until every line fits (`AlignEngine::rows_that_leave()`). Do not reintroduce padding
  prediction in WrapPass. `column_limit = 0` (the default) is no limit.

## What each aligner owns

`docs/dev/formatter-contracts.md` ("Align oracle") has the table the align
oracle checks; these edges are settled:

- **Declarations belong to `var_declaration`**, also with `const`,
  `automatic`, `static` or `var` in front: the `statement` aligner does not
  take `const int c = 1;` as an assignment.
- **`statement` takes covergroup lines shaped like assignments:** coverpoint
  `bins` / `ignore_bins`, cross `bins b = binsof(...)`, and `option.x = ...` /
  `type_option.x = ...`.
- **A loop's body is a block like any other:** `statement` aligns the
  assignments in the `begin` of a `for`, `foreach`, `while` or `repeat`, too.
- **A comparison is not an assignment:** `size <= 8` in a constraint or a
  `randomize() with {...}` is never aligned as `<=`.
- **A port whose type is a `struct`/`union` body** (`input struct packed
  {...} p`) is left out of port alignment and written as it is; the other
  ports align. Its members are a block one level in from the port, and
  `var_declaration` aligns them. Not split between the two aligners.
- **A field counts for a column only from where the column starts.** What
  stands before a row and is no part of it -- an attribute
  (`(* keep *) logic a;`) or a comment, also after a label -- widens nothing, in
  every aligner. The row joins its neighbours' columns where it lands on them,
  and a field that starts right of its column widens nothing, the first one
  included. Columns and minimums count from the indent, always; the grid from the left margin. Where
  every row of the group has such text, a column stands further right only if
  the fields need it, laid out after the shortest one. A comment over several lines inside a
  row is the same: its last line moves its own row only. A label and `assign `
  do belong to the statement and count, on top of `lhs_min_width`.
- **A modport signal with no direction of its own** (`c,` on its own line after
  `input a, // x`) is one field over the direction and signal columns, as an
  interface port's type is over direction, type and dimension: its `,` stands
  with the others.
- **Several names on one modport line** (`input a, bb,`) are one field, as a
  header port's are: the `,` after the last of them stands in the column.

## Known history (do not repeat these mistakes)

- `var_declaration` once had two aligners: a legacy one (default
  `section1_min_width = 0`) and a section aligner gated on
  `section1_min_width > 0` (added in 1bd5937 with no stated reason). The docs
  called the 0 case a "simpler mode" (92b465f, written by Claude). The owner
  never designed such a mode. They were merged into the section aligner in
  #226 (ddf88a7); do not split them again.
- Changing an aligner changes output for many users: list every changed test
  expectation in the PR body, and attach the external-corpus drift
  (`tools/format_corpus_sweep.py --baseline`, grouped by shape; the
  `formatter-drift` workflow posts it on each formatter PR).

## How to work on aligners

- Reproduce with `build/lazyverilog-fmt` and a `lazyverilog.toml` in a scratch
  dir beside the file; show output with `sed 's/$/|/'` so trailing spaces are
  visible.
- Guards to keep green: `[invariants]` (`align-past-limit`, tightness
  `align-loose`, the aligner × mode matrix), `[align-oracle]`, `[cst-oracle]`,
  and with `LAZYVERILOG_FORMAT_CORPUS` set, the same over ibex, cva6 and
  cv32e40p. A new classifier gets a mutant in `tools/mutate_formatter.py`.
- Before saying an option or behaviour is "by design", check `git log -S` /
  `git blame` for where it came from; a doc sentence is not proof.
- Restate any new rule to the owner with examples (equal-length names,
  different lengths, adaptive, min widths, a line with a value) before
  implementing or delegating it.
