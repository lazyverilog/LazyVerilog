# One alignment engine (part A) - plan

Spec: `docs/superpowers/specs/2026-12-25-formatter-align-engine-design.md`; code map:
`docs/superpowers/handoff/A-align-engine.md`. Branch `refactor/align-engine`, on main after parts B and C.

## Global constraints

- CLAUDE.md "Formatter" and `.claude/skills/formatter-alignment-rules`. No case-by-case exceptions.
- Tasks 1-9: zero output change (drift, 0 refused, 0 non-idempotent). Task 10: one commit per behaviour, test first.
- Each migrated aligner deletes its old code in the same task: never two writers for one column.
- `[formatter]`, `[invariants]`, `[align-oracle]`, `[cst-oracle]`, `[scaling]` green after every task.

## State at the start (2026-12-26, main 1ec2601)

- Started ahead of all other work on the owner's word; bugs found on the way are recorded in `handoff/ALL-OPEN.md`, not fixed.
- The label rule is done (#316): `LabelColon` is a lead already. Task 10 only keeps its tests.
- `AlignPass` is at `formatter_passes.hpp` 4810; the audit's line numbers are older, find the code by name.
- #341 and #346 touch the formatter and are about to merge; neither touches `AlignPass`.

## Pull requests (owner approved 2026-12-25)

Tasks 1-9 and the guard/docs part of 11 are ONE refactor PR with no output change. Each behaviour of task 10 is its own small
PR after it, in the order listed. Review each task when it is done. A finding blocks a merge only if valid code
gets worse than main; what main does too goes to `handoff/ALL-OPEN.md` and is fixed in a PR of its own.

## Tasks

1. Engine core (`src/features/formatter_align.hpp`): `CellSpec`, `AlignerSpec`, rows, groups, columns; unit tests on
   hand-made rows (widest, adaptive, minimum, snap, fixed section, delimiter with no extra gap, lead). Not wired.
2. Parser roles `DeclaratorName` / `InitializerAssign`, written once; `[cst-oracle]` rows; resolve `classify_named()`
   against `declares_variable()`. Nothing reads them yet.
3. modport -> spec.
4. enum -> spec.
5. instance -> spec.
6. statement -> spec; the nine exclusions become ownership facts. Loop bodies and labels stay out as today (task 10).
7. var_declaration -> spec; delete its private declaration walks.
8. port, non-ANSI -> spec.
9. port, ANSI -> spec; delete the second writer. If a shape's output must change because the two writers disagreed, stop
   at zero drift and move that change to task 10.
10. Behaviour, one PR each: second-writer leftovers; A1; A2; A3; label rule (label on the first, middle and last line,
    with and without `align_adaptive`, beside a case item label and `assign`). Read every changed corpus file of the
    small sets, group the large ones by shape; list all changed expectations for the PR body.
11. `align-loose` accepts the fixed packed section; guard "aligners do not classify tokens" (no `kind_is` / `prev_code` in
    `AlignPass` specs); mutants for the new roles; docs (`docs/formatter/options.md`, `docs/dev/formatter-contracts.md`,
    CLAUDE.md, the skill).

Then a whole-branch review by an agent that wrote none of it, PR, CI on every platform, squash merge.

## Order after the refactor PR (2026-12-26)

1. `fix/type-name-end` (#358) goes before the refactor.
2. The refactor PR keeps the older ANSI port loop, untouched.
3. The give-way rule asks the engine which rows are one group: `lines_to_give_way()` ends a run at a line without columns, so a
   short port after a port broken over lines, or after a comment line, gives way as if it were the widest.
4. Then `wip/ansi-second-writer.patch` (removes the older loop; repairs `P [3]`). Before 3 it makes two corpus ports worse
   (alu_wrapper.sv, perf_counters.sv, fixed widths, limit 60). Sort its random differences by shape first.
5. The remaining behaviour changes, one PR each.
