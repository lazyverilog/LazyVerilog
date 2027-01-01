# Indexing philosophy

LazyVerilog follows the same high-level split used by clangd: **current file
uses AST, cross-file facts use indexes**.

The final goal is to never keep full ASTs for the whole project alive.  The
current/open buffer is parsed into a live `SyntaxTree` so editor requests can
answer from exact unsaved text.  Project files from `.f` are parsed
asynchronously into compact per-file index shards, then exposed through
published index snapshots.

In practice there are three distinct layers:

- **Current request file**: use the live `DocumentState` / `SyntaxTree` first.
  Do not answer current-file facts from `opened_files_index_cache_`; that cache
  intentionally excludes the current URI so stale or duplicate current-file facts
  do not leak into completions, code actions, lint, or references.
- **Other open buffers**: use optional `SyntaxIndex` summaries derived from their
  live AST snapshots.  This preserves unsaved cross-file edits, for example when
  `memory.sv` is open and edited but `top.sv` is the file currently requesting
  AutoInst or named-port completion.
- **Closed/project files**: use background-published `SyntaxIndex` shards from
  the filelist/project cache.  These files should not retain full ASTs.

So a request in `top.sv` should see:

```text
top.sv                -> live AST
memory.sv open        -> other-open-buffer SyntaxIndex summary
alu.sv closed in .f   -> project SyntaxIndex shard
```

Additional rules:

- request handlers should not walk closed project-file ASTs. Find-references and
  rename read the name graphs the shards hold
  ([name-resolution.md](name-resolution.md)). They parse a closed file only where
  its first parse did not look: it writes the name in a branch an `` `ifdef ``
  switched off or in the arguments of a macro nobody defined
  (`kMaxFilesReadAgain`), or it calls a macro that another file of the project
  defines (kept until the file or the definitions change);
- a rename is complete or refused: a use whose owner stays unknown, or a name a
  macro's text writes, is a refusal that names the place
  (`Analyzer::rename_locations()`). A new way to write a use needs a case in
  `tests/test_rename_complete.cpp`;
- whole-design features may build a structural view from the current AST, but
  should use index data for project files.

`opened_files_index_cache_` is keyed by the current request URI:

```text
opened_files_index_cache_["file:///top.sv"]
  = merged SyntaxIndex from other open buffers only
  = excludes file:///top.sv
```

The exclusion is intentional because the current file is already represented by
its exact live AST.

## Locking and snapshot principle

Analyzer maps and caches are protected by `map_mutex_`, but expensive index work
must not run while that mutex is held.  Hold the mutex only long enough to copy
cheap immutable snapshots, such as `shared_ptr<const DocumentState>` values or
already-published `SyntaxIndex` shards, then release it before walking ASTs,
building dynamic indexes, or consulting many shards.

This works because open documents are immutable snapshots: `didChange` replaces
the whole `DocumentState`, and older requests can safely finish against the
state they already copied.  Request paths such as completion, hover,
definition, code actions, RTL tree, and auto-wire should avoid turning
project/open-file indexing into a global serialization point.  If a live
filelist entry already has an index in `ShardStore::files()`, prefer that cached shard
and attach the live `DocumentState` separately for callers that truly need AST
access.

## The stack of a thread that reads trees

The parser, the index, the name graph, the features and slang's elaboration all recurse into
nested code, so the nesting of a file is the depth of the stack that reads it.  What a thread
gets by default differs: 512 KB on macOS, 1 MB on Windows, `ulimit -s` elsewhere.

So every thread of the server and of the tools is a `Thread` (`src/thread.hpp`): `std::thread`
with a stack of `Thread::kStackBytes`; the bytes per level of what was
measured stand above it.  It is address space, not memory; where there is not enough of it (`ulimit -v`), the
thread gets the default size.  It holds over 10000 levels of each construct that was measured; the
parser has no limit of its own for all of them, so code nested deeper than that still ends the server,
which is accepted: no real code comes near.  The thread that handles messages is one as well: LspCpp makes no
workers of its own (the patch in `CMakeLists.txt`), and `Impl::dispatcher` joins its pool.

There is no exception for a thread that reads no tree: an invariant test (`[thread]`) forbids
`std::thread` in `src/` and `tools/`.  `deep-tree-smoke` runs the server and the lint CLI on deep
files, on Linux under a stack limit of 512 KB.

## Current-file structural index cache

Some features need index-shaped facts even for the currently open file: RTL
hierarchy, inlay hints, stale-autoinst lint, and some
automatic code-generation commands.  Those features should call
`get_structural_index(state)` instead of rebuilding the same AST-derived index
manually.

The cache is stored on the immutable `DocumentState` snapshot.  A `didChange`
creates a new `DocumentState`, so cache invalidation is automatic: old requests
can safely finish against the old snapshot while new requests see a fresh cache.
Do not retain full ASTs for closed project files to get similar behavior; closed
files should continue to participate through compact `SyntaxIndex` shards only.

## Port order

`ModuleEntry::ports` lists a module's ports for lookup; for a non-ANSI module that is the order the body
declares them in. `ModuleEntry::port_order` is the header's order, the one positional connections go by
(`PortOrderReader`, `src/port_order.cpp`). Its status says why there is no such order when the header
cannot be read exactly: a conditional or `` `include `` in the list, a macro that writes ports, a parse error,
a port the header does not list. Positional AutoInst refuses then; never fall back to `ports`.

