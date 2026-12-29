<!-- Parent: ../AGENTS.md -->
<!-- Generated: 2026-05-28 | Updated: 2026-05-28 -->

# src

## Purpose
C++ source for the lazyverilog LSP server. Split into server core (root of this directory) and feature implementations (`features/`). All files communicate via shared analyzer, syntax index, config, and document state infrastructure.

## Key Files

| File | Description |
|------|-------------|
| `main.cpp` | Entry point — initializes and runs the LSP server |
| `server.cpp` | JSON-RPC dispatch — routes LSP requests to feature handlers |
| `server.hpp` | Server class interface |
| `analyzer.cpp` | AST construction and traversal over SystemVerilog source |
| `analyzer.hpp` | Analyzer interface |
| `include_search.cpp/.hpp` | Which file an `include` finds, without a parse |
| `index_cache_writer.cpp/.hpp` | Queue and thread that write index shards to the disk; owns their state |
| `shard_store.cpp/.hpp` | The index shards held in memory, who `include`s whom, and what to read again after a change; no lock of its own |
| `background_indexer.cpp/.hpp` | Queue, turns, gates and threads of the background index; what a turn does is the analyzer's |
| `open_documents.cpp/.hpp` | The open buffers and what is known of each (version, edited, failed parse, compiler diagnostics); no lock of its own |
| `module_facts.cpp/.hpp` | Clocks, resets, FIFOs and flop chains of a module, read from its syntax; kept in the index for `:Diagram` |
| `syntax_index.cpp` | Fast symbol lookup index built from parsed AST |
| `syntax_index.hpp` | Syntax index interface |
| `name_graph.cpp/.hpp` | What a file writes: scopes, declarations, uses with what stands before them; one walk, stored in the shard |
| `name_resolver.cpp/.hpp` | What a written name means, over the graphs of the project |
| `unread_names.cpp/.hpp` | Names in text the parse did not look at, and how to write it so that it does |
| `find_references.cpp` | References, rename and highlight locations from the resolver's answers |
| `background_compiler.cpp` | Incremental background parsing service |
| `background_compiler.hpp` | Background compiler interface |
| `document_state.hpp` | Header-only document state tracking (no .cpp) |
| `config.cpp` | Loads and parses `lazyverilog.toml` configuration |
| `user_pattern.cpp` | Every regex a user writes in the config (format markers, lint names, AutoFF): engine, flags, too-expensive matches. No `std::regex` in `src/` |
| `config.hpp` | Configuration structs |

## Subdirectories

| Directory | Purpose |
|-----------|---------|
| `features/` | One file per LSP feature/command (see `features/AGENTS.md`) |

## For AI Agents

### Dependency Flow
1. `main.cpp` → initializes server, loads config
2. `server.cpp` → dispatches JSON-RPC to feature modules
3. Features depend on: `analyzer`, `syntax_index`, `background_compiler`, `config`

### Working In This Directory
- Add new LSP commands in `features/`, register them in `server.cpp`
- `document_state.hpp` is header-only; keep it so
- Config changes: update `config.hpp` struct + `config.cpp` parser + `lazyverilog.toml` + `docs/formatter/options.md`

### Testing Requirements
- Feature tests live in `../tests/test_<feature>.cpp`
- Run: `ctest --test-dir ../build`

### Common Patterns
- JSON-RPC over stdin/stdout
- Config reloaded on every `workspace/didChangeConfiguration`
- Per-document request config (`[format]`, `[lint]`, `[autoff]`, ...): per file, via
  `LazyVerilogServer::config_for(uri)`.  There is no session-wide config member.
- Parse inputs (defines, `+incdir+`): per file, via `ProjectParseInputs`.  There is
  one `Analyzer`; do not add a flat `defines_` member back.
- Config search: walk up from the opened file to the nearest `lazyverilog.toml`
  (`ProjectRootResolver`).  `rootUri` is only an eager-indexing hint; nothing per file
  depends on it, and the Neovim plugin no longer sends one.
- Project module lookup: `ProjectIndexSnapshot::find_module(name, asking_file_path)`,
  never `module_by_name.find()` directly.  A feature that instead *scans* the project's
  files by name orders them with `by_path_proximity()` first and keeps taking the first
  match; same scoring function, same rule.  Do not write a by-name scan over an
  unordered candidate list.  The index is a union across open projects
  and SystemVerilog module names are global, so the asking file is what breaks a tie.
  Pass the querying document's `normalized_path`; passing a URI silently scores every
  candidate zero and disables the tie-break.  It ranks and never filters -- a module
  with one declaration resolves from anywhere, including shared IP under no root.

## Dependencies

### Internal
- All features depend on `analyzer.hpp`, `syntax_index.hpp`, `config.hpp`, `document_state.hpp`

### External
- slang — SystemVerilog parser
- LspCpp — JSON-RPC transport and LSP types (vendors RapidJSON)

<!-- MANUAL: -->
