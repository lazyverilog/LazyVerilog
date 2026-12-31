<!-- Parent: ../AGENTS.md -->
<!-- Generated: 2026-05-28 | Updated: 2026-07-29 -->

# tests

## Purpose
Unit and integration tests for all lazyverilog LSP features. Uses Catch2 framework. Each feature has its own test file. `test_main.cpp` is a placeholder entry point — do not add test cases to it.

## Key Files

| File | Description |
|------|-------------|
| `test_main.cpp` | Catch2 placeholder entry point (no test cases here) |
| `scaling.hpp`, `test_scaling.cpp` | The helper every `[scaling]` guard measures with |
| `test_formatter.cpp` | Formatter pass tests — idempotency and correctness |
| `test_formatter_align.cpp` | The alignment engine (`formatter_align.hpp`) on hand-made rows |
| `test_lint.cpp` | Linter/diagnostics tests |
| `test_config.cpp` | Config loading and defaults tests |
| `test_autoff.cpp` | Auto flip-flop connection feature tests |
| `test_definition.cpp` | Go-to-definition tests |
| `test_references.cpp` | Find-all-references tests |
| `test_rename.cpp` | Symbol rename tests |
| `test_diagram.cpp`, `diagram_trace.hpp` | `:Diagram`; the trace reads the wires back from the drawn characters |
| `diagram_check/` | RTL on which `lazyverilog-diagram-check` must find 0 differences (ctest `diagram-check-elements`) |
| `test_module_facts.cpp` | Clock, reset, FIFO and flop chain recognition |
| `test_syntax_index.cpp` | Syntax index lookup tests |
| `test_completion.cpp` | Completion tests |
| `test_connect.cpp` | Auto-wire / auto-connect tests |
| `test_folding_ranges.cpp` | Folding range tests |
| `test_filelist.cpp` | Filelist (`.f`) parsing and resolution tests |
| `test_path_uri.cpp` | Path / URI normalization tests |
| `test_index_cache_writer.cpp` | The queue of shard writes: reservations, one writer at a time, stop |
| `test_document_sync.cpp` | Document sync / incremental update tests |
| `test_lsp_features.cpp` | General LSP feature integration tests |
| `test_macro_role.cpp` | Macro role code action: body -> role mapping, the `lazyverilog.toml` edit, when it is offered |
| `test_inlay_hints.cpp` | Inlay hints tests |
| `test_declaration_text.cpp` | How hover and signature help write a declaration, the same for an open and a closed file |
| `test_argument_hints.cpp` | Argument names on calls in class code; fixtures show each hint in place as `«name:»` |
| `test_signature_help.cpp` | Signature help for `new(`, `super.new(` and method calls; cursors are `/*@...*/` markers, shared with `tools/signature_help_smoke.py` |
| `test_opentitan_benchmark.cpp` | OpenTitan corpus parse/index benchmark (hidden `[.benchmark]` tag) |
| `test_formatter_invariants.cpp` | Formatter invariants and option contracts over a corpus (`docs/dev/formatter-contracts.md`) |
| `rtl_format_sweep.cpp` | Large-scale formatter performance sweep against real RTL |
| `cli_process.hpp` | Shared cross-platform subprocess helper for CLI smoke tests |
| `lint_cli_smoke.cpp` | `lazyverilog-lint` binary smoke test (drives the built binary against `demo/`) |
| `rtltree_cli_smoke.cpp` | `lazyverilog-rtltree` binary smoke test (drives the built binary against `demo/`) |
| `test.sv` | SystemVerilog fixture used by tests |

## For AI Agents

### Running Tests
```bash
# All tests
ctest --test-dir ../build

# Single feature (by tag)
../build/lazyverilog-tests "[config]"

# Single named test
../build/lazyverilog-tests "config: missing file returns defaults"
```

### Working In This Directory
- New feature → add `test_<feature>.cpp`, register in `../CMakeLists.txt`
- Mirror `src/features/<feature>.cpp` with `tests/test_<feature>.cpp`
- Performance guards (`[scaling]`) use `scaling::check()` from `scaling.hpp`: a ratio of CPU time between two inputs of one shape, never wall time or absolute ms. Show that a new guard fails with its fault put back
- Tags: use `[<feature>]` Catch2 tag on each test case
- Do NOT add cases to `test_main.cpp`

### Testing Requirements
- Tests must pass before merging
- Formatter tests must verify idempotency (format twice, result unchanged)

### Common Patterns
- Catch2 `TEST_CASE("name", "[tag]")` structure
- SV fixture strings inline or loaded from `test.sv`

## Dependencies

### Internal
- All test files link against the lazyverilog static library built from `../src/`

### External
- Catch2 — test framework

<!-- MANUAL: -->
