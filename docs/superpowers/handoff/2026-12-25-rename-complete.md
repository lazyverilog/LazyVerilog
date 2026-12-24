# Handoff: rename changes every use or is refused (PR #301), 2026-12-25

You continue work that a Windows PC session did. You do not have its conversation. This
branch (`handoff/rename-complete`) only carries this note and the scripts: **never merge
it**. The work is on `kjoonha/rename-complete` = PR #301.

## State

- PR #301, head `c236c2a`, ready for review, mergeable when this was written, not merged.
  All code is pushed.
- CI on `c236c2a`: green on linux-x64, linux-x64-static, linux-arm64, linux-arm64-static,
  windows-x64, darwin-arm64, drift and site-build. darwin-x64 was cancelled with 0 steps (no
  machine), so the run as a whole shows "failure". That one is not a code failure.
- An independent review was running on the PC when this was written. Its branch is
  `kjoonha/review-301` (a temporary CI job; never merge it). Its findings were not there yet.
  They would be written to a file on that PC, so ask the owner for the text.

## Goal and the owner's decisions

The task, in short: a rename never leaves code that no longer compiles without saying so.

- Refuse with a clear message when the use under the cursor is not among the edits, or when
  a known use would not be changed or its owner cannot be told. `prepareRename` and `rename`
  agree.
- Complete the rename instead of refusing where that is small. Otherwise refuse and say in
  the PR what completing it would take.
- Do not refuse renames that are complete on main: signals, ports, parameters, modules,
  instances, local variables, fields.
- Never change a same-named method of an unrelated class.
- Renaming a virtual method without its overrides counts as incomplete.
- Tests first, each failing without its fix; the edits are applied and slang elaborates the
  result. Update the docs where behaviour changes.
- Stay out of the formatter; it is separate work. No issues, releases or force pushes.
- This session was told not to merge. A separate session reviews the PR hard, because the
  owner has no time to.

## What was done

- `find_references_of_declaration()` in `src/analyzer.cpp`: after the index scan, every
  same-named place the index cannot settle goes through the strict go-to-definition lookup.
  A closed file with such a place is parsed for that request only (`kMaxReferenceParses`,
  256). What still has no owner refuses the rename.
- `src/features/rename.cpp`: `prepare_rename()` runs `provide_rename()` itself. Refusals are
  `RenameRefused` with a message for the user.
- `src/syntax_index_shared.cpp`: covergroup arguments are local; a comment that ends in a
  period is not the `.` of a member access.
- Index cache format 30 (main had 29). After merging main it must stay above main's.
- Tests: `tests/test_rename_complete.cpp`, tag `[rename-complete]`, 70 cases.
- Docs: `docs/lsp/index.md`, `docs/dev/indexing.md`, `docs/dev/test.md`.

The PR text has the numbers. The main ones, 640 sampled renames in five code bases: partial
without a message 241 on main, 0 here; complete 284 on main, 505 here. 1,404 complete renames
elaborated with slang, 0 new errors.

## What remains, in order

1. Get the findings of the review of #301. For each one to fix: a failing test first, then
   the fix, and say which test fails without it.
2. If main moved: merge `origin/main` into `kjoonha/rename-complete` (no rebase, no force
   push), check the cache format, run the full suite again.
3. After a change to lookup or index: sample again with a **new** seed, elaborate, and
   compare go-to-definition with main (below).
4. CI green, then report to the owner. Squash when it is merged: the branch has "wip" commits.

## Open questions for the owner

1. **Is the size acceptable?** A small PR was asked for; this changes about 3,400 lines in
   `src/analyzer.cpp`. Only refusing would be smaller, but most class-method renames would
   then be refused.
2. **Is slower find-references acceptable?** Median / slowest: uvm-core 13 / 52 ms on main,
   123 / 4131 ms here. The slowest rename found takes 9 s (`read` in core-v-verif), and the
   editor waits for it.
3. **Are the lost renames acceptable?** Complete on main, refused here: 15 of 284 (all
   methods) and, in the last sample, 22 of 259. Ten of those 22 are fields or values (`id`,
   `imm_is_signed`), which the task asked not to lose. Three are only "the project is still
   being read" on a busy PC.

## Known limits

- Refused although it could be completed: `slices[0].size`, a struct field behind a virtual
  interface (`vif.commit_req.id`), `n.next.next`, the iterator in `find(x) with (x.id)`,
  `f().m()`, a covergroup argument given by name, a receiver only a macro declares, settings
  only an unlisted target uses (`RV32A` in riscv-dv). They need real expression types.
