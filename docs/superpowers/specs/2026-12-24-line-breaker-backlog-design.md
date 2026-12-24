# Line breaker backlog — design (short)

Owner-approved 2026-12-24 ("9개랑 ... 리뷰에서 나온 작은문제도 전부 포함 전부다
진행해"). This PR takes the line-breaker items of the backlog recorded in
`2026-12-24-line-breaker-cleanup-design.md`, plus two review minors from #300.
`case (s) inside` (parser role), AutoFunc hanging and the macro code action are
separate PRs.

Every layout decision follows clang-format (LLVM style), checked on the same
shape written as C++ where one exists. No case-by-case exceptions.

## Goals

1. **A `with { ... }` block inside parentheses is laid out like one outside.**
   Today (default config):
   ```
   input:                                  output:
   assert (req.randomize() with {          assert (req.randomize() with { addr < 10; size == 4; });
     addr < 10;
     size == 4;
   });
   ```
   and at `column_limit = 40` it stays a 74-column line. Outside parentheses
   (`rand_success = std::randomize(x) with {` / items / `};`, cva6
   `axi_test.sv`) the lines are kept. After: the same rule in both places —
   with no limit the user's lines are kept; with a limit a block that does not
   fit breaks one constraint per line, `}` on its own line (clang: a lambda
   body in a call argument, `AllowShortLambdasOnASingleLine` joins only when it
   fits). `constraint` blocks and `randomize() with` in other contexts follow
   the same rule.

2. **A case item's label list breaks when it overflows.** Today a user's break
   between labels is joined and the joined line is never broken:
   ```
   input (limit 40):          output today:
   SEL_ALPHA_LONG,            SEL_ALPHA_LONG, SEL_BETA_LONG: begin   (42 cols)
   SEL_BETA_LONG: begin
   ```
   After: labels are a list like any other. With no limit the user's breaks
   are kept; with a limit an overflowing list takes one label per line, the
   `:` after the last. (C++ has no label lists; clang puts each `case X:` on
   its own line, which is what one-per-line gives.)

3. **A case item statement that starts with an attribute** (`L: (* full_case *) case (s)`)
   follows the #300 label rule like the same statement without the attribute.

4. **`inside {` / `dist {` items after a break right after `{`** sit at the
   column clang C++ gives for a braced list after an operator (today 4 columns
   right of it, e.g. `assign b = x inside {` / `1, 2};` col 17 vs 13). Check
   clang with the `{` read as a braced init list, not a name.

5. **Penalties look at the raw previous token, as clang does.** The previous-
   token lookup in `formatter_line_breaker.hpp` (around the comment-skipping
   loop near line 261) skips comments; clang's `Previous` is the raw previous
   token (a comment included). Match clang; add a test where a comment between
   two tokens changes the chosen break, if one exists; otherwise a unit test on
   the penalty function.

6. **Scope limits of the cost search.** The search handles one list item per
   level and refuses a condition bracket opened before the segment. Lift each
   limit where it can be lifted as a general rule and the result matches
   clang; if lifting one changes no output and only adds complexity, leave it
   and say so in the code comment and the report.

7. **Calls side by side in a macro row** (`` assign y = `X(..) + `X(..) + `X(..); ``)
   were reported to hang like a staircase; it does not reproduce on main (each
   call starts at the same column at limit 50). Pin today's output with a
   fixture.

8. **Streaming concatenation spacing:** `{<<(W + 1) {x}}` prints a space before
   the operand `{`; `{<<8{x}}` prints none. Make the slice-size form match the
   plain form. (A SpacingPass rule; use syntax facts, not strings.)

## Non-goals

- No change to default-config output except goals 1 and 2 (user breaks now
  kept) and goal 8 (spacing). List every changed shape.
- No new options.

## Constraints

CLAUDE.md "Formatter" rules (own metadata per pass, TokenKind/syntax facts,
no `input_trivia` in passes beyond the listed exceptions). Idempotent. Drift
over the 1296-file corpus at default, `all_align` 100 and limit 60: 0 refused,
0 non-idempotent; report each changed shape with one real example.

## Approaches

(가) one general rule per goal, following clang (chosen). (나) document the
differences only: rejected (owner: follow clang, no exceptions).

## Left to the builder

Where each rule lives, fixtures (`tests/fixtures/line_breaker/`,
`reference=clang` where clang can generate it) and test names. If a goal turns
out not to match clang or needs a fact the pass does not have, report it
rather than adding a heuristic.
