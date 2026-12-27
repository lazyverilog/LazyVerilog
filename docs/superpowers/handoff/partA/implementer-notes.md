# Alignment engine, behaviour changes: implementer's notes (2026-12-27)

For someone who has not seen this work. `S` = `/tmp/claude-0/s/766661785213/scratchpad`, `A` = `S/partA`.
**Added at the handoff:** the old session's scratch folder is gone; `partA/setup.sh` rebuilds what matters. The binaries `fmt-*` and the old
branches are gone too. The stack was moved onto #387's commit and pushed with the same trees: `next/align-points` (tip 06c5916e = 6c87f4d9
below) and `next/port-default` (e6bbd364 = 8417fa28 below). `STATUS.md` has the new ids.

## What it is about
The formatter's six column aligners (statements, ports, declarations, connections, enums, modports) share one engine:
`src/features/formatter_align.hpp` (`AlignEngine`). The aligners (`AlignPass` in `src/features/formatter_passes.hpp`) only read rows.
The refactor changed no output and kept every difference between the aligners as an option. The owner then decided the differences:
`S/partA-decisions.md`, 20 points, its header holds the later corrections. Each point removes an option.
Rules for the code: `CLAUDE.md` "Formatter" and `.claude/skills/formatter-alignment-rules/SKILL.md`.

