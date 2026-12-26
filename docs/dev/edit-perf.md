# Edit-path performance

`startup-perf.md` covers the cold project index — the wait before the editor
answers at all.  This covers the other half: the steady-state edit loop, and it
is a different cost model.  Start-up is one large batch on background threads.
The edit loop is a few tens of milliseconds of work per keystroke on the one
thread that answers requests, and the user feels every one of them.

## What an editor actually sends per keystroke

Neovim's LSP client, with this plugin's default `on_attach`, does the following
for every `didChange` it sends (debounced at 150 ms by `debounce_text_changes`):

| Trigger | Request | Sent by |
|---|---|---|
| `didChange` | `textDocument/foldingRange` (whole file) | `vim.lsp.foldexpr`, via the `LspNotify` autocmd in `vim/lsp/_folding_range.lua` |
| `didChange` | `textDocument/inlayHint` (whole file) | `vim.lsp.inlay_hint`, same autocmd |
| `didChange` | — | the server's own reparse, then lint, then `publishDiagnostics` |

Two things follow from this that are easy to get wrong:

* **`foldingRange` is a per-keystroke request, not a per-open one.**  It is
  whole-file, and its cost is paid on the edit path.
* **The editor asks in the window it just opened.**  Neovim issues the request
  from the `didChange`/`didOpen` notification itself, so it reliably arrives
  while the parse that notification started is still running.  A handler that
  gives up when `DocumentState::tree` is null answers *every* editor request
  with nothing.  See "Answering before the parse lands" below.

Requests are answered one at a time (`RemoteEndPoint(..., max_workers = 1)` in
`src/server.cpp`), so an expensive request does not just cost its own latency —
it delays the completion or hover the user is actually waiting on.

## Measuring

```bash
tools/edit_latency_bench.py <project-root> <file-in-it>
tools/edit_latency_bench.py ~/work/chip rtl/core/alu.sv --cpus 0
```

Every number it prints is a client-observed round trip, so a slow number there
is the server's fault and a fast one points at the editor or the transport.

Three things this does **not** measure, which matter just as much:

* **Reply size.**  The client decodes the JSON on its main loop.  A 13k-line RTL
  file produces ~3800 folding ranges and 327 KiB on the wire.  Measure this rather
  than assume it: on that payload Neovim spends ~4 ms in `vim.json.decode` and ~2 ms
  in the fold handler's walk, which is small next to the request it arrived on.
* **What the client does with the reply.**  Neovim's
  `vim.lsp._folding_range.State:evaluate()` walks `for row = startLine, endLine`
  for *every* range it is handed, so the client-side cost tracks the sum of the
  range spans, not the range count.  The 3803 ranges above cover 42684 rows.
* **Whether the reply was right.**  An empty reply is the fastest possible one.

That last point is the trap.  Benchmark an edit loop against a server that
answers `[]` mid-reparse and every number looks excellent.

## Round 1: `foldingRange` was quadratic twice over

Measured on a 4-core VM, `Release`, on generated RTL of the shape a real block
has (state enums, case statements, nested if/else, loops, `always_ff`,
functions).  Client-observed round trip, median of 7, and the fold output is
byte-identical on both sides across 127 files.

| File | CPUs | before | after |
|---|---|---|---|
| 4k lines | 1 | 25.0 ms | 16.8 ms |
| 4k lines | 4 | 24.0 ms | 14.1 ms |
| 13k lines | 1 | 163.4 ms | 50.4 ms |
| 13k lines | 4 | 190.6 ms | 63.2 ms |

In-process, excluding JSON serialization, the same change is 9.3 ms → 5.4 ms at
840 folds and 1361 ms → 162 ms at 13441 folds: the gap widens with size, which
is what removing a quadratic term looks like.

Two causes, both invisible on the small files the unit tests use:

1. **`emit()` built a line table over the whole buffer for each fold it
   produced.**  `LineTable` scans the file to index line starts, and `emit()` is
   called once per fold, so producing N folds for an M-byte file cost O(N x M).
   On the 13k-line file this was ~80 ms of the ~170 ms, most of it inside
   `IfElseChainVisitor`, which emits the most folds.  Fixed by building one line
   table per request and handing it in.

