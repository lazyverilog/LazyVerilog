# One alignment engine (part A) - design

Source: `docs/superpowers/handoff/A-align-engine.md` (the audit draft: current code, mapping, risks). This file
adds the owner's decisions, which win over the draft. Base: main after part B (comment break API) and part C
(`block_level`). Line numbers in the draft are d63b323's; find the code by name.

## Model

As in the draft: a **row** is one rendered line owned by at most one aligner; it has a **lead** (text before the first
cell, never padded) and **cells** (an anchor token by role plus the field before it). A **group** is a run of rows with
the same owner, scope and level. One engine computes every column with `AlignField`
(`width(own) = adaptive ? max(min, own) : widest`) and writes `align.enabled` / `align.target_column`. An aligner is a
list of `CellSpec`s; it holds no loop over tokens and no token classification.
`yield_line()`, `lines_to_give_way()` and `shift_column_anchored_lines()` stay as they are.

## Decided behaviour (owner, 2026-12-24/25)

Each is its own commit after the refactor, with a test that fails before it.

- **A1** `port_declaration.section5_min_width = 0` means "no minimum" only: ANSI port commas align then too.
- **A2** Every aligner ends a group at a comment line and at a blank line. (The draft's "blank lines break nothing"
  is out.) A trailing comment ends nothing.
- **A3** The body of a loop's `begin` aligns like any block; `inside_control_begin` goes.
- **Label** A statement label ends no group and keeps no line out:

  ```systemverilog
  a          = 1;
  bbbb       = 2;
  s1: cc     = 3;
  dddddd     = 4;
  ```

  Rule: the label is the row's lead, exactly as `assign ` and a case item's label are today. Its width counts in the
  row's extent (lead + field). No new case: `LabelColon` joins `CaseItemColon` in the lead. A `case` item label keeps
  today's behaviour (it already is a lead), so both labels follow one rule. With `align_adaptive` each row keeps
  its own lead and field. This overrides the item-parser spec ("a statement label with LabelColon still splits it").
- **Second ANSI port column writer** is deleted; ports get their columns from the engine alone. A port whose type
  is a `struct`/`union` body stays out and is written as it is.
- **Packed dimension** stays a fixed section: its column stands after the widest type. The `align-loose` invariant accepts
  that shape by the section's definition, not by an exception list; the skill `formatter-alignment-rules` says so.
- **Conditional directive lines** end a group (clang does the same at `#ifdef`).

## Invariants of the refactor

- Every migration task changes no output: corpus in the drift configs, plus every aligner on with `align_adaptive`,
  and `column_limit = 60`. Output changes only in the commits above.
- Alignment never breaks a line. `column_limit = 0` is no limit. Widths are display columns.
- Row ownership and anchors are facts from SyntaxPass / the item parser. New roles: `DeclaratorName`,
  `InitializerAssign`. A new role is an enum value with a `[cst-oracle]` row.
- Engine time is linear in the tokens of a group, give-way rounds aside; `[scaling]` holds.