`SyntaxIndex::skipped_modules` are the module names in `` `ifdef `` branches that were not taken, published by
name as `ProjectIndexSnapshot::skipped_module_paths`: a module another file declares under that name is one
of two.

## Shared `include`d headers

A header is not a filelist entry, so it has no shard of its own until something
`include`s it.  The background indexer gives it one: the first worker whose file
pulls the header in claims it and builds its shard.  That shard is built from a
parse of the header **on its own**, not from the includer's tree — a restricted
build of an includer keeps every declaration it finds, so deriving the header's
shard from one produced a copy of that includer under the header's URI.

A header that cannot stand alone (`reads_alone()`) — text it skips without its
includer's macros, a port list, a module opened in one file and
closed in another, a class body a package `include`s — has no tree of its own to
index, and only for those is the shard still derived from the includer that
pulled them in.  The parse itself is the test: a tree, and no error-severity
parse diagnostic.

All of an includer's fragments are derived from **one** walk of its tree, which
`SyntaxIndex::split_by_source_file()` then splits by originating file.  A
restricted build is not a cheaper walk — it visits every node and discards what
it finds — so building one per fragment cost `O(fragments x includer)`, and the
shard it produced was an unfiltered copy of the includer besides.  A package
that `include`s its whole library is the shape that makes both bite: UVM's
`uvm_pkg.sv` pulls in 116 fragments across 86k lines.  See PERF.md round 8.

Splitting carries over the scope context that is not itself file-attributed —
the set of package names and the package-scoped lookup keys — because a class
declared in a fragment is still a member of the package the includer opened, and
nothing in the fragment says so.  Without that, `pkg::cls` resolves in no shard
at all: the includer's own shard holds no entry for the class either.

**The header's shard is where its declarations live.**  Once it stands alone, the
rest of the indexing burst is served a projection of the header holding only its
preprocessor directives, with every other line blanked out (line numbers are
preserved, so a macro still reports the line it is defined on).  Directives are
the part that is genuinely per-includer — what a `` `define `` means depends on
where it expands — while declarations do not vary by includer at all, and
re-reading them once per file costs `O(files x header)`.

Two consequences worth knowing before writing a feature:

- An includer's shard no longer carries the header declarations it mentions.
  Resolve those through the header's own shard in the published snapshot.