2. **`normalize_folds()` answered its grouping questions by scanning the fold
   list.**  Four passes did this, one of them nested two deep — quadratic in the
   fold count, which grows linearly with the file.  ~45 ms of the ~170 ms.  Fixed
   with hash indexes and, for the declaration-containment pass, a sort plus a
   running maximum.

The guard is `foldingRange: cost grows with the file, not with its square` in
`tests/test_folding_ranges.cpp` (`[folding][scaling]`).  It is a ratio between
two inputs of the same shape and different size, never a millisecond budget:
doubling the file should roughly double the cost.  When it was written it
measured 2.1-2.5 across a 16x range of sizes, and 3.3-3.8 on the quadratic
version it replaced.

### Answering before the parse lands

Round 1 also fixed something the timings had been hiding.  `didChange` installs a
text-only `DocumentState` and hands the parse to a worker, and
`provide_folding_range()` returned `{}` for any snapshot without a tree.  Since
the editor asks from the notification itself, that was the normal case, not an
edge case:

```
  settled:                3803 ranges in 183 ms
  right after keystroke 0:   0 ranges in 7 ms
  right after keystroke 1:   0 ranges in 1 ms
```

Neovim applies that empty set to the whole buffer and asks again only on the next
change — which lands in the same window.  So folds collapsed on the first
keystroke and did not come back, and a file whose first `didOpen` request lost
the race opened unfoldable and stayed that way.  Measured in headless Neovim on a
4k-line file: 4005 of 4008 lines carried a fold level after open, and 0 after
typing five characters.

The first fix for this was a `FoldingRangeCache` that served the previous
document's folds while a reparse was in flight, with the token scan as the
fallback for a buffer that had nothing cached yet.  Round 2 replaced it.

## Round 2: folding left the AST entirely

The cache answered the reparse window, but it was only ever *read* in that
window — `lookup()` sat inside the `if (!state->tree)` branch, so once the parse
landed the request path recomputed everything.  Measured in headless Neovim on a
42k-line file, the steady-state cost of a keystroke's `foldingRange` was ~80 ms
on the one thread that answers requests.

clangd solves the same problem by never deriving folds from the AST at all:

```cpp
// clang-tools-extra/clangd/SemanticSelection.h
/// This version uses the pseudoparser which does not require the AST.
llvm::Expected<std::vector<FoldingRange>>
getFoldingRanges(const std::string &Code, bool LineFoldingOnly);
```

`provide_folding_range()` now does the same: `token_folds(state->text)`, with no
tree check, no cache and no fallback path.  The answer for a given text is the
same whether or not its parse has landed, which is what the two
"parse in flight" tests in `tests/test_folding_ranges.cpp` pin — they catch the
reparse window and `REQUIRE` having caught it, so they cannot pass by quietly
measuring a settled document instead.

### What this costs

Not much time — the AST passes were ~17 ms of the ~80 ms; the token scan,
`normalize_folds()` and JSON are the rest.  What it costs is folds that
SystemVerilog cannot resolve lexically, because `my_type_t state;` and
`my_child u_inst (...);` are the same token shape:

| gone | consequence |
|---|---|
| `instance` folds | a `#(...)` fold now starts on the instance line, so `zc` there hides only the parameter overrides |
| identifier-led declaration runs | `state_e state_q;` and friends produce no fold |
| non-ANSI port declarations in a run | the run starts at the first keyword-led declaration |
| module-header list trimming | `#(...)` and `(...)` share the `)(` line, so Neovim merges them into one header fold |

Measured against the AST version over the RTL corpora — share of the fold set
that changes: `bp_processor.sv` loses 11 of 29 folds, `cva6.sv` 27% differs,
`ibex_core.sv` 18%, `ibex_pkg.sv` 2%.  Generated register files are nearly
unaffected in count but not in kind: `pinmux_reg_top.sv` keeps 2593 of 2595
ranges while 1400 of them change from `instance` to `region`.