## Branches and commits
Worktree `A/wt-ansi`. Base: `up/lead` = e5c8608e (PR #384). All commits below are in one line, oldest first.

| Commit | Branch that ends there | What | Reviewed | ctest (Linux) |
| --- | --- | --- | --- | --- |
| 30aa236b | | point 12, modport signal without a direction (PR #385) | yes, as 4d7c3351 | 4d7c3351 passed |
| 9ae6d85c | | point 4, adaptive columns at the minimums | READY, as d10d54a1 | d10d54a1 passed |
| 9189739b | | point 9, the last element's comment | READY | passed, 2326 |
| 16784130 | `s5/stack` | point 2, room for the group's `=` or `[` | one finding, mended in 604f1afa | fails alone, see 4b1efacf |
| 4b1efacf | | renames one test; fold into 16784130 | no | passed, 2327 |
| 6a48de83 | `s5/tab-grid` | `tab_align`: every column on the grid | two findings, mended in 6c87f4d9 | passed, 2328 |
| 79696db4 | `s5/names` | point 11, a macro after a name | **no** | only through 6c87f4d9 |
| 604f1afa | | enum name minimum; fold into 16784130 | **no** | only through 6c87f4d9 |
| 6c87f4d9 | `s5/fixes` | grid from the left margin; fold into 6a48de83 | **no** | passed, 2331 |
| 8417fa28 | `s5/wip-port-default` | **wip**, point 14, a port's default in section 5 | **no** | **not run**; formatter tests pass |

- 16784130 alone breaks ctest: a lone `[` in a test's name makes ctest read the test list wrongly. Never push it without 4b1efacf.
- Folding 604f1afa into 16784130 will conflict: 6a48de83 lies between and changed the same lines of `align_enums()`. In 16784130 the lines
  still have `option_width()` and `.snap`.
- `[formatter]`, `[invariants]`, `[align-oracle]`, `[cst-oracle]`, `[items]` passed on every commit from 6a48de83 on; `[scaling]` on 6c87f4d9.
- Older branches (`s2/*`, `s3/*`, `s4/*`, `old/*`) are superseded. s2/grid and s2/row-alone (points 3 and 7 as first built) are rejected.

PR texts (`S/prA-*.md`): `modport-direction`, `fixed-sections`, `last-comment`, `gap-room` (point 2 with the enum fix), `tab-grid` (with the
left margin), `macro-after-name`. Missing: point 14.

## Point 14: what is missing (8417fa28)
- ctest, a PR text, a review.
- A corpus example. No header port of the corpus has a default, so 0 files change at 11 settings. `cv32e40p/scripts/riscv_isa_formal/verif/io.sv`
  is a port list without its module; wrapped in `module m(...)` it shows the effect well: `dmem_req_we   = '0,` and `is_sstep      = '0,` line up.
- One thing the owner has not seen: several names on one line. `a = 1, b = 2` keeps `a` in the name section and puts `= 1, b = 2` in section 5.
  It is what declarations do. An unpacked dimension stays in the name section there (`s [2] = '{0, 1}, t`), as before.
- Side effect: a dimension after a macro name gets its blank and column (`` `CAT(a, b) [2] ``). Finding 21 and 22 of `S/partA-findings.md` look
  mended by it; I did not check either.
- `set_name_cells()` is the one function for ports and declarations. A comment before the `,` of a port now counts as text the `,` moves
  past, as for declarations.

## Point 10: what ends a group (not started)
Owner's rule: the later lines of a broken row end the group; a `verilog_format: off` region counts as a comment line, so it ends a group of
statements only. The three `ends_at` lines stay as they are.
- **Where:** `AlignPass::align_lines()`. `if (rows.empty() || line.first > covered)` is what hides the later lines today. Let a covered line count,
  as `BreakForeign` whatever it starts with. A later line that starts with a comment must not become `BreakComment`, or it ends no
  declarations.
- **Reaches** statements, declarations and body ports. Lists (header ports, connections, enums, modports) go by element and not through
  `align_lines()`. The recommendation says "for all"; for lists I would ask first. The owner's table says that nothing ends a list's group.
- **Traps.** `covered` is also what a comment over several lines makes (`x = 1 /* a` / `b */;`): decide on a test whether that is a broken row.
  The region's tokens are passthrough; look at how `RenderedLine`s are built before you trust that they appear in `lines`. Two rows on either side of a region need
  the break even if no line is there. The invariant `align-loose` (`check_tightness()`) has its own idea of a block and will need the rule.
- **Expected effect:** none at the default. Without a limit few files (only values the formatter breaks anyway); with 60 or 80 many
  declarations. I would expect a hundred files or more: measure early and tell the owner.

## Point 19: which line leaves at the limit, F+W (not started)
Rule: lines that would not fit even in a group of their own leave first, all at once; then the widest, as now.
- **Where:** `AlignEngine::rows_that_leave()`, before its walk. For each row `measure(i, i + 1)` and `past_limit()` on its lines; insert it into `left`
  if one is past. Then the walk runs as it does, on the ranges between.
- **Traps.**
  - `measure()` is not free of effects: it clears the asks of a field that starts right of its column (`asked_.row(i)` set to `none`). After
    the test of a row alone its asks must be set again, as the loop after `text_start(...) > before[0]` does.
  - "Does not fit alone" is not quite "fits in no group". Behind an attribute, or with a type over several sections (`stretch`), a row alone can
    stand further right than in a group. Such a row must not leave for that. Test it with `/* c */ a = ...` beside a row at the indent.
  - `settle()` and `above_` are for lines that move with a token of another row (hanging lists). They are used after the walk, not in it.
  - Linear: one measure per row is O(cells) if `asked_.over(i, i + 1)` is. The guard is `[scaling]` "align engine, rows leaving one by one".
- **Expected effect** (`S/partA-decisions.md`, point 19, measured on an older base): nothing without a limit. Kept lines: 66955 for 66684 at limit 80 with
  minimum widths, about equal elsewhere; the lines past the limit do not change.

## How I measure
Formatter binaries are `A/fmt-NAME`. Those that matter: `tr` (point 9), `s5` (16784130), `tg` (6a48de83), `nm` (79696db4), `en` (604f1afa), `lm` (6c87f4d9),
`pd` (point 14). Corpus: `S/corpus` (cv32e40p, cva6, ibex), 1376 files.

| File | What it does |
| --- | --- |
| `A/bt.sh WORKTREE "FILTER" [LINES]` | builds tests and formatter, runs the tests that match; stops if the build fails |
| `A/bf.sh NAME` | builds the formatter in wt-ansi, copies it to `fmt-NAME` |
| `A/ctq.sh COMMIT...` | queue: checks out, builds and runs the full ctest in `A/wt-ct`; results in `A/ctq.txt`, build log `A/ctq.log`. Name commits by id or branch, not `HEAD~1` |
| `A/exp/cmpc.py A B CFG...` | formats the corpus with both, prints how many files differ, keeps those that were compared in `A/t/cmpc/CFG` |
| `A/exp/cdiff.py A B CFG [N]` | needs cmpc.py first; diffs, and lines that lost, gained or moved padding |
| `A/exp/kinds.py A B CFG N` | needs cmpc.py first; sorts the changed lines by kind (by regex, approximate), N examples of lines that lost padding |
| `A/exp/rnd4.py KIND SEED N A B` | random valid texts, with a limit; kinds v s i e p h m (variable, statement, instance, enum, body port, header port, modport). Counts unstable outputs, lines past the limit, differing files (kept in `A/t/r4KINDSEED`). `rnd0.py` is the same without a limit |
| `A/corner/validb3.py`, `validh3.py` | the generators `rnd4.py` loads (`h` uses validh3) |
| `A/exp/red1.py` | shortens a text by lines while one line stays past the limit in B only |
| `A/t/gridchk.py FMT CFG` | lines with an attribute whose columns are off the grid |
| `A/upd.py FILTER` | rewrites expected texts of failed checks to the output; read the diff after |
| `A/prt.py`, `A/restack.sh`, `A/pick.py` | write a PR text with its footer; rebase a stack; cherry-pick with a test's place |

Settings are `A/cfg/*.toml`: `default`; `all`; `adaptive`; `zero` / `zeroad` (minimums 0, fixed / adaptive); `min` / `minad80` (minimums set); `ename`, `enamefix`, `ezname`
(`enum_name_min_width = 14` and no value minimum); `tab`, `tabad`, `tabmin`, `tabminad` (`tab_align`); a number at the end is the limit.
**The settings I had before missed the review's finding 1**, for in each of them the name and the value had a minimum together. Vary one option at a time.

"0 files at default" needs saying each time, but it proves little: all `align` options are off by default.

## Doubtful, or not said before
- **`min` setting.** Point 2 with its fix moves 1625 lines in 28 files by one column when minimums are set, nearly all ports of one header kind. I had no
  row for it before; it is in the text now.
- **Lists of enum members without values, with a value minimum:** every member now leaves the blank before the value column, so names wider than the
  minimum push the `,` one further than on main. 76 files at `min` against 79696db4. It follows from "a minimum is a column every member has"; the owner has not seen it.
- **`CellSpec::gap` changed its meaning** in 604f1afa: the blank every row leaves, anchor or not. Specs of ports, declarations and connections no longer set it;
  the rows do. The modport spec still sets it on the direction.
- **The last member's comment beside a rounded `,`** (4 lines, `tab_align`, adaptive): `, // enabled` stands two columns right of `16'h6969 // disabled`.
- **Point 11 cannot tell** `` input a `KEEP `` from `` input my_t `NM ``. It takes the word for the type.
- **Negative indents** and the left margin: the engine uses a plain `%`. I read the places that set `base_indent` and found none that goes below 0, but there is no assert.
- **Random texts, kind h, seeds 95 and 501**, hold texts that are unstable on parent and new alike. I did not look into them; probably the known format-off bug
  (finding 23).
- A `measure()` mark ("off its column") can be out of date after a group splits: finding "A split group..." in `S/partA-findings.md`. No formatted text shows it.
- Finding 33 (a modport line with several names has no `,` column) is new and open. Finding 3 (`int a  ;`) stays by decision of the rule, not by oversight.
- Windows and macOS were never run for any of these commits. No `tools/mutate_formatter.py` run either.
- `git stash` holds one entry of part-b. It is not mine.
