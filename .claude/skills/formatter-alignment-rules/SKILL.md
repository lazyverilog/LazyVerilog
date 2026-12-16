---
name: formatter-alignment-rules
description: The owner's decided rules for lazyverilog formatter column alignment (var/port/enum/modport/statement aligners, align_adaptive, min widths, the space before "," and ";"). Read before changing any aligner in src/features/formatter_passes.hpp, before answering a formatter alignment issue, or before editing alignment docs in docs/formatter/options.md.
---

# Formatter alignment rules

Decisions the owner made (2026-12-17). Follow them; ask the owner before
changing any of them. Facts about the code are as of origin/main 23a01cb and
may move; check the code before relying on a line number.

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
- **align_adaptive = true:** each line uses max(min width, its own width), so a
  line with no value attaches its delimiter directly (`NAME,`).
- **Configured min widths are always honored.** Only the implicit +1 gap goes;
  padding up to `section*_min_width`, `enum_*_min_width` etc. stays.
- **A line with a value** keeps its delimiter after the value column:
  `A       ,` / `BBBB = 1,`.
- **`0` for a min width means only "no minimum"**, as for every option. It never
  selects a different mode.

## Known history (do not repeat these mistakes)

- `var_declaration` had two aligners: a legacy one (default
  `section1_min_width = 0`) and a section aligner gated on
  `section1_min_width > 0` (added in 1bd5937 with no stated reason). The docs
  then called the 0 case a "simpler mode" (92b465f, written by Claude). The
  owner never designed such a mode. Decision: one aligner, the section
  aligner as the base; port the legacy behaviours the tests lock in. Work
  started on m8 (Orca worktree `aligner-merge`); check for its PR before
  starting this again.
- The `AlignField` helper is the model for every column:
  `width(own) = adaptive ? max(min, own) : widest`.
- Merging aligners changes output for many users: list every changed test
  expectation in the PR body.

## How to work on aligners

- Reproduce with `build/lazyverilog-fmt` and a `lazyverilog.toml` in a scratch
  dir; show output with `sed 's/$/|/'` so trailing spaces are visible.
- WrapPass estimates the padding an aligner will add
  (`statement_align_padding`). Change both together, or lines break as
  `a` / `;` on separate lines.
- Before saying an option or behaviour is "by design", check `git log -S` /
  `git blame` for where it came from; a doc sentence is not proof.
- Restate any new rule to the owner with examples (equal-length names,
  different lengths, adaptive, min widths, a line with a value) before
  implementing or delegating it.
