# Formatter: one run per conditional-compilation branch

Status: draft, awaiting the owner's approval.

## Why

The formatter sees every branch of a `` `ifdef `` chain in one token stream:

```systemverilog
always_ff @(posedge clk or
`ifdef ASYNC_HIGH
posedge rst)
`else
negedge rst_n)
`endif
begin
```

reads, to every pass, as `@( posedge clk or posedge rst ) negedge rst_n ) begin`.
The token before `negedge` looks like `)`, there are two `)` for one `(`, and the
`begin` follows whichever branch the pass happens to look at.  Every pass that
looks at "the previous token", "the open delimiter" or "the current scope" has
had to grow its own branch handling: two separate save/restore state machines
today (`mark_expression_continuations()` and `IndentPass`, each with its own
`struct Branch`), and 24 `is_directive` special cases.  Directive bugs keep
coming back (#245, #253, #257, #262, the event-list `begin`/`end`), each fixed
locally.

clang-format avoids this by parsing and formatting the file once per branch
selection and keeping, for each token, the layout from the first run that saw
it (`UnwrappedLineParser::parse()` loops over `PP.LevelBranchIndex`;
`UnwrappedLineFormatter` marks formatted tokens `Finalized`; later runs leave
them alone).  Inside one run the code reads like real, compilable code.

## Goals

- Every pass sees, in each run, a token stream in which each `` `ifdef ``
  chain contributes at most one branch, so the code reads as it compiles.
- Each token's layout comes from the first run in which its branch is active.
- Files without a conditional directive format exactly as today, at the same
  cost (one run).

## Non-goals

- Removing the existing branch state machines and directive special cases.
  That is a follow-up, done one at a time, each proved unchanged by the drift
  sweep; this change only makes them unnecessary.
- Evaluating `` `define `` / `` `ifdef `` conditions.  Branch selection is
  positional, as in clang-format, not by macro values.
- Changing directive placement: directives keep their own line at column 0.

## Anti-goals

- Any change of output for a file with no conditional directive.
- Non-idempotent output, or a token stream change (safety check, exit 2).
- A run count that explodes on deeply nested or long `` `ifdef `` files.

## Approaches considered

| | Approach | Trade-off |
|---|---|---|
| A | Compute branch facts once in SyntaxPass (branch id, previous code token in the same branch, the token before the chain) and have each pass ask them | Keeps one run; still needs every pass to use the facts correctly; the bug class stays possible wherever a pass forgets |
| **B (chosen)** | One full pass pipeline per branch selection; merge per token, first run wins | Each run sees real code; passes need no branch logic; cost is one extra pipeline run per selection, and a token outside a chain takes the layout of the first branch |
| C | Keep fixing each case | Cheapest now; the same class of bugs keeps coming |

The owner chose B after the clang-format source confirmed it uses B.

## Design

### Branch structure (new, computed once from the collected stream)

From `TokenCollector`'s output, using only `lex.is_directive` and
`lex.directive_kind` (`IfDefDirective`, `IfNDefDirective`, `ElsIfDirective`,
`ElseDirective`, `EndIfDirective`):

- a **chain** is one `` `ifdef ``/`` `ifndef `` … `` `endif ``; its
  **branches** are the token ranges between its directives, numbered 0, 1, …
  A chain without `` `else `` has one more, empty, branch (the path where the
  condition is false), so a run can select "no branch".
- a chain's **level** is its nesting depth (chains inside a branch of a level-0
  chain are level 1, …).

If the directives do not nest properly (an `` `endif `` with no chain, a chain
with no `` `endif ``), the file is formatted in one run, as today.

### Runs (clang-format's order)

A run is a vector `index[level]`.  In a run, every chain at level `L` selects
branch `index[L]`; a chain with fewer branches selects none (all its branches
hidden).  Runs are enumerated like clang-format's `LevelBranchIndex`
odometer: start at all zeros; after a run, increment the deepest level whose
index is below the largest branch count seen at that level, dropping exhausted
deeper levels.  Every branch of every chain is active in at least one run, and
the run count is the product of the per-level maximum branch counts, not of
the number of chains.  Typical files: 2 runs.

### One run