- Files the server is not told about (outside the filelist, or a missing include path) cannot
  be checked, so a rename can still miss uses there without a message.
- A same-named non-virtual method in a subclass joins the override chain, as on main.
- Bug on main too, not touched: after a large (over 64 KB) included file was opened and
  closed, the next edit of its package shows three false syntax errors.
  `header_directives_only()` keeps only the first line of a macro call that spans several.
  Seen with riscv-dv's `riscv_asm_program_gen.sv` and `riscv_instr_pkg.sv`.
- No test needs these six parts: one question per subroutine for arguments and locals
  (`subroutine_lines()`; tvip-axi's `status` is refused without it), the second attempt when a
  file was parsed meanwhile (a race), no other file being asked about a local variable, a use
  that a macro call does not explain, the comment rule in the text check, and the guard
  against bare `name:` identities.

## Build and test

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build -j4
ctest --test-dir build -j4                                   # 1996 tests at c236c2a
./build/lazyverilog-tests "[rename-complete]"
./build/lazyverilog-tests "[references],[rename],[definition]"
./build/lazyverilog-tests "invariants*"
python3 tools/rename_smoke.py --binary build/lazyverilog-lsp
```

- `gh pr` does not work in cloud sessions; use REST, for example
  `gh api repos/lazyverilog/LazyVerilog/commits/<sha>/check-runs`.
- Known flaky under load: `definition: unresolvable identifier stays fast on a large project`
  (absolute time). Run it alone again.

## Checks on real code

The scripts are in `rename-scripts/` beside this note. The PC's results and the built binaries
are not in git; build main and the branch again. The scripts were tried on Windows only
(`list.py`, `doracle.py`, `rencorp.py`, `elab.py`, `wrong.py`, on uvm-core); on Linux check a
small run first.

```bash
export S=/some/own/folder; mkdir -p $S/c $S/out $S/tid; pip install pyslang==12.3.0
get(){ git clone -q https://github.com/$2 $S/c/$1 && git -C $S/c/$1 checkout -q $3; }
get uvm     accellera-official/uvm-core    78c06547a2a0a29b3dc9dcafae62b75b2ff61544
get rvdv    chipsalliance/riscv-dv         29bc7a389e21bd8b4abdf9ad072b9e51e6a0311f
get tvip    taichi-ishitani/tvip-axi       955ca0f1be5265614859e7e187a6e93f41523361
get tvipc   taichi-ishitani/tvip-common    be09036727aac5be4c483536b12e7a1e3c0c8b8b
get tue     taichi-ishitani/tue            37707e3bb066c25c741cde7a9545eda2cf3335f1
get axiavip mbits-mirafra/axi4_avip        86b46171c534dfa5521ecfe9329184d7b0d72898
get cvv     openhwgroup/core-v-verif       f93b9a0e1342c515cc4511d78f6a44dade87ae39
```

Run from the repository root, with `H` the scripts folder, for `n` in uvm rvdv tvip axiavip cvv:

1. slang's answers, once per code base. `list.py` prints include folders, `--`, project files,
   `++`, files to open; `doracle.py` wants the part before `++`:
   `python3 $H/doracle.py $S/out/$n.d.json $(python3 $H/list.py $n | sed '/^++$/,$d')`
2. renames of each build:
   `N=11 SEED=<new> python3 $H/rencorp.py $n <main binary> main`, then `... <branch binary> ren`
3. compare: `python3 $H/rencmp.py main ren uvm rvdv tvip axiavip cvv` (`*` lines are lost or odd
   answers) and `python3 $H/wrong.py ren uvm ...` (edits slang gives to another declaration)
4. apply and elaborate: `python3 $H/elab.py $n 100 $S/out/ren-$n-ren.json`. With `DROP=1` it leaves
   one edit out, as a control that must give errors.
5. go-to-definition and signature help:
   `python3 $H/list.py $n > $S/out/list-$n.txt`, then
   `python3 $H/defcmp.py $S/out/$n.d.json 1200 <main> <branch> -- $S/out/list-$n.txt`
6. times: `python3 $H/latref.py $n <binary> <tag>` on an idle machine

- Seeds used while fixing: 4242, 5150, 6161. Checked with: 7272, 8383. Take a new one.
- Run at most three servers at once. More gives refusals with "the project is still being
  read", which say nothing about the code.
- No `lazyverilog.toml` may lie in a parent folder of `$S` (such as `/tmp`): it makes the
  samples wrong.
- `undo_switches.py` is a list of the 50 parts that were undone one at a time, with the exact
  code each one replaces. Its build step is for the Windows PC and needs rewriting for Linux.
