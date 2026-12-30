# tools

Command-line tools, benchmarks, test drivers and maintenance scripts.
Commands below are run from the repository root.

The C++ tools are CMake targets. Build the one you need:

```bash
cmake -B build
cmake --build build --target lazyverilog-fmt
```

`tests/rtl/hpc60` and `tests/rtl/lazyverilog_formatter_corpus` are in the
repository. The external corpora are fetched on demand with
`scripts/fetch-corpora.sh <name>...`.

| I want to... | Look at |
|---|---|
| format, lint or print a hierarchy from the shell | [Command-line tools](#command-line-tools) |
| check the formatter | [Formatter checks](#formatter-checks) |
| check the wires of `:Diagram` | [Diagram check](#diagram-check) |
| measure speed | [Benchmarks](#benchmarks) |
| test or trace the server | [Server testing and debugging](#server-testing-and-debugging) |
| try the plugin, record demos | [Editor and demos](#editor-and-demos) |
| publish or remove a release | [Release](#release) |

## Command-line tools

All three accept `--version` and `--help`.

### `fmt_file.cpp` → `lazyverilog-fmt`

Formats one file, using the nearest `lazyverilog.toml` above it.

```bash
build/lazyverilog-fmt [-i|--in-place] [--log <log-dir>] [--] <file>
```

- Prints to stdout; `-i` overwrites the file.
- `--log` writes the output of each formatter pass to `<log-dir>`.
- Exit status 2 means safe mode refused the result.

### `lint_file.cpp` → `lazyverilog-lint`

Lints and compiles one file, or every file in a filelist.

```bash
build/lazyverilog-lint [options] <file>
build/lazyverilog-lint -f <filelist.f>
```

- Options: `--lint-only`, `--compile-only`, `--maxerror <n>`, `--nowarn <code>`.
- `--fix`, `--fix-unsafe` and `--fix-interactive` **edit files in place**.
- Exit status 2 when an error remains. `--help` lists the diagnostic codes.

### `rtltree_file.cpp` → `lazyverilog-rtltree`

Prints the module hierarchy under the module in a file.

```bash
build/lazyverilog-rtltree [-f <filelist>] [--reverse] <file>
```

`--reverse` prints the reverse tree (who instantiates it).

## Formatter checks

### `diff_once_twice`

Idempotency check: formats a file once and twice and reports the first pass
whose output differs.

```bash
tools/diff_once_twice <file.sv>
```

- Uses `$LAZYVERILOG_FMT`, else `./build/lazyverilog-fmt`, else `lazyverilog-fmt`
  on `PATH`.
- **Writes** `<name>_1.sv` and `<name>_2.sv` next to the input, and
  **deletes and recreates** `org_log/` and `once_log/` in the current directory.
- Exit status 1 when a pass differs.

### `format_corpus_sweep.py`

Formats every `.sv`/`.svh`/`.v` file under some directories and fails on a
refusal, a crash, a 120 s timeout or a non-idempotent result.

```bash
python3 -I tools/format_corpus_sweep.py --fmt build/lazyverilog-fmt \
    --config <lazyverilog.toml> [--config ...] \
    [--baseline <other-lazyverilog-fmt>] [--summary out.md] [--jobs N] DIR...
```

- Works on copies in a temporary directory.
- `--baseline` also reports files whose output differs from that build; drift
  alone is not a failure.

### `gen_expr_shapes.py`

Writes a formatter fixture with the expression shapes that a syntax coverage
report lists as missing.

```bash
python3 tools/gen_expr_shapes.py <syntax-coverage.md> \
    tests/fixtures/formatter_corpus/w_expr_shapes.sv
```

- **Overwrites** the fixture (pairs already in it are kept).
- The report comes from the `[syntax-coverage]` test, which writes it only when
  `LAZYVERILOG_FORMAT_CORPUS` names external sources:

```bash
scripts/fetch-corpora.sh ibex cva6 cv32e40p
cmake --build build --target lazyverilog-tests
LAZYVERILOG_FORMAT_CORPUS=$PWD/tests/rtl/ibex:$PWD/tests/rtl/cva6:$PWD/tests/rtl/cv32e40p \
LAZYVERILOG_SYNTAX_COVERAGE_REPORT=syntax-coverage.md \
    build/lazyverilog-tests "[syntax-coverage]"
```

### `mutate_formatter.py`

Mutation testing: breaks one formatter classifier at a time, rebuilds the tests
and checks that some test fails.

```bash
python3 tools/mutate_formatter.py [--build build] [--jobs 6] [--only NAME...] \
    [--tests FILTER] [--summary out.md]
```

- **Slow and heavy:** one rebuild of the test binary per mutant.
- **Edits `src/features/formatter_passes.hpp`** and restores it. If a run is
  killed outright, restore from `formatter_passes.hpp.unmutated` beside it.
- The test binary is left built from the last mutant; rebuild before using it.

## Diagram check

### `diagram_check.cpp` → `lazyverilog-diagram-check`

Draws every file of a design as `:Diagram` does, reads the wires back out of the picture and compares
them with slang's elaboration. Exit code 1 when anything differs.

```bash
build/lazyverilog-diagram-check -f <filelist> <dir or file>    # check; --quiet for less output
build/lazyverilog-diagram-check --print [--full] [--width N] [-f <filelist>] <file>    # show the picture
```

CTest runs it on `tests/diagram_check` (`diagram-check-elements`);
`scripts/check-diagram-corpora.sh` runs it on the RTL corpora.

## Benchmarks

### `startup_bench.py`

Cold project-index startup: wall time, CPU time and peak memory over repeated
runs. Use this rather than `index-bench` directly. Needs `index-bench`.

```bash
python3 tools/startup_bench.py [project] [-r 3] [--cpus 0] [--warm|--no-cache] \
    [--trace] [--implicit] [--json] [--label TEXT] [--binary PATH]
```

- A project needs a `lazyverilog.toml` unless `--implicit`. The default project,
  `tests/rtl/opentitan`, has no `lazyverilog.toml` from the fetch: write one (and
  its filelist) first, or pass `--implicit`.
- Without `--implicit`, a cold run (the default) **deletes**
  `<project>/.cache/lazyverilog/index` before each run.
- `--cpus` needs `taskset` (Linux only).
- Use `--trace` with `--cpus 0`; parallel runs garble trace lines.
- See `docs/dev/startup-perf.md`.

### `index_bench.cpp` → `index-bench`

One full project index, without an editor.

```bash
build/index-bench <project-root> [repeat] [--cache on|off] [--implicit]
```

- The shard cache is on by default and is not cleared, so only a run on a fresh
  cache is cold.
- `LAZYVERILOG_TRACE_PERF=1` prints per-file timings.

### `hpc_probe.sh`

Collects node, CPU, memory, project and timing information about slow startup on
a shared or batch node (Linux).

```bash
cmake --build build --target index-bench
tools/hpc_probe.sh <project-root> [outfile]
```

- `BIN=<path>` picks another `index-bench`.
- Writes the report (default `lazyverilog-hpc-probe.txt`) and `runA.*`, `runB.*`
  files in the current directory.
- `index-bench` also writes its shard cache into the project, so the later runs
  in the report may be warm.

### `edit_latency_bench.py`

Replays keystrokes against a real server and times `foldingRange`, `inlayHint`,
`didChange` → diagnostics and, optionally, completion.

```bash
python3 tools/edit_latency_bench.py <project-root> <file> [-n 20] [--gap 0.05] \
    [--cpus 0] [--quiet 5] [--complete-after TEXT [--word get_n]] [--binary PATH]
```

- Default server: `build/lazyverilog-lsp`. The file is not modified.
- `--cpus` uses `taskset`; on Windows, `start /affinity` (comma-separated CPU
  numbers only).
- Check the `workspace/symbol -> N hits` line: 0 means nothing was indexed.
- It times replies, it does not check them. See `docs/dev/edit-perf.md`.

### `lsp_gd_bench.py`

Compares first go-to-definition latency of `lazyverilog-lsp` and
`verible-verilog-ls` on a generated project.

```bash
python3 tools/lsp_gd_bench.py [--modules 4000] [--project DIR] [--lazy-bin PATH] \
    [--verible-root ~/dev/verible] [--verible-bin PATH] [--no-build-verible] [--timeout 120]
```

- **Deletes `--project` if it exists** (default `/tmp/lazyverilog-lsp-bench`),
  then regenerates it. Never point it at a real directory.
- Needs a Verible checkout or binary. Without one built it runs `bazel build`,
  and may `go install` bazelisk.
- Builds `lazyverilog-lsp` with CMake if it is missing.
- Unix only: uses `/tmp` and symlinks.

### `parse_bench.cpp` → `parse-bench`

Times slang parsing and dynamic indexing of every file in a filelist, and
Verible's parser if available.

```bash
build/parse-bench <filelist.f> [--verible-root ~/dev/verible] [--verible-bin PATH] \
    [--build-verible] [--ignore-missing] [--verbose]
```

A missing file stops the run unless `--ignore-missing`.

### `run_parse_bench_opentitan.sh`

Runs `parse-bench` over OpenTitan's `hw/` directory, pinned to one core. Extra
arguments go to `parse-bench`.

```bash
tools/run_parse_bench_opentitan.sh [--verbose]
```

- Needs a configured `build/`, `taskset` (Linux) and network on first use.
- Needs a Verible checkout at `~/dev/verible` (or `VERIBLE_ROOT`); it is not
  cloned for you.
- Clones OpenTitan to `/tmp/lazyverilog-bench/`, builds `parse-bench` and
  Verible's parser, and may `go install` bazelisk.
- Settings: `OPENTITAN_ROOT`, `OPENTITAN_FILELIST` (where the generated filelist
  goes; **overwritten on every run**), `UPDATE_OPENTITAN=1`, `VERIBLE_ROOT`,
  `CPU_CORE` (default 2), `CPU_QUOTA` (via `systemd-run`).

### `make_rtl1k.sh`

Builds a project of about 950 files (cva6 + ibex) for benchmarks and fuzzing.

```bash
scripts/fetch-corpora.sh cva6 ibex
tools/make_rtl1k.sh . <out-dir>
```

Writes `lazyverilog.f` and `lazyverilog.toml` in `<out-dir>`, replacing any there.

## Server testing and debugging

### `lsp_fuzz.py`

Seeded random LSP sessions against the real server; fails on a crash, a
sanitizer report or an unanswered request.

```bash
python3 -I tools/lsp_fuzz.py --server build/lazyverilog-lsp \
    --root tests/rtl/hpc60 --seconds 60
python3 -I tools/lsp_fuzz.py --server build/lazyverilog-lsp --replay fuzz-out/fail-1.jsonl
```

- Other options: `--src DIR`, `--seed N`, `--out DIR` (default `fuzz-out`),
  `--reply-timeout`, `--command-timeout`.
- Write `--server` paths with forward slashes.
- A failure prints the command that replays it (also in the `.txt` report).
- CTest: `lsp-fuzz-smoke`, `lsp-fuzz-replay`. See `docs/dev/fuzzing.md`.

### `test_lsp_fuzz.py`

The fuzzer's own tests, against a fake server (CTest `lsp-fuzz-unit`).

```bash
python3 -I tools/test_lsp_fuzz.py
```

### `test_lsp_client.py`, `test_lsp_proxy.py`

The tests of `lsp_client.py` and `lsp_proxy.py`. They need no server build and are not CTest tests.

```bash
python3 tools/test_lsp_client.py
python3 tools/test_lsp_proxy.py
```

### All Python tests

```bash
python3 -I -m unittest discover -s tools
```

Runs every `tools/test_*.py`; no server build is needed. Use `python` on Windows.
The end-to-end smoke tests below are not part of it.

### `lsp_proxy.py`

Sits between an editor and a server and logs every JSON-RPC message.

```bash
python3 tools/lsp_proxy.py <logfile> <server-cmd> [args...]
```

Use this command line as the editor's server command. It **overwrites**
`<logfile>` and `<logfile>.stderr`.

### End-to-end smoke tests

Each drives a real server and needs `--binary`. Each is also a CTest test.

```bash
python3 -I tools/<script> --binary build/lazyverilog-lsp
```

| Script | CTest name | Checks |
|---|---|---|
| `autoinst_smoke.py` | `autoinst-smoke` | `[autoinst]` config, the code action, why a positional list is refused |
| `deep_tree_smoke.py` | `deep-tree-smoke` | deeply nested code under a small stack limit ends neither the server nor the lint CLI |
| `diagram_smoke.py` | `diagram-smoke` | `lazyverilog.diagram`: unsaved edits, modules from the index, a broken buffer |
| `implicit_project_smoke.py` | `implicit-project-smoke` | a workspace folder with no `lazyverilog.toml` |
| `include_completion_smoke.py` | `include-completion-smoke` | `` `include `` completion after files appear or go |
| `inlay_refresh_smoke.py` | `inlay-refresh-smoke` | when `workspace/inlayHint/refresh` is sent |
| `rename_smoke.py` | `rename-smoke` | rename across a project, and its refusal |

`autoinst`, `implicit_project` and `rename` also take `--timeout`.

`signature_help_smoke.py` (CTest `signature-help-smoke`) asks for `signatureHelp` at every marker
of a fixture, so it also needs the fixture and the library it calls into:

```bash
python3 -I tools/signature_help_smoke.py --binary build/lazyverilog-lsp \
    --fixture tests/fixtures/signature_help/tb.sv \
    --filelist tests/fixtures/signature_help/lib_pkg.sv
```

## Editor and demos

### `run_clean_nvim.sh`

Starts Neovim in a throwaway profile that installs LazyVerilog through lazy.nvim,
to test the documented installation.

```bash
tools/run_clean_nvim.sh [file-or-directory...]
```

- Needs bash 4.4 or newer, `nvim`, `git` and network. It installs the published plugin, **not**
  this checkout.
- `LAZYVERILOG_LSP=<path>` uses a local server binary.
- `LAZYVERILOG_KEEP_PROFILE=1` keeps the temporary profile;
  `LAZYVERILOG_NVIM_PROFILE=<dir>` reuses a fixed one.

### `record/`

Records the Demos-page GIFs and screenshots from a real Neovim. Requirements and
details are in [record/README.md](record/README.md).

```bash
python tools/record/scenes.py --list
python tools/record/scenes.py <scene>...    # or --all; output in tools/record/out/
python tools/record/scenes.py --install     # overwrites files in assets/videos and docs/public/screenshots
```

## Release

> **These two act on GitHub and on git remotes.** Read the script, and try
> `--dry-run`, before a real run. Both need `git` and an authenticated `gh`.

### `release.sh`

Commits the release note, **pushes** the current branch, starts
`release.yml`, watches it and pulls the resulting commit. CI publishes the
GitHub Release; the VS Code Marketplace upload stays manual.

```bash
tools/release.sh [--version vX.Y.Z] [--dry-run] [--no-commit] [--no-push] [--no-watch]
```

- Write `docs/releases/vX.Y.Z.md` first.
- It asks before pushing and before starting the workflow.
- `--no-push`, `--no-commit` and `--no-watch` still start a real release. Only
  `--dry-run` avoids publishing.
- `--dry-run` still asks, but only prints the git and workflow commands.

### `remove_release.sh`

**Deletes** a GitHub Release, the tag on `origin` and the local tag. Hard to undo.

```bash
tools/remove_release.sh [--version vX.Y.Z] [--dry-run] [--yes] \
    [--keep-remote-tag] [--keep-local-tag]
```

`--yes` skips the confirmation. `--dry-run` still lists releases through `gh` and
asks, but only prints the delete commands.

## Parts of other tools

Not run by themselves.

| File | Used by |
|---|---|
| `cli_project.cpp`, `cli_project.hpp` | `lazyverilog-lint` and `lazyverilog-rtltree`: find the config, index the filelist |
| `lsp_client.py` | the LSP client of the smoke tests, `lsp_fuzz.py` and `edit_latency_bench.py` |
| `fake_lsp_server.py` | the stand-in server of `test_lsp_fuzz.py` |
