<!-- Generated: 2026-05-28 | Updated: 2026-10-23 -->

# lazyverilog

SystemVerilog LSP server in C++ (formatting, lint, go-to-def, references, AutoWire/AutoInst, …). JSON-RPC over stdin/stdout. Config: `lazyverilog.toml`.

## Layout
- `src/` core + `src/features/*.cpp` (one feature per file) — see `src/AGENTS.md`
- `tests/` mirrors features (`tests/test_formatter.cpp` ↔ `src/features/formatter.cpp`) — see `tests/AGENTS.md`
- `docs/` VitePress site (https://lazyverilog.github.io); formatter options in `docs/formatter/options.md`
- `tools/` benches/utilities, `lua/` Neovim plugin, `scripts/` repo maintenance, `vscode/` extension
- Deps (CMake FetchContent): slang, LspCpp (transport, LSP types, vendored RapidJSON), toml++, Catch2

## Build / Test
```bash
cmake -B build && cmake --build build -j$(nproc)
ctest --test-dir build                     # all
./build/lazyverilog-tests "[tag]"          # one feature / "test name"
```
- Windows CI has no POSIX libc: guard POSIX-only calls (e.g. `setenv`) with `#ifdef _WIN32`, tests included.
- No `thread_local` with a non-trivial destructor (patched deps included): MinGW's emulated TLS frees a thread's storage before running them, so thread exit corrupts the heap. Use a mutex-guarded `static` or a trivially destructible pointer.
- Threads are `Thread` (`src/thread.hpp`), never `std::thread`, in `src/` and `tools/`: reading a syntax tree recurses, and the platform's stack (512 KB on macOS) is too small. `main()` of a tool runs on `run_on_thread()`. Guard: `[thread]`.
- A loop over a `shared_ptr` snapshot holds it in a variable first; `for (x : *snapshot())` and `snapshot()->items` read freed memory. Guard: `tests/test_source_guards.cpp`.

## Performance
- Startup: `tools/startup_bench.py [--cpus 0] [--trace] [--warm|--no-cache]`. Report index ms (full CPU and `--cpus 0`), user CPU, maxRSS; report cold/warm/no-cache separately. Compare commits via `index-bench` built in a worktree (`--binary`), same `CMAKE_BUILD_TYPE` both sides. Workers = CPU slice (`src/cpu_budget.cpp`), max 8.
- Edit path: `tools/edit_latency_bench.py <root> <file> [--cpus 0]`. Neovim sends whole-file `foldingRange` + `inlayHint` on every `didChange`, while the parse is still running (`DocumentState::tree` null); requests are serialized (one thread, `Impl::dispatcher` in `src/server.cpp`).
- `provide_folding_range()` uses the token scan only — no AST/cache. Don't add an AST pass. Fold columns are UTF-16 units, excluding `\r\n`.
- `foldingRangeProvider`/`inlayHintProvider` are always advertised `true`; `[folding].enable`/`[inlay_hint].enable` are honored in the handler by returning nothing. Dynamic registration was removed on purpose — don't reintroduce it.
- No AST walks / whole-project merges on request paths; consume published snapshots. Cache merged open-buffer indexes per URI.
- Scaling guards are ratios vs. a structurally identical input, never absolute ms, and measure CPU time, not wall time: `scaling::check()` in `tests/scaling.hpp` (the calling thread's; `scaling::Clock::Process` when the work runs on the indexer's threads). Guards: `[scaling]`, `[folding][scaling]`, `-R config-root-cli-smoke`.
- Details: `docs/dev/startup-perf.md`, `docs/dev/edit-perf.md`, `PERF.md`.

## Project Roots (multi-project)
- Server owns root resolution: `ProjectRootResolver` (`src/project_root.cpp`) walks up to nearest `lazyverilog.toml` (misses cached). No config and no implicit root ⇒ `nullopt`; implicit roots come only from client workspace folders / VCS root (`set_implicit_roots()`, consulted after the toml walk misses, innermost wins), never write into the tree (`IndexCache::open_implicit()` → user cache), never compile by default. Neovim plugin sends no `root_dir`/`root_markers`.
- Per-file inputs: defines/incdirs via `ProjectParseInputs` (`src/parse_inputs.cpp`); every parse path asks per file. No flat `defines_`. One `Analyzer` for all projects.
- Handlers use `config_for(uri)`; there is no session-wide config member. `root_` is just a prefetch hint; never repoint it.
- Index filelist = union of all projects. `[compilation]` = one slang `Compilation` per project filelist (`CompilationSnapshot::groups`, `compile_group()`), compiled sequentially; `CompilationGroup::files` are indices into `CompilationSnapshot::files`. Gate on `config_for(uri)` (publish + `:LintAll`). Debounce is `kCompilationDebounce`; non-debounced callers use `compile_now()`.
- No registered project ⇒ one empty-root fallback group (per-project `SourceLibrary`, all `isDefault`, sorted root order). Fallback chosen only by "did any project register what it compiles". Buffers under no toml join no group.
- Folding projects: `fold_project_root()` accumulates (`Reindex::Deferred`), `apply_project_inputs()` schedules once. `reload_all_projects()` rebuilds all projects in deterministic sorted order on any config save.
- Same-name modules: rank, don't filter. What a unit's name means is `DesignUnits::find()` (`src/design_units.hpp`: `names::nearest_units()` decides, for the resolver too), for every feature; never ask `ProjectNames` for it on the edit path. It and `by_path_proximity()` share `path_proximity_score()` (shared prefix, then depth; ties by path via `ShardStore::sorted_by_path()`, headers first). Scans iterate an ordered list (`nearest_shard_answer()` etc.) — don't add per-scan ranking.
- References/rename: `ProjectFilter` (`src/project_filter.hpp`; completion too) drops places by file; a file is of the project around it and of each project whose filelist names it or what includes it, at any depth, and files in no project are always admitted. The resolver knows of projects only `File::projects`, which ranks same-named units before path proximity.
- `normalize_filesystem_path()` memo: invalidate only on config invalidation and watcher create/delete, never on change.
- Implicit projects (`src/implicit_project.cpp`): scan on its own thread, applied under `projects_mutex_` via `reload_all_projects()` (explicit first, implicit sorted after). Over a limit ⇒ never truncate: ask the user once per session (`ImplicitScanConsent`, `window/showMessageRequest`); yes rescans unbounded, no or a client that cannot ask gives up. Filelist entries inside an implicit root keep the defaults.
- Guards: `[module-proximity]` (assert both directions), `[parse-inputs]`, `[project-root]`, `[implicit-project]`, `implicit-project-smoke`.

## Index Shard Cache
- Shards in `<file's own project root>/.cache/lazyverilog/index`; no project ⇒ `user_cache_directory()/lazyverilog/index`. Header shard lives in the header's project. No on/off switch (`[index].cache` removed).
- Key = content digests (file, includes, defines/incdirs) + how each `include` resolved; never mtime. Digest the bytes the parse read (`DocumentState::parsed_digests`, `IndexCache::digest_source_buffer()`).
- `read_file_text_optional()`: single open (`O_NONBLOCK`) + `fstat`, read `st_size + 1`.
- A file has two shards: its own (filelist parse) and its header shard (built for an includer, keyed on and named by the includer's config, one file per config); `IndexCache::ShardRole` keeps them in separate files. Never store one role under the other's name. A derived header shard is keyed on every file its includer's tree read. Guard: `[cold-warm]` (warm launch == cold launch).
- A file `include`d in N places is one graph and N `names::Shard`s (one per including scope); a class file listed and `include`d in its package is in both, and `Resolver::family()` joins them.
- Validate `file_id`s at read via `Reader::file_id()`, not `r.u32()`.
- Adding a field in `src/syntax_index.hpp` ⇒ update codec in `src/index_cache.cpp` + bump `kFormatVersion` (also for `shard_path()` renames).
- `prune_missing_sources()` runs once per full reindex only (`BackgroundIndexer::full_reindex_generation()`).
- Warm tests must distinguish hit from reparse (see "an unchanged project is served from the shards" in `tests/test_index_cache.cpp`).

## AST vs Index
- Open buffer: live slang `SyntaxTree` is authoritative; derive index facts from it, cache per `DocumentState`.
- Closed/project files: `SyntaxIndex` shards only — no retained ASTs.
- Header declarations live in the header's own shard; resolve through it (`docs/dev/indexing.md`).
- What a name means (references, rename, highlight) is the resolver's answer over name graphs (`names::Graph` in every shard, `src/name_graph.*`, `src/name_resolver.*`, `docs/dev/name-resolution.md`). A new way to write a use is a new expression or role in the graph builder, never a text rule in a feature. Unsure is `Unknown` with a reason, and rename refuses: complete or refused (`[rename-complete]`, `[names]`), within one configuration: what other configurations and includers mean is an accepted limit ("Known limits" in that doc), don't patch its cases one by one.

## Formatter
- Entry: `src/features/formatter.cpp` → `format_source()`. Token-based, idempotent.
- Passes: lexer → Syntax → Macro → Indent (blocks) → Wrap → Spacing → Indent (lines) → Align → BlankLine → render (`run_format_passes()`; Align reads `spaces_before`). A comment's line breaks are WrapPass's, decided by `formatter_breaks.hpp`, the one reader of a comment's kind and role among the passes (guarded). Each pass writes only its own metadata (`SyntaxPass`: Syntax/Topology/CommentFacts; `XPass`: `XMetadata`; lexer: Lexeme/InputTriviaFacts).
- Entry is `format_tokens()` (`formatter_branches.hpp`). A file with conditional directives runs the layout passes (Syntax..Indent lines) once per branch selection (`branch_runs()`), merged per token (first run wins), then Syntax/Align/BlankLine once on the merged stream. Every file with a conditional directive takes branch runs, balanced or not (an open chain closes at end of file, a stray directive is a plain line, a format-off region's hidden directives act as directives); a file without one takes a single run. Inside a run, directives are `branch_resolved`: no per-pass `` `ifdef `` state machines.
- Use `TokenKind`, not regex/string compares. Don't read `input_trivia` in passes (exceptions: comment own-line vs trailing classification; `is_blank_line_boundary()`, which keeps the user's blank lines; `LexemeFacts::ends_source_line`, a lexer-computed fact that the item parser's macro decision (`StructureParser::decide()`) reads, so an unknown macro ending its source line is an item of its own, and that WrapPass reads with no column limit for a line break the user wrote where clang-format keeps one: after a binary operator, before `?`/`:`, after `=`, inside a list (`read_input_breaks()`)).
- Token roles (`SyntaxFacts::role`), bracket kinds (`bracket`) and keyword traits (`keyword_traits()`/`has_trait()`) are SyntaxPass facts; consumers read them. Guard: invariant "consumers do not classify tokens", a lexical check over consumer classes and every free function they reach (bans named predicates, raw `prev_code`/`next_code`, inline `kind_is`/`has_trait` on a `layout_*`/`bracket_owner` neighbour; a read through a variable passes) -- not a proof. A new role is a new enum value, never a boolean; item-dependent roles and facts are the item parser's (`StructureParser`, `formatter_items.hpp`), and no allowlist exempts a consumer predicate.
- Items: SyntaxPass's second step, the item parser (`StructureParser`, `formatter_items.hpp`), decides item boundaries (`starts_item`, `item_first`, `item_parent`, `item_kind`, `item_level`), what a header owns (`item_body`: a block, a brace-less body, an assertion's action), macro statement ends (`StructureParser::decide()` -> `MacroItemEnd`/`MacroLineBreak` on the macro's last token) and the roles that need an item start (`LabelColon`, `CaseItemColon`, `NonblockingAssign`, `ItemComma`/`ListComma`, `DeclarationStart`, `InstancePorts`, ...). A break inside an item is a continuation (`line_continues()`; a line that starts an item continues nothing). It also writes every token's block indentation (`block_level`, `in_outer_unit`) and alone recovers from broken nesting (`closed_frame()`). Consumers read `starts_item`/`item_*`/`member_kind`; they never scan for a statement start or a body's extent. On the merged stream, `SyntaxPass::Items::Skip` recomputes only the index facts (`matching_token`, `enclosing_open`; `item_first` from the copied starts, `item_parent` npos), and `format_tokens()` copies every other fact (roles, bracket kinds, depths, `item_kind`/`item_level`/`item_body`, `block_level`, `starts_item`, `member_kind`, the `in_*` flags) from the run that owns each token.
- One alignment engine (`AlignEngine`, `formatter_align.hpp`) computes every column. An aligner in AlignPass is an `AlignerSpec` (its columns, what ends a group) and a function that measures one row (`AlignRow`) from the item parser's roles; it computes no column. It should classify no token either; seven row readers still do (listed in `docs/dev/formatter-contracts.md`; their decisions belong in the item parser), don't add another. A row the model cannot say extends the model, never the aligner. Guard: invariant "the alignment engine computes every column", a lexical check. Tests: `tests/test_formatter_align.cpp` on hand-made rows.
- Alignment never breaks a line (clang-format style): WrapPass measures every line unaligned; then alignment gives way at `column_limit` -- the lines that would not fit even in a group of their own leave first, then the widest unpadded line that the group's columns push past it, and the rest realign. The engine settles each group to its end in one call (`AlignEngine::rows_that_leave()`), from what a row knows: where its lines end unpadded (`RowLine`, measured by `AlignPass::stand()`). Nothing is rendered for it, there are no rounds and no bound. Don't reintroduce padding prediction in WrapPass. Guard: invariant `align-past-limit`.
- `column_limit = 0` (the default) is no limit; passes compare with `FormatOptions::line_limit()`, never `column_limit` itself. Widths and columns are display columns (`text_columns()`: CJK 2, combining 0), never bytes -- lexer, WrapPass, AlignPass and renderer alike.
- Intended, don't "fix": `begin_newline` also moves `struct`/`union` `{` (not `enum`); `column_limit` includes indent — WrapPass measures with the block indent `IndentPass::run_blocks()` set before it (arithmetic on `block_level` and `in_outer_unit`: no stack, no keyword; guarded), and decides a broken list's line indents itself (`list_indent_rule()`, `WrapMetadata::line_indent`); `IndentPass::run_lines()` only takes them; code after a conditional chain whose branches differ in block depth follows the first branch (as clang-format does).

## Hand-Built JSON
- One escaper: `json_quoted()` / `append_json_string()` in `src/string_utils.hpp`. Escape all < U+0020 (cast to `unsigned char`). Guard: `[json]`.

## Release
```bash
ctest --test-dir build
./tools/release.sh --version vX.Y.Z   # interactive; needs docs/releases/vX.Y.Z.md first
```
- CI builds binaries, bumps lua/vscode version+checksums, tags, publishes. VS Code Marketplace: manual web upload of the `.vsix` at https://marketplace.visualstudio.com/manage/publishers/lazyverilog (no Azure DevOps/PAT).

<!-- MANUAL: -->
