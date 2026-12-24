# Cost line breaker cleanup — design (short)

Owner-approved 2026-12-24 ("모두 너의 추천대로 진행해"): the deferred minors of
PR #295 are split three ways. This PR is the "fix together" pile. Every layout
change follows clang-format (LLVM style), checked with clang-format 23.1.6 on
the same shape written as C++.

## Intent

PR #295 (cost line breaker) left a few places where our output differs from
clang-format, or where a comment says something the code does not do. Each is
small and rare; together they are one PR.

## Goals

1. **A fixed break in the last item no longer keeps the whole list on one line
   when there is a limit.** `formatter_line_breaker.hpp` (around the "Kept
   whole, a fixed break must lie inside the last item" comment) keeps a list
   whole when its fixed break (a `//` comment) lies in its last item. That is
   right with no limit, but with a limit clang breaks the outer list. At
   `column_limit = 100`:
   ```
   input:  initial x = foo(aaa, bbb, g(x, // c
               y));
   clang (C++):
     x = foo(aaa, bbb,
             g(x, // c
               y));
   ```
   Ours today breaks inside `g(` instead, one item per line with the `)` on its
   own line. With a limit, the search should be free to break the outer list
   the way clang does. No-limit behaviour stays as it is.

2. **A case item whose statement is `if`/`for`, and `default` with no `:`,
   follow the same label rule as every other case item:** if the label and the
   whole statement do not fit on one line, the statement goes under the label
   (clang's short-case merge: a case is joined to its label only when it fits
   on one line; otherwise the statement starts on the next line). At limit 50:
   ```
   SEL_A: if (alpha_valid_q && beta_ready_q) result_q = alpha_input;
   default result_q = alpha_input + beta_input + gamma_in;
   ```
   today keeps `if (...)` and `default result_q =` on the label line. After:
   the statement moves under the label, as for `SEL_B: <assignment>`.
   clang C++ (limit 60) gives `case SEL_A:` / `if (alpha_valid_q && beta_ready_q)` /
   `result_q = alpha_input;`.

3. **Dimension continuation column.** In `[$clog2(..)-` / `1:0]` the continued
   line sits 3 columns right of clang's. clang puts the operand after a broken
   binary operator inside `[`…`]` at the column after `[` (C++, limit 40):
   ```
   void f(int a[clog2(DEPTH_PARAMETER,
                      WIDTH_PARAM) -
                1 + zzzzzzz]);
   ```
   Match it.

4. **Stream operator comment.** The comment above the streaming-concatenation
   rule (`formatter_line_breaker.hpp`, around line 1093) says the stream is one
   unit, but the code only refuses the break right after `<<`/`>>`.
   `{<<(WIDTH_PARAMETER_LONG+1){...}}` breaking after `+` is a normal cost
   choice. Fix the comment only; behaviour unchanged.

5. **Tests and docs that drifted.**
   - `tests/test_formatter_invariants.cpp` call-estimate invariant checks only
     the `)` column; make it compare the line's real end (column of the last
     token + its width).
   - `check_call_length()` comment there says a nested call is never broken on
     its own; that is stale. Fix the comment.
   - `docs/dev/formatter-contracts.md` call-too-long wording: say the
     nested-call skip applies to the check only, not to the search.
   - The scaling test (`tests/test_formatter_line_breaker.cpp`) prints its
     timings as a WARN on every passing run: print only on failure. It also
     never asserts that the state limit is reached: add that assertion.

## Non-goals

- Anything in the "leave as is" pile: the search's scope limits, the
  comment-skipping previous token, `case (s) inside` read as an operator, the
  AutoFunc hanging layout, macro-row staircase, `inside {`/`dist {` columns,
  `with {` breaks. They go into the repo backlog note, not this PR.
- No change to the default config output (`column_limit = 0`), except where
  goal 1/2 already apply with no limit (they should not).
- No new options.

## Backlog (recorded, not in this PR)

Owner-approved to leave until a real file shows a problem:

- Search scope limits: one list item per level; a condition bracket opened
  before the segment.
- The previous-token lookup skips comments (clang uses the raw previous token).
- `case (s) inside` is read as the `inside` operator: wants a parser role.
- `inside {` / `dist {` items after a break sit 4 columns right of clang C++.
- A user break right after `with {` is joined (that brace is not a list).
- Calls side by side in a macro row hang like a staircase (a legal cost choice).
- Case labels spanning several lines before `:`; `begin` after a label stays on
  the label line past the limit.
- AutoFunc with `function_call.layout = "hanging"` writes `name(` / arguments
  at +4; the generator could put the first argument after `(` (separate issue).
- An LSP code action that proposes a `[format.macros]` role from a macro's
  `` `define `` body (formatting output stays a function of file + config).

## Constraints

- Formatter architecture rules in CLAUDE.md: each pass writes its own metadata,
  `TokenKind`/syntax facts not strings, no `input_trivia` in passes.
- No case-by-case exceptions: goal 2 extends the existing label rule to every
  statement kind instead of adding an `if` special case.
- Idempotent; drift over the 1296-file corpus at default, `all_align` 100 and
  limit 60, 0 refused, 0 non-idempotent. Report each changed shape.

## Approaches

(가) one general rule per goal, following clang (chosen). (나) leave the
differences and only document them: rejected, the owner's rule is to follow
clang.

## Left to the builder

Where exactly each rule lives, the fixtures to add (`tests/fixtures/line_breaker`,
`reference=clang` where clang can generate it), and the test names.