- The saving is bounded, not total: the projection can only be installed after
  some file has proved the header stands alone, so that file reads the header
  whole.  It is the only one.  A burst starts behind a **warmup gate** — one
  worker takes the first queued file by itself and the rest wait — so by the time
  the queue fans out the projection is already installed.  The header's bulk is
  read exactly once instead of once per includer, and that does not move with the
  core count or with how loaded the machine is.  The one includer that read it
  keeps the header declarations it mentions -- parameters, typedefs and the
  like -- which duplicate what the header shard holds, not a different answer.
  A file-scope class is the exception: no includer's shard keeps one, whether
  it read the header whole or not, so a class resolves only through the
  header's shard.

  Before the gate the count was whatever the scheduler allowed: measured on a
  four-core box as 1 file on a single-core slice, 9–12 idle, and 35 of 60 under
  CPU contention, which is what made the `[scaling]` guard flaky on a shared CI
  runner (issue #111).

  The gate's cost is bounded at one file: a worker never waits for a second one,
  so a project whose first filelist entry `include`s nothing pays one file's
  parse of lost parallelism and no more.  On a single-worker slice — the HPC
  target — there is nothing to gate and the wait is never entered.  It re-arms on
  every background generation bump, which is what an edited header needs: that
  path drops the header's shard and re-queues every includer, so the projection
  has to be rebuilt before that fan-out is released.

  The gate alone did not quite deliver "exactly once".  Reaching the queued files
  also needs `HeaderTextCache` to keep *offering* the projection, and its
  popularity rule — seed a header at least half the burst's parses pulled in —
  is read while other workers are updating the ratio it is computed from.
  Recording a parse is therefore one critical section covering both the parse
  count and every header's hit count (`HeaderTextCache::record_parse`), and the
  burst's own parse of a header on its own is not charged to the denominator.
  Split, they left the shared header at `hits=1, parses=2` when the gate opened —
  exactly on the threshold — so one worker caught mid-update read `hits=1,
  parses=3`, the header fell off the seed list, and the next file read it whole.
  That put the carrier count at 2 about one burst in 60.

## A file's two shards in the on-disk cache

One URI can hold two indexes in one burst: its **own** shard, as a filelist
entry parsed with its own project's inputs, and its **header** shard, built for
an includer with that includer's inputs.  They differ whenever the file is a
fragment (it parses alone, without the includer's macros and package, to a
different index) or the two inputs differ (a file of one project `include`d from
another).  The published index keeps both, and lookups find either.

When neither holds, both are the same reading, and the index keeps the file's
own (`StoredShard::own_reading`).  The two functions that install a
shard check that, so it does not matter which worker, or which cached file,
brings the second one.

The shard cache (`IndexCache::ShardRole`) stores them as two files, `name.<hash>.idx`
and `name.h.<hash>.<config>.idx`; a header shard is keyed on the includer's
config and named by it, so two projects that include one header with other
defines each keep their own file.  A warm start reads each role from its own
file, with one exception: a filelist entry with the includer's
inputs that stands alone is its own header shard, and the parse path never
builds another, so the warm start reads the own file for it too.

A burst still builds one header shard per header, for the includer that claims
it first.  So an includer of another config has no header shard of its own, on
disk or in memory; on a warm start it is a hit when another hit of that start
brings the header, as another parse did on the cold one.  Otherwise each launch
parsed every includer of the second project again (axi4_avip and core-v-verif
sharing a UVM: 415-438 files instead of 36-68).  The sweep keeps a live file's
header shards of other configs, at most `kHeaderConfigsKept`, newest first.

A header shard derived from its includer's tree is keyed on every file that tree
read, not only on the includer: the macros it used may come from the includer's
other headers (`pa.sv`'s `` `include "ma.svh" ``), and an edit there left the old
reading in the cache.

They used to share one file.  The second write replaced the first, and a warm
start served what was left in both roles, so a restart lost answers a cold
start gave: in core-v-verif, enum members of `uvma_isacov_tdefs.sv` (listed by
the implicit project, `include`d by its package) found nothing after a restart.
The guard is `[cold-warm]`: a warm launch publishes exactly the facts of the
cold one.

A file that changes on disk has every file that `include`s it read again, listed
or not: their shards hold its declarations too.  So are the other headers those
files read, where they can differ now: a fragment has its macros from them, and
some take the changed file themselves (`read_as_header_again_locked()`).  Closing
a buffer that was edited counts as such a change, saved or not: what includes it
has read the buffer.  So after a save the includers are read a second time.
A file that is removed does not.
Often it is back in a moment (a branch switch), and an includer read without it
would no longer be known to need it.  For the same reason a header that nothing
includes any more keeps its shard until the next full index.

## Editing a header: what an unsaved keystroke refreshes

Typing in a header used to queue every file that `include`s it, on every
keystroke, and bump the background generation each time.  That generation is
what scopes `HeaderTextCache` and the directives-only projection built from it,
so each character threw both away and made the resulting storm re-read and
re-preprocess the whole header once per includer.  On a one-core slice that
storm runs on the same CPU the buffer's own parse needs.

Two rules replace it:

- **The fanout waits for the typing to stop.**  `parse_worker_loop()` holds the
  reparsed URIs and fans out once the parse queue has been idle for
  `kLiveShardIdleDelay`, the same deferral the live shard rebuild already used.
- **Unsaved edits reach open buffers; disk changes reach the project.**  Every
  *open* buffer that includes the header is requeued, because it is on screen.
  Closed project files get one requeue between them, enough to re-claim the
  header, and are otherwise left to the save path: the watcher reports the saved
  file and `refresh_changed_extra_files()` re-queues every includer against the
  text that actually reached disk.

The trade is that between an edit and a save, a closed includer's shard reflects
the saved header.  That is consistent with the rest of the model — a closed
file's own text is read from disk too.

## Include directories are resolved once, not per parse

A `SourceManager` is built per parse, and `addUserDirectories()` globs each
configured directory and then canonicalizes every match — a stat per path
component, per directory, on every keystroke and once per project file.  With a
few hundred `+incdir+` entries that dominated the edit path, and on a shared
filesystem each of those stats is a round trip.

The glob now runs once, where the config is set, and the result is handed to
slang as `PreprocessorOptions::additionalIncludePaths`.  Search order is
unchanged: slang tries the including file's own directory first, then these.
A directory added after the config was loaded is picked up on the next config
reload, the same event that already re-parses the project.

## Editing a file that includes a large header

The open-buffer path has its own header cache (`OpenParseHeaderCache`), which
outlives an indexing burst instead of being scoped to one.  Caching the text is
not enough on its own: the text was never the expensive part.  A 214-line module
including a 14 005-line header measured **38.7 ms per keystroke** on one core
against 0.4 ms for the same module without the include, and `fromText()` was
29 ms of a 29 ms `make_state()` — pure lex, preprocess and parse of the header,
re-done for every character typed.

So the edit path projects too, under two conditions:

- **The header is past `kDirectivesOnlySeedBytes` (64 KB).**  Below that the
  exact tree is worth more than the microseconds; the threshold is what keeps
  this change confined to the shape that actually hurts.
- **Its own shard was built from a parse of it on its own**
  (`ShardStore::stands_alone()`).  That is what makes the header's declarations
  recoverable from somewhere else.

Measured on the same case: 38.7 ms → 2.1 ms per keystroke.

An open buffer's includes are claimed too.  The indexer skips an open buffer's
*own* shard because its text is unsaved, but a header's shard is built from the
header, so nothing about it is unsaved.  Two paths had to learn this: the open
buffer's (`index_open_buffer()`), and the closed file's when the buffer opened
while the disk parse was in flight — that one discarded the whole parse, claim
included, and nothing re-queues a file that is now open.  A header only the open
buffer includes therefore earns a shard as well: 38.7 ms → 5.7 ms there, the
difference being that this file's own shard is the discarded one.

Header shards are in **both** snapshots.  `build_extra_file_snapshot_locked()`
listed only `ShardStore::files()`, so `definition_of` and everything else reading that
snapshot could find a header's declarations only through an includer parsed
before the projection was installed — a copy that is not guaranteed to exist.

Two consequences, both pinned by `tests/test_open_header_projection.cpp`:

- The buffer's own tree stops carrying that header's declarations, so features
  answer for them from the header's shard, exactly as they already do for a
  closed file.  Its macros still expand — directives are what the projection
  keeps.
- Semantic diagnostics are unaffected.  `BackgroundCompiler` builds its own
  `SourceManager` and its own trees from the filelist and open-buffer text
  (`background_compiler.cpp`); it never reads `DocumentState::tree`, so it still
  sees every header in full.

`OpenParseHeaderCache` never touches the filesystem.  It follows the same event-driven rule
as the project shards: entries live until `refresh_changed_extra_files()` — fed
by `workspace/didChangeWatchedFiles` — reports the file changed, or until
`Analyzer::close()` drops a header that was open as a buffer, or until a config
reload clears everything.  Nothing stats, nothing polls, so an included header
costs zero metadata calls per keystroke.

The trade is explicit: a client that does not deliver watched-file events keeps
serving cached header text until the project configuration changes or the server
restarts.  Only watched extensions are cached: `watched_extensions()` (the defaults,
every project's `[design].source_extensions`/`header_extensions`, and `.f`/`.vf`)
is also what builds the watcher glob registration in `server.cpp`, so a path the
client is not asked to watch is one the cache refuses to hold.  The server
recomputes the union when projects are folded and re-registers the watchers only
when it changes.

## Reusing shards across launches

Shards are written to `<project_root>/.cache/lazyverilog/index` and reloaded on
the next launch, the way clangd's background index uses
`<project_root>/.cache/clangd/index`.  There is no switch for it, as there is none
in clangd: a directory that cannot be created runs uncached, and a file under no
project caches outside the tree rather than in it.

`project_root` is resolved **per file**, by `ProjectRootResolver` walking up to
the nearest `lazyverilog.toml`, and the directory is chosen per file by
`IndexCacheStorage` — clangd's `DiskBackedIndexStorageManager`, whose whole body
is this:

```cpp
llvm::SmallString<128> StorageDir(FallbackDir);
if (auto PI = GetProjectInfo(File)) {
  StorageDir = PI->SourceRoot;
  llvm::sys::path::append(StorageDir, ".cache", "clangd", "index");
}
```

The same shape applies to how each file is *parsed*.  `ProjectParseInputs`
(`src/parse_inputs.cpp`) answers "which defines and include directories does this
file use", which is clangd's `getCompileCommand(File)` — one index, commands
looked up per file, and a fallback for a file under no known project rather than
a refusal.

Keeping the *storage* and the *inputs* per file rather than the *indexer* is what
makes serving several projects affordable: a second project costs a directory, not another set
of worker threads, another source manager and another copy of the project index.

Two consequences worth stating outright:

- a filelist that reaches into a sibling project writes that project's shards
  under *its* root, so the sweep runs over every directory a burst touched;
- an `include`d header's shard lives beside the header's own config.  A
  verification header shared by two designs is one file in one project, and
  looking for it under each includer's root would miss it from one side and
  write a second copy from the other.

A file with no `lazyverilog.toml` above it has no project, and that is an answer
rather than a reason to guess: `IndexCache::open_fallback()` puts its shards in
`user_cache_directory()/lazyverilog/index`, following the same convention as
LLVM's `llvm::sys::path::cache_directory()`.  Guessing the file's own directory
instead is what used to create `.cache/` beside whatever file was opened.

The one exception is an *implicit project*: a folder the client named (a
workspace folder) or the nearest VCS checkout, registered by the server with
`ProjectRootResolver::set_implicit_roots()`.  The resolver consults it only after
the toml walk misses, innermost root first, and answers with
`ProjectInfo::implicit` set.  That answer changes three things and nothing else:

- storage: `IndexCache::open_implicit()` puts the shards in
  `user_cache_directory()/lazyverilog/i/<hash of the root>`, with a `root.txt`
  naming the folder.  An implicit project never writes into the tree;
- parse inputs: the folder's include path is every directory holding a header
  (`scan_implicit_root()`, `src/implicit_project.cpp`), with no defines.  A file
  that an explicit project's filelist names keeps the defaults, so it parses
  exactly as it did before implicit projects existed;
- compilation: none.  `config_for()` gives an implicit file the session
  defaults, and no `CompilationGroup` is made for the folder.

The scan runs on its own thread and is applied under `projects_mutex_` through
`reload_all_projects()`, which folds explicit projects first and implicit roots
after, in sorted order.  A folder past the scan's limits is given up rather
than truncated: half a design indexes as a design with dangling instances.

The file list is kept up to date by scanning again, never by editing the list: one
copy of the rules, and the result is what a fresh start finds.  A scan that finds
the same files, headers and include path (`ImplicitScan::same_project()`) changes
nothing; any other goes through `reload_all_projects()`, which the shards make cheap
(opentitan, 3992 files: 40-70 ms for the scan, 0.6 s until the index is back).  Headers count
because a file may already `` `include `` one that appears.  Who asks for a scan:

- `rescan_for_files()`, for a path that a watcher event or a `didSave` names and whose
  presence on disk disagrees with the list.  A batch is one scan, and requests during a
  scan are one more after it (`ScanWorker::requested` / `served`);
- `refresh_implicit_projects_for_rename()`, which also waits for it.  Events are not
  enough: Neovim on Linux offers no file watching, and a directory that is moved or
  deleted has no event for each of its files;
- `lazyverilog.rescan`, which rebuilds even when nothing came or went.

What a scan sees and nothing indexes (`headers` no file includes, `others`: `.inc`, `.vp`,
`.svp`) is what `not_indexed_for_rename()` hands to a rename. For a root with a
`lazyverilog.toml` it lists the tree there and then, with the same function
(`ImplicitScanLimits::explicit_root`), for the sources the filelist leaves out.

When a `lazyverilog.toml` appears at or above an implicit root, the next
`reload_all_projects()` drops the root and deletes its `i/<hash>` directory.

A shard is reused only when everything it was built from still holds:

- the file's own contents;
- the defines and include directories, which change what a parse of an
  unchanged file *means*;
- every file it pulled in through `` `include ``;
- **how each of its `` `include ``s resolved**, including the ones that resolved
  to nothing.

That last one is not a digest, and cannot be.  A digest answers "did the file I
read change".  An `` `include `` that now finds a *different* file changes
nothing anyone hashed: the includer is untouched and the header it used to find
is still there, byte for byte.  Two ordinary ways to hit it — writing a header
that a file already `` `include ``s, which is the usual order to work in, and
adding a header to a directory earlier in the search order, which is what an
override directory is for.  So the decision is recorded next to the digests, and
the preload re-runs slang's search (`SourceManager::readHeader`'s order: absolute
as written, system includes against system directories of which the parse path
configures none, otherwise the including file's own directory then the configured
include directories in order).  Memoized on (directory, spelling, is_system),
which keeps it a handful of stats per burst rather than one search per directive
per file.

The key is a **content digest, never mtime**.  On a shared or batch-scheduled
filesystem mtime produces false hits as well as false misses — clock skew
between nodes, attribute caching, and a fresh checkout or rsync resetting
stamps.  Hashing costs one read of a file that was about to be read anyway.

Two consequences for anyone touching the index:

- **Header shards are cached too, and a stale one invalidates its includers.**
  Skipping a file's parse skips the only thing that would have built its header
  shards, so a hit is only usable when the headers it recorded are hits as well.
  A header that did not stand alone was sharded from *an includer's* tree, so
  that includer is recorded as one of its dependencies — nothing inside the
  shard says so.
- **Anything a shard does not store is lost across a restart.**  `SyntaxIndex`
  fields that a build *derives* (`module_by_name`, `port_by_name`, the
  `source_file_ids` reverse table) are rebuilt on load with the same first-wins
  rule the build uses.  Fields that a build *decides* — the package-scoped
  lookup maps — are stored, because a shard on its own cannot re-derive them;
  this is the same reason `split_by_source_file()` carries them.

Adding a field to any indexed entry means updating `src/index_cache.cpp` and
bumping `kFormatVersion`.  The entry structs are size-frozen with
`static_assert` so that this cannot be forgotten: a dropped field would
otherwise show up as a symbol that resolves before a restart and not after.
Changing how shards are *named* (`shard_path()`) needs a bump as well, or every
shard under the old naming is stranded where nothing will read or rewrite it.

Two more things that are easy to get wrong:

- **Digest the bytes the parse read, not the file.**  `store_shard_in_cache()`
  takes its digests from `DocumentState::parsed_digests`, filled while the
  `SourceManager` still holds what slang loaded.  Re-reading the file to hash it
  afterwards keys a shard built from one set of bytes on the digest of another
  whenever the file moves in between — a false hit no later launch can detect.
  Hashing a `SourceManager` buffer means `IndexCache::digest_source_buffer()`:
  slang appends a `'\0'` to every buffer, so hashing `getSourceText()` directly
  never equals `digest_file()` and nothing ever validates.
- **A warm test has to distinguish a hit from a reparse.**  Asserting that the
  second launch produces the right index does not — a launch that quietly
  reparsed everything produces exactly that, which is how a completely dead
  cache passed the whole suite.  Edit the stored shard on disk, keep its key,
  and assert the edit comes back.

Shards are swept by `IndexCache::prune_missing_sources()`, queued by the preload
onto the cache writer thread.  It removes shards whose source file no longer
exists — the only way this directory grows, since an edit rewrites a shard in
place — and shards carrying our magic with another format version, which nothing
will ever read again.  A file without our magic is someone else's and is left
alone.  A file that has merely left the filelist is kept: it is legitimately
reusable when it comes back, and skipping it costs one stat.

## Published project index snapshot

The published project index is shard-based.  A `ProjectIndexSnapshot` contains
immutable per-file `SyntaxIndex` shard references plus lightweight global lookup
maps such as module name -> shard/module entry.  Publishing a changed project
index therefore does not copy every symbol/reference from every file into one
flat index.  Feature paths should use `Analyzer::project_index_snapshot()` and
either consult its global lookups or iterate the relevant shard references rather
than materializing a compatibility merge.

### Two projects, one index: duplicate module names

The snapshot is a **union across every open project**.  That is deliberate: the
index is one object because clangd's `BackgroundIndex` is one object, and
splitting it per project is what would make the file you were just reading
disappear the moment you open a second project.

SystemVerilog has no namespaces, though, so the union has a cost C++ mostly
avoids.  Two designs open at once both declaring `fifo` is ordinary, not a
corner case, and two checkouts of the same repo collide on every name.

The disambiguation therefore happens at the **lookup**, not the storage:

```cpp
DesignUnits units(analyzer, state);
const auto* unit = units.find(name); // null when nothing declares it
```

A module declared inside another is in its file's index too, with the one it stands in as
`ModuleEntry::enclosing`. Only that file can name it, so the project index leaves it out.

`module_by_name` still holds one declaration per name.  Names with more than one
also appear in `module_duplicates`. `DesignUnits` leaves the choice to
`names::nearest_units()`, as the resolver does for go-to-definition, so every feature means
the same module: the file's own, then one of its project, then the nearest by path
proximity to the asking file — the same signal as clangd's
`FuzzyFindRequest::ProximityPaths`, which `FileDistance.h` defines as an edit
distance up and down the directory tree.  Comparison is by whole path component,
so a sibling checkout (`chipA_old/`) scores no closer than an unrelated project.

**It ranks; it never filters.**  A module with a single declaration resolves from
anywhere, so go-to-definition still crosses into another project, and still
reaches shared IP sitting under no `lazyverilog.toml` at all — the `common_ip/`
case, which is normal in hardware and which a filter would break outright.  A
filter would also mean paying the union's memory and indexing cost while
behaving like a split index.

Limitations, both shared with clangd:

- When **no** candidate is near the asking file (say `common_ip/` and
  `vendor_ip/` both declare `sync_2ff` and your project declares neither), the
  tie is not broken and first-indexed order decides.  `FileDistance.h` notes the
  same gap — "often there are semantic roots whose children are almost
  unrelated… we ignore this."
- Proximity is a heuristic about paths, not a statement about which filelist a
  file belongs to.

Guarded by `./build/lazyverilog-tests "[module-proximity]"`.

## What a module's body proves

`:Diagram` draws an instance of a closed file with its clock, reset, FIFO and flop chain marks, and
a request may not parse that file.  So the indexer reads them once: `ModuleEntry::facts`
(`src/module_facts.cpp`) holds the ports whose edges clock or reset the module, the ports handed on to
an instance's port, and whether the body is a FIFO or a chain of flops.  Roles through the hierarchy
are followed at request time, over the handed-on ports, because the child may be in another file.
The facts are in the shard cache since format 25.

## Project-index refresh notifications

Features that depend on definitions from filelist/project files may produce partial
answers before the background indexer publishes its first merged snapshot.  When
the project snapshot is republished, the server requests `workspace/inlayHint/refresh`
so clients can re-query inlay hints without waiting for a user edit.  The same
publish callback also republishes foreground diagnostics for open documents,
because cross-file lint rules such as stale-AutoInst can change when a module
port list in another file changes.  Keep this refresh path lightweight: project
indexing still happens in the background, and request handlers should not
synchronously merge or parse project files.


### How Go-to-def works

┌────────────────┬──────────────────────┬────────────────────────────┬─────────────────────────┐
│   File type    │ Module/Port/Instance │ Typedef/Variable (generic) │ Function/Task (generic) │
├────────────────┼──────────────────────┼────────────────────────────┼─────────────────────────┤
│ Current file   │ ✓ (AST)              │ ✓ (AST)                    │ ✓ (AST)                 │
├────────────────┼──────────────────────┼────────────────────────────┼─────────────────────────┤
│ Open .f file   │ ✓ (index)            │ ✓ (index, faster)          │ ✓ (index)               │
├────────────────┼──────────────────────┼────────────────────────────┼─────────────────────────┤
│ Closed .f file │ ✓ (index)            │ ✓ (index, new)             │ ✓ (index)               │
└────────────────┴──────────────────────┴────────────────────────────┴─────────────────────────┘