clangd accepts a narrower loss for the same design, because C++ folding only
ever folds bracket pairs, `#if` regions and comments — it never attempts
declaration runs or instance regions.  Note also that clangd's lex-only
implementation is quadratic in practice (measured 3.5-3.9x per doubling, where
this project's `[folding][scaling]` guard demands under 3.0); ours is not, and
the guard stays.

## The editor half

Some of the per-keystroke cost is not the server's to fix.  The plugin's
`on_attach` turns on two features that each add a whole-file request per change,
and both are now switchable (`lua/lazyverilog/config.lua`):

```lua
require("lazyverilog").setup({ folding = false, inlay_hints = false })
```

`folding = false` leaves `foldmethod` alone, which takes fold computation — the
request, the reply, and Neovim's own `evaluate()` walk — out of the edit loop
entirely.  `inlay_hints = false` stops Neovim requesting hints on every change.

The server half of both switches works through capability negotiation.
`caps.inlayHintProvider` is built from `[inlay_hint].enable` and
`caps.foldingRangeProvider` from `[folding].enable`, and with a capability off
Neovim sends *no* requests of that kind at all — measured 0 against 6 over five
keystrokes for folding, and 0 against 4 for hints, even though
`vim.lsp.inlay_hint.enable(true)` was called and `is_enabled()` reports true.

`lazyverilog.toml` is read from `<root>` and nowhere else (see
[Usage step 1](../usage/index.md#_1-add-a-lazyverilog-toml)), so a project whose config sits elsewhere
gets defaults.  That used to be the end of the story, because capabilities are
exchanged once at `initialize`.  It no longer is.

## Round 3: revising a capability mid-session

**This is history.**  Both providers are now advertised as literal `true` and the
options are answered in the handlers by returning nothing — clangd's contract,
and forced here by the root moving into the server: capabilities are exchanged
before any file is open, so with a per-file root there is no single
`[folding].enable` to answer from.  `sync_dynamic_registration()` and the
`dynamicRegistration` probe are gone.

What was measured still stands and is the cost now being paid: withholding a
capability is what stopped Neovim asking at all — 0 requests against 4-6 over
five keystrokes — so a disabled feature pays a round trip per keystroke that
returns nothing.  clangd has no folding option at all (`Config.h` carries
`InlayHints.Enabled` and nothing for folding).  If this cost matters again, the
answer is a cheaper handler, not a withheld capability; the two mechanisms
cannot coexist, because a client told statically ignores a later unregister.

The original finding, kept because the reasoning is still what rules out
reintroducing dynamic registration:

`sync_dynamic_registration()` sends `client/registerCapability` or
`client/unregisterCapability` when `didChangeConfiguration` reloads a config whose
`enable` flag has flipped, so an edit takes effect without a restart.  Measured in
headless Neovim, inlay hints, requests over four keystrokes on each side of the
flip:

| | before flip | after flip |
|---|---|---|
| `true` → `false` | 4 | **0** |
| `false` → `true` | 0 | **4** |

Three things make this work, and each of them silently breaks it if missed.

**Advertise statically or register dynamically — never both.**  This is the one
that cost the most time.  Neovim accepts the unregister
(`client.dynamic_capabilities:get("textDocument/inlayHint")` becomes nil) and then
goes on requesting anyway, because `client:supports_method()` consults
`server_capabilities` first and that still carries the `initialize` answer:

```
after flip: supports_method(inlayHint)               = true
after flip: server_capabilities.inlayHintProvider    = true
after flip: dynamic get(inlayHint)                   = false
phase 2 (enable=false) inlayHint sent                = 4
```

So when the client advertises `dynamicRegistration` for one of these, the
`initialize` reply now **omits** the provider field entirely and the `initialized`
handler registers instead.  `config-root-cli-smoke` pins this: a client that sends
`dynamicRegistration: true` must get a reply with no `inlayHintProvider` and no
`foldingRangeProvider` in it.

**The client has to have opted in.**  Neovim 0.12.5:

```
foldingRange.dynamicRegistration = false
inlayHint.dynamicRegistration    = true
```

So folding still takes the static path there and a `[folding].enable` edit needs a
restart; the server logs that rather than sending a request the client is entitled
to ignore.  VS Code's client opts in for both.

**A registration needs a `documentSelector` that matches.**  Ours names
`systemverilog` and `verilog`.  A buffer whose filetype is unset — `nvim -u NONE`
without `filetype on`, which is exactly how the first version of this test was
written — matches nothing, and the symptom is indistinguishable from a server that
never registered.

One asymmetry worth knowing: registering tells the client it *may* ask, not that it
should.  Neovim re-requests hints on the next `didChange`, so a file nobody is
typing in would sit without hints until touched.  `sync_inlay_hint_registration()`
follows a fresh registration with `workspace/inlayHint/refresh` to prompt it.

## Round 4: completion right behind the keystroke

Completion is the one request the editor sends for the character just typed, and
it reads the cursor's surroundings out of the snapshot it is handed.  Answered
from the text-only placeholder, `p_sequencer.` cannot be recognised as member
access and the identifier list comes back instead (13 of 20 runs on a UVM
sequence).  `completion_document_state()` (`src/features/completion.cpp`)
decides whether waiting for the reparse can help:

* **Only a `.`, `::` or `` ` `` context waits.**  Those are the contexts that
  read the tree.  Plain identifier typing answers from the placeholder at once,
  as it always did: nvim-cmp asks on every identifier keystroke, and requests
  are served one at a time, so a wait there delays the queued `foldingRange` and
  `inlayHint` as well.
* **The budget is 150 ms from the oldest edit still unparsed**, not from the
  request.  A placeholder inherits `DocumentState::enqueued_at` from the
  placeholder it replaces, so a worker that keeps falling behind (a file that
  parses slower than the user types) is visible as a clock already past the
  budget, and the request does not wait at all.
* **A file whose last parse took longer than the budget does not wait either.**
  `DocumentState::parse_time` is the time from the edit to the commit for a
  reparse, `make_state()` alone for `didOpen`.
* **It never answers from `previous_parsed`.**  That text is one keystroke old
  and does not contain the `.` just typed.  The identifier path does read the
  *declarations* of `previous_parsed` (locals, and which class the cursor is in,
  for inherited members), never its context, and only when that parse took
  50 ms or less: reading them walks the tree.

Inherited members of a bare identifier and the project's macros after `` ` ``
come from the published snapshot: `class_slots` and `macro_shard_slots` are
filled at publish, and `ProjectIndexSnapshot::inherited_members()` /
`project_macros()` cache their answer for the snapshot's life.  A listed file's
edit republishes per keystroke, so the first request after each publish rebuilds
the answer: one `extends` climb by map lookups, or one pass over the macro
shards with a directory -> project memo kept across snapshots.  Both contexts
send at most 200 items with `isIncomplete`.

The publish itself holds `map_mutex_` only to gather its input.  When no shard
came, went or changed path since the installed snapshot was gathered (the
per-keystroke case), the input is that snapshot plus the replaced shards, so the
lock is held O(changed shards): about 10 us at 7400 shards, against 16-20 ms for
the whole rebuild before.  Copying the slots and filling the maps (still
O(all shards)) runs with the lock released; a publish whose epoch moved while it
built (a later publish, or a clear) drops its snapshot.  Anything else, such as
an indexing burst, gathers and sorts every shard under the lock as before.

Above the 50 ms budget nothing reads `previous_parsed`, so the class the cursor
is in is unknown and a bare identifier gets no inherited members, even when the
snapshot has the class.  Within it, the class is looked up in the snapshot
first; the previous parse's dynamic index (a pass over the file, once per parse)
is built only for a class the snapshot does not have yet.

The directory -> project memo is reset when the root resolver's generation
moves (`ProjectRootResolver::generation()`: forced/implicit roots, invalidation,
a re-stat that finds a config appeared or went away).  A `lazyverilog.toml`
written where nothing re-stats and no watcher event arrives is seen once
something does.

A type parameter after `.` (`req.` in a UVM driver) is bound by walking the
`extends X #(...)` chain from the asking class to the declaring one: one
`find_class()` (or `find_specialization()`, for `extends some_t`) per step, at
most 8 steps, no file reads.  A package-qualified name (`pa::base_t`) is
looked up under its package_scoped_key(), which publish also files in
`class_slots` / `specialization_slots`; the bare name is ranked by proximity
only when that finds nothing.  A cut chain answers nothing, not the default.

The trade-off: in a file that parses inside the budget, member access after `.`
costs up to the parse time plus the completion itself on a real tree, where it
used to cost nothing and answer wrongly.  In a file that does not, it costs what
it did before, including the wrong answer; the first keystroke after a pause can
still spend up to 150 ms finding that out.

Measured with `c12bench.py` (didChange, then completion and a pipelined
`foldingRange`; 10 runs, machine under concurrent build load, so read the
medians):

| file | build | completion median / max | member hits | queued foldingRange median |
|---|---|---|---|---|
| 1.2k lines | main | 0 / 0 ms | 0/10 | 0 ms |
| 1.2k lines | wait only after `.` | 31 / 31 ms | 10/10 | 31 ms |
| 24k lines | main | 0 / 0 ms | 0/10 | 40 ms |
| 24k lines | first cut (always wait 150 ms) | 280-500 ms (reviewer) | | 335-547 ms |
| 24k lines | wait only after `.` | 0 / 1750 ms | 1/10 | 47 ms |
| 72k lines | main | 16 / 16 ms | 0/10 | 118 ms |
| 72k lines | wait only after `.` | 16 / 172 ms | 0/10 | 125 ms |

The 1750 ms outlier is not the wait: it is completion on a parsed 24k-line tree.
Context detection, the snapshot's dynamic index and the member-item pass each
walk the whole tree (about 90, 0-100 and 50 ms unloaded).  Completion pays the
same on main whenever the parse has already landed.

## Round 5: inlayHint stops waiting for the parse

`provide_inlay_hints()` used to wait up to 150 ms in `get_parsed_state()` for the
reparse its own `didChange` started.  Requests are answered one at a time, and
Neovim sends `foldingRange` right behind `inlayHint`, so on a file that parses
slower than that the fold waited too, and on a one-core slice the queue fell
further behind with every keystroke.

For a client that advertises `workspace.inlayHint.refreshSupport` (Neovim
does), it now answers at once from the last tree that parsed
(`previous_parsed`, one keystroke old).  A stale answer asks the analyzer for
one parse-idle notification (`request_parse_idle_notification()`); the parse
worker calls back once its queue has stayed empty for `kParseIdleNotifyDelay`
(300 ms, after any live shard rebuild), and the server then sends
`workspace/inlayHint/refresh` once.  Neovim does not re-ask on its own after a
reply, so that refresh is what keeps the final hints right after typing stops.

The refresh is per burst, not per parse.  The first version sent it from the
parse-complete callback, and since Neovim re-requests every visible buffer on a
refresh, each keystroke cost a second whole-file `inlayHint`.  The delay is
longer than the gap between keystrokes on purpose: at 150 ms, a parse that
finished before the next key was already "idle".

The project-index publish refresh (`request_inlay_hint_refresh()`) goes
through the same path (`schedule_inlay_hint_refresh()`).  While the user
types slower than the live-shard idle delay, every keystroke's shard publishes,
and main sent a refresh per publish: 15-20 per 20-keystroke burst at a 300 ms
gap, each a whole-file re-request per visible buffer.  Now every source sets one
pending flag and the parse worker sends one refresh once its queue has been
idle for `kParseIdleNotifyDelay`.  A request made when the worker has already
been idle that long -- a publish caused by another file changing on disk --
fires at once: the smoke test measures 280 ms from `didChangeWatchedFiles` to
the refresh, the same as the old immediate send (indexing plus the 250 ms
publish debounce).

A client without `refreshSupport` would never hear about the newer tree, so it
keeps the bounded 150 ms wait, and the server sends it no refresh at all.
`tools/inlay_refresh_smoke.py` (ctest `inlay-refresh-smoke`) checks both modes,
including the refresh after an idle publish.

Measured with a Windows variant of `edit_latency_bench.py` that types at a
fixed cadence without waiting for replies and sends `inlayHint` and
`foldingRange` back to back for the whole file, as Neovim does; the client
re-requests on refresh.  42k-line `pinmux_reg_top.sv` with 14241 hints, 20
keystrokes, five interleaved runs per cell, machine load 10-15% during the
runs.  min/median of each run's p50 and p95, in ms:

| gap | CPUs | build | inlayHint p50 | inlayHint p95 | foldingRange p50 | foldingRange p95 | refreshes |
|---|---|---|---|---|---|---|---|
| 150 ms | all | wait 150 ms | 97/100 | 100/108 | 22/23 | 24/31 | 1 |
| 150 ms | all | no wait | 82/84 | 83/88 | 23/23 | 24/25 | 1 |
| 150 ms | 1 | wait 150 ms | 103/106 | 105/112 | 140/144 | 158/165 | 1 |
| 150 ms | 1 | no wait | 102/105 | 105/110 | 139/142 | 159/165 | 1 |
| 300 ms | all | wait 150 ms | 97/100 | 100/105 | 22/23 | 23/36 | 19 |
| 300 ms | all | no wait | 87/88 | 89/90 | 23/23 | 25/26 | 1 |
| 300 ms | 1 | wait 150 ms | 110/111 | 129/143 | 138/145 | 172/180 | 17 |
| 300 ms | 1 | no wait | 102/104 | 110/113 | 110/110 | 129/143 | 1 |
| 50 ms | all | wait 150 ms | 404/412 | 548/561 | 375/382 | 526/534 | 1 |
| 50 ms | all | no wait | 91/130 | 134/170 | 70/102 | 118/130 | 1 |
| 50 ms | 1 | wait 150 ms | 127/131 | 172/179 | 136/147 | 197/200 | 1 |
| 50 ms | 1 | no wait | 124/127 | 159/172 | 121/144 | 187/202 | 1 |

Where the time goes, from timing the handler: the parse of this file takes
about 25 ms, even on one CPU, and the hints themselves 3-5 ms.  Nearly all of
an answer is `get_structural_index()` on a tree nobody has indexed yet, 75-90
ms, and every keystroke makes a new tree.  So waiting for the parse and
answering stale cost the same index build per keystroke; the stale answer
just does not sit out the parse first.

Three things made the first no-wait version lose to the wait somewhere:

- `build_module_map()` looked up the asking buffer through its *latest*
  snapshot.  When the parse landed during a stale answer, that was a second
  tree to index in the same request, 75-90 ms more (inlayHint p95 156-160 ms
  against 100 at full CPU).  It now uses the snapshot being answered from.
- `get_parsed_state()` with a zero timeout still called `wait_for()`, and
  MinGW's timed wait sleeps a scheduler tick (4-20 ms) even for zero.  A zero
  timeout now skips the call.
- At a 300 ms gap, `foldingRange` went from 23 to 47-53 ms p50 (83-96 p95)
  at full CPU.  Timing each pool request showed why: every publish refresh's
  re-request now indexed the newest tree (78-94 ms, since the stale answer had
  not), so it held one of the two pool workers when the next keystroke's
  `inlayHint` and `foldingRange` arrived.  The fold queued 9-31 ms and then ran
  29-80 ms instead of 20 beside two concurrent index builds.  With one refresh
  per burst the same trace shows the fold queued 0 ms and run in 20-21 ms.

Requests run on two pool workers when more than one CPU is available, so at
full CPU `foldingRange` is only queued behind `inlayHint` when something else
holds the other worker; on one CPU it always is.

## Argument names on class calls (#65)

`append_argument_hints()` walks the tree once for the calls in the requested lines and asks
`Analyzer::callee_formals()` about all of them together.  That is the inference of
`definition_of_state()`, once per call, so everything a second call would ask again is kept for
the request in `DefinitionTreeQueries` (classes by name, what a class extends, the methods it
inherits).  A name is followed through at most `kMaxTypeNames` others, or classes that extend and
parameterize each other in circles would never end; a lookup cut short shows nothing.  The answer
is kept on the `DocumentState` until the buffer, another open buffer or the project snapshot
changes, because the editor asks again while the parse runs and gets the old tree's answer.  One
answer is kept, for one set of calls: a request for another range, right after scrolling, is
worked out again.

Server round trip on Windows, whole file, uvm-core indexed, a generated register model:

| file | `argument_names = false`, new tree | new tree | with the edit (old tree) |
|---|---|---|---|
| 200 registers, 2809 lines, 5003 names | 12 ms | 60 ms | 12 ms |
| 800 registers, 11209 lines, 20003 names | 47 ms | 219 ms | 62 ms |

Over the 411 files of OpenTitan's UVM code the slowest first answer was 33 to 56 ms, on a busy machine.
A class at the end of a chain of 300 base classes takes 0.3 s, of 30 about 40 ms.  Guards:
"argument hints: a register model costs what its length does" (`[scaling]`) and "argument
hints: circles across files end".