1. Build the run's stream: every token of the collected stream except those in
   a hidden branch.  The chain's directive tokens stay, so each still has its
   own line at column 0 and still ends a line, but in a run copy they are
   marked **resolved** (`lex.branch_resolved`, set only on run copies).  The
   two branch save/restore state machines (`mark_expression_continuations()`
   and `IndentPass`) skip a resolved directive: there is nothing to restore,
   because the run holds one branch.  Without this, run 0 sees
   `@( posedge clk or `ifdef posedge rst ) `else `endif begin` and the `` `else ``
   handler puts back the state from before the `` `ifdef ``, which is today's
   bug again.  Keep the index map run token -> original token.
2. Run the **layout passes** on that stream: Syntax, Macro, Indent (blocks),
   Wrap, Comment, Spacing, Indent (lines).
3. For each token in the run whose **owner** is this run, copy its `mutable_`
   metadata into the merged stream.  A token's owner is the first run in which
   it is present.  Mutable fields that hold token indices (`wrap.list_open`,
   `wrap.indent_anchor`, `indent.anchor_token`) are remapped through the index
   map.

### After the runs: the merged stream

On the merged stream (the collected stream, every branch present, with the
merged layout metadata):

1. SyntaxPass again, for the immutable facts the later steps and the renderer
   read (`comment.source_column`, topology, `matching_token`).  These are the
   facts every pass sees today.
2. AlignPass with its give-way loop, then BlankLinePass, exactly as today.
3. `render_tokens()` and the safety check, as today.

Alignment therefore runs once, over the final lines, with today's grouping:
instance ports and ANSI ports still align across a chain (tested in
`tests/test_formatter.cpp` "instance port alignment crosses preprocessor
conditionals"), var declarations still end a group at a directive.  Running
AlignPass per run instead would give rows in different branches columns from
different runs, which renders misaligned because `target_column` is absolute.

The entry point becomes one function, `format_tokens(TokenStream&, opts)`
(runs, merge, align, blank lines); `format_source()` and the test harnesses
that today call `run_format_passes()` directly (invariants, align oracle, CST
oracle) call it instead, so they test what users get.

### What a reader sees

- Tokens outside every chain are laid out as in run 0, i.e. with the first
  branch of every chain present (clang-format does the same).
- Branch-k tokens are wrapped and indented with the code around them as it is
  when branch k is compiled.
- A decision stored on a token outside the chain stays run 0's.  So a list
  that run 0 lays out hanging keeps its `(` and its outside items hanging even
  where run 1 would have broken it as a block, and branch-1 items take run 1's
  indent: the layout can mix.  clang-format accepts the same per line; we
  accept it and the drift sweep reports every such file.
- Alignment is unchanged (see above).

### Run limit

At most 16 runs.  A file whose structure needs more is formatted in one run,
as today.  The count is the product of the per-level maximum branch counts
(clang-format's order), so N sequential `` `ifdef ``/`` `else `` chains take
2 runs.

### Cost

One extra pass of the layout passes per additional run, only for files with a
conditional directive; AlignPass's give-way loop and BlankLinePass run once.
Files without one: one run, no copy, no map, and SyntaxPass runs once.  The
existing `[scaling]` guards compare structurally identical inputs, so they
keep holding; a new guard checks that N sequential chains take 2 runs.

### Logs

With `--log`, each run writes its pass logs with a run suffix
(`03_wrap.run1.log`); the merged stream is logged as today.

### Known approximations

- Lexer facts computed across directives (`mark_production_join_keywords()`,
  `mark_block_event_keywords()`, `disabled_region_scope_keywords`) are
  inherited by every run as computed over the whole stream.
- Git conflict markers are lexed as `IfDef`/`Else`/`EndIf`, so a conflict is
  a chain and its sides format as branches; a diff3 `|||||||` side is a third
  branch.
- A format-off region that swallows a conditional directive, or improper
  nesting, gives one run.

## Testing

- Acceptance: the event-list case (`always_ff @(... or` / `` `ifdef `` …
  `` `endif `` / `begin`) and its `always @(..., ` variant, already written in
  `tests/test_formatter_regressions.cpp` on this branch; both branches at the
  same continuation indent, `begin`/`end` at the statement's indent.
- Every existing formatter test passes unchanged (`[formatter]~[scaling]`), the
  invariant and oracle harnesses included, now through `format_tokens()`.
- Run count: N sequential chains -> 2 runs; nested chains -> product of
  per-level maxima; improper nesting or more than 16 -> 1 run.
- A list hanging in run 0 whose branch-1 item is long: the output is
  idempotent and passes the safety check (the mixed layout is accepted).
- Drift sweep over ibex, cva6, cv32e40p x default/all_align/tight: 0 refused,
  0 non-idempotent; every changed file read and classified (expected
  improvement vs regression) in the PR.

## Left to the builder

- Where the branch structure and the run loop live (a new
  `formatter_branches.hpp` next to `formatter_renderer.hpp` is the suggestion).
- Whether the run stream is built by copying tokens or by a view; a copy is
  simplest and the cost is linear.
