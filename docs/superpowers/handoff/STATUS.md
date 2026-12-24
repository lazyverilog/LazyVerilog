# Status of the rename work (PR #301), 2026-12-24 16:40 UTC

Read `2026-12-25-rename-complete.md` and `2026-12-25-owner-decisions.md` first. This says
what one cloud session did after them. The owner stopped it to move the work.

## Where the code is

| Branch | Commit | What |
|---|---|---|
| `kjoonha/rename-complete` (PR #301) | `c236c2a` | unchanged |
| `kjoonha/rename-complete-wip` | `837f223` | one WIP commit on top, the speed work below |
| `origin/main` | `7084dec` | moved by one commit (#302, autofunc); **not merged** into either |

The WIP commit builds (Release, server only). **No tests were built or run on it**, and its
second half was never measured. Nothing was posted on the PR. No reviewer was started.

## Speed: what was measured

`latref.py`, `SEED=9191 N=8`, 4 CPUs, idle machine, one server at a time; find-references in
ms, median / 90 % / max. "walk" is the first half of the WIP commit only.

| | main `d63b323` | PR `c236c2a` | walk |
|---|---|---|---|
| uvm-core | 6 / 20 / 43 | 63 / 546 / 1558 | 24 / 167 / 244 |
| riscv-dv | 9 / 39 / 127 | 158 / 1209 / 2026 | 73 / 509 / 1134 |
| core-v-verif | 21 / 36 / 81 | 94 / 825 / 4656 | 62 / 353 / 3332 |
| axi4_avip | 9 / 16 / 66 | 36 / 130 / 833 | not measured |
| tvip-axi | 5 / 12 / 84 | 16 / 425 / 1297 | not measured |

These are not the numbers of the PR text (another machine and seed).

## Where the time goes (CPU profile)

1. **At `c236c2a`, `find_includer_macros()`**: 93 % of the samples for `get` in uvm-core, 81 %
   for `get_full_name`, 50 % for `i` in core-v-verif. Each closed file parsed for a request
   preprocessed and parsed again everything its package has before its `include`.
2. **After that fix**, for `i` in core-v-verif: `identifier_tokens_at()` 33 % (a walk of the
   tree for every single question), `build_structural_index()` 17 %, parsing 13 %, the
   includer walk 5 %.
3. Files parsed per request: riscv-dv `XLEN` 29 (about 1 s), `supported_isa` 19 (0.5 s).
   Counts of the questions by kind and answer: `results-9191/questions.txt` (first number of
   an answer: 0 target, 1 other, 2 unknown, 3 unresolved; `M` = in a macro call).

## What the WIP commit does

First half, measured ("walk"):
- `IncluderWalk`, `walk_includer()`, `IncluderWalkCache` in `src/analyzer.cpp`: a package is
  preprocessed once to its end, without a parse, and the macros at every `include` are read
  off that. Kept across requests (32 walks). It holds macro texts, no syntax trees.
  Dropped when the watcher reports a file in it (or of the same name), on a reindex, when the
  parse inputs change, and when an open buffer's directive lines differ
  (`directive_lines_hash()`).
- What the walk does not reach (`include` switched off or being typed) still takes the old way,
  `macros_where_included()`.
- `make_state()` uses it for opened headers too, so it also changes the open path.
- `IncluderMacros` now holds `shared_ptr<const IncluderMacro>`.

Second half, compiled only:
- `parse_ahead()` also builds the indexes and the prefetched questions of each closed file, in
  the parallel part (`prepared()`, `prepared_queries`).
- One token walk per file instead of one per question (`DefinitionTreeQueries::in_tree()`).
- A local variable's name is looked for in its own file only, before other files are read
  (`local_target`). A `genvar` declared in a generate loop now counts as local
  (`is_local_variable()`). So a hierarchical use from another file (`top.g[0].i`) is no longer
  looked at, and is missed without a message.

## Lost renames

Sample 9191, `N=11`, 640 renames: 21 are complete on main and refused at `c236c2a`
(`results-9191/compare-main-c236c2a.txt`, lines with `*`). main's result of each was applied
and elaborated with slang (`results-9191/elaborate-lost.txt`): 8 of the 21 give new errors, so
main breaks the code there and only looked complete:

- `record_field` (uvm-core), `rd_sign` (riscv-dv): a macro's own text writes the name.
- `tie_rdrs1_x2`, `rs1_is_signed` (core-v-verif): a covergroup argument given by name.

The other 13 elaborate with no new error. By name, with the place that stops them:

| Name | Stopped at |
|---|---|
| `copy` (uvm-core) | `uvm_pair.svh:121` |
| `build_phase` (tvip-axi) | `tue_component_base` extends a type parameter `BASE` |
| `get` (tvip-axi) | `uvm_registry.svh:596` |
| `get_data_width` (core-v-verif) | `axi_superset_monitor_c.svh:146` |
| `cfg` (core-v-verif) | `uvme_cv32e40p_base_vseq.sv:62` |
| `data` (core-v-verif) | `uvma_cvxif_drv.sv:363` |
| `write` (core-v-verif) | `uvm_analysis_port.svh:132` |

None is fixed. `id` and `imm_is_signed` of the first note come from other seeds and were not
looked at. No "still being read" refusal appeared in this sample; the wait in
`require_everything_read()` (`src/features/rename.cpp`, 2 s) is unchanged.

One rename is partial on both builds: `i` in `uvma_cvxif_assert.sv`, line 101. The missing
places are the properties' own formals `i` (lines 83, 89), which slang's answers give to the
genvar passed in, so it may be the check that is wrong. Not settled.

## Next step

1. On `kjoonha/rename-complete-wip`: build the tests, run the full suite, then time the second
   half with `lat.sh`.
2. Continue with the owner's list: speed near main, the lost renames above, the "still being
   read" refusal, then the fresh independent review, then the report.
3. main has moved, so it has to be merged in; its cache format is still 29, the branch has 30.

## Scripts added

In `rename-scripts/`; they need `S` and the setup of the first note, plus `$S/rs` = a copy of
that folder. `$S/bin` holds the server binaries by tag.
- `lat.sh TAG BIN names..`: the times above.
- `samp.sh SEED BIN TAG`: all five samples, three servers at a time (about 4 minutes a build).
- `lost.py A B names..`: writes main's lost renames as `ren-NAME-lost.json` for `elab.py`.
- `slow.py NAME BIN [top]`: the slowest places of the `lat.sh` sample; `ONLY=index` runs one.
- `prof.sh`: source it, then `prof NAME INDEX TAG` (needs `libgoogle-perftools-dev`; set `BIN`).

The code bases, slang's answers and the binaries are not in git. All scripts ran on Linux
except `defcmp.py`, `horacle.py`, `wrong.py` and `undo_switches.py`, which were not tried.
