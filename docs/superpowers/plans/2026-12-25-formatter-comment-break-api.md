# One break API for comments: plan

Design: `docs/superpowers/specs/2026-12-24-formatter-comment-break-api-design.md`.
Zero output change on well-formed input. After every task: build, `[formatter]`,
corpus drift against the previous task's binary at three configs (default,
`tests/fixtures/format_sweep/all_align.toml`, `column_limit = 60`): 0 files differ,
0 refused, 0 non-idempotent. A differing file is a bug in the task, except the modport
site in task 2. One commit per task.

## One correction to the design

`break_slot()` is not one rule. clang-format (23, LLVM) has two:

```cpp
a = 1; /* c */ b = 2;       // -> `a = 1; /* c */` / `b = 2;`   a line's end keeps every trailing comment
foo(a, /* c */ b, ...)      // -> `foo(a,` / `/* c */ b,`       a comment with code after it leads the next item
```

So the API has two slots, both in one place:

- `line_break_slot(tokens, a)`: the last of the trailing comments after `a` (statement ends,
  `begin`, closers, openers) -- today's fourth and eighth sites.
- `comma_break_slot(tokens, kind, comma)`: `list_comma_break()` as it is, moved and renamed.

## Tasks

1. **`force_own_line` and CommentPass go.** Add `src/features/formatter_breaks.hpp` (or free
   functions before WrapPass, whichever compiles without a cycle) with
   `is_own_line_comment(t)`, `is_trailing_comment(t)`, `ends_line_comment(t)` (a trailing `//`),
   `comment_must_break_before(tokens, i)`, `comment_must_break_after(t)`. First prove, with a
   temporary assertion run over the corpus, that every token with `force_own_line` has
   `must_break_before` when AlignPass, SpacingPass and the renderer read it; report it, then
   delete the assertion, CommentPass, `CommentMetadata`, its log line and its readers.
   Update the pass list in CLAUDE.md, `src/features/AGENTS.md` if it has one, and the consumer guard.
2. **Fixed breaks.** `line_break_slot()`, `request_break_after()`, `clear_break_after()`. WrapPass's
   `;` deferral loop and the general one after it become `request_break_after()`; so does the
   modport `),` break in `decide_list()` (a possible bug there: write the failing test first, and
   if it reproduces, this is the one allowed output change). WrapPass writes the comment breaks
   through the API in one place, after the list packing, or in both places only if a pass step
   between them reads the breaks (say which).
3. **Lists.** `forces_break_inside(tokens, open, any_depth)` replaces `comment_inside_list()`,
   `holds_breaking_comment` and the scan in `is_in_inline_brace_block()`; `apply_list()`'s comment
   walks, `comma_carries_line_comment`, `list_layout()`'s opener walk and `broken_list_kind()`'s
   `before_close` read the API; `list_comma_break()` becomes `comma_break_slot()`.
4. **Search and AlignPass.** `can_break_before()` and `split_penalty()` in
   `formatter_line_breaker.hpp`, `read_input_breaks()`'s helpers, AlignPass's row checks read the
   API. Add a guard test beside "consumers do not classify tokens": `CommentRole::` and
   `CommentLexemeKind::Line` appear in no consumer pass outside the API (list the sanctioned
   exceptions with a reason each). Update `docs/dev/formatter-contracts.md` (comment-role).
5. **A break may come before an inline `/* */`, as in clang** (owner addition, 2026-12-24; the
   first commit here that changes output besides the modport site). A block comment with code after
   it on its line describes that code: at a limit the search may break before it, and a list or
   label break after a comma leads the next line with it (`A, /* c */ B,` -> `A,` / `/* c */ B,`).
   Decided once, by the comment's role or the API, for every list kind; no consumer looks at
   the comment itself. Failing tests first; every changed corpus shape listed.
