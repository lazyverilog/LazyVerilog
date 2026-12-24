# Formatter: one break API for comments — design

Owner-approved 2026-12-24 ("모두추천대로"): part B of the structure follow-up
(audit rank 4, rest), first of B → C → A. Decision B1: delete CommentPass and
`CommentMetadata::force_own_line`. Refactor first: no output change on
well-formed input; any change is a listed bug fix with its own test.

Line numbers are from origin/main d63b323 (`formatter_passes.hpp` unless named)
and may drift; find the code by function name.

## Why

clang-format has two comment rules and every break goes through them:
`mustBreakBefore()` (after a trailing line comment, always) and
`canBreakBefore()` (never before a comment the input kept on the line), plus
`distributeComments()` in the parser. lazyverilog decides these again at every
place that writes a break. Part ③ fixed the continuation half; this fixes the
break half.

## Current state (formatter_passes.hpp unless named)

Facts (keep): SyntaxPass `CommentFacts::role` (OwnLine/Trailing) and
`ends_line` (2440-2497); item parser attaches trailing comments, own-line ones
are CommentLine items (formatter_items.hpp:1636-1650).

| # | Where | What |
|---|---|---|
| 1 | WrapPass::run 3033-3043 | own-line comment: break before/after; trailing `//`: after |
| 2 | 3077-3080 | token after trailing `//`: break before (same fact as 1) |
| 3 | 3092-3105 | statement `;`: move break past trailing comments |
| 4 | 3288-3303 | any break-after: move past trailing comments (repeats 3) |
| 5 | 3247-3257 holds_breaking_comment | `{` in parens breaks after if it holds a comment |
| 6 | apply_list 3331-3346 | block comments after a comma break lead next item |
| 7 | apply_list 3363-3375 | own-line comment before first item keeps its break |
| 8 | apply_list 3392-3406 | comments trailing the opener stay on its line |
| 9 | apply_list 3466-3476 | non-ANSI packing clears breaks after trailing comments |
| 10 | apply_list 3508-3516 comma_carries_line_comment | bare name doesn't join a row across a comment |
| 11 | 3596 | modport `),` break not moved past a trailing comment (possible bug) |
| 12 | 3614-3624 | final normalisation re-sets 1 after list packing |
| 13 | break_long_lines 3725-3737 | line after a comment is a fixed start |
| 14 | read_input_breaks/input_break_end/item_follows_on_line 3789-3873 | user break lands after trailing block comments |
| 15 | comment_inside_list/comment_after_open 4087-4106; classify_list 4134-4187 | comment inside makes list MustBreak |
| 16 | broken_list_kind 4200-4210; list_layout 4252-4260 | comment after `(`/before `)` picks block layout |
| 17 | list_leading_comma 4288-4292; list_comma_break 4304-4321 | `//` before comma makes it leading; comma break after trailing comments |
| 18 | is_in_inline_brace_block 2895-2913 | brace block holding `//` not inline |
| 19 | CommentPass::run 6204-6214 | force_own_line (same fact as 1) |
| 20 | formatter_line_breaker.hpp:1169-1180 can_break_before; split_penalty 256 | never before a comment; after block comment cost 1000 |
| 21 | AlignPass shares_row 5458-5461; line_starts 4722; shift_column_anchored_lines 6144 | re-check `//`/force_own_line |
| 22 | renderer compose 22; lines_to_give_way 224-236 | newline from force_own_line; trailing `//` not in width |

Readers of force_own_line: renderer compose, AlignPass::line_starts,
shift_column_anchored_lines, rendered_width (624), SpacingPass (6806, 6811).

## Design

`CommentBreaks` free functions (near wrap_starts_line() or new
formatter_breaks.hpp), reading only lex.comment_kind, comment.{role,ends_line},
is_passthrough, lex.is_directive:

- comment_must_break_before(tokens,i): own-line comment, or token after trailing `//`.
- comment_must_break_after(tokens,i): own-line comment or trailing `//`.
- comment_can_break_before(tokens,i): false for a trailing comment.
- break_slot(tokens,a): token a break requested after `a` really goes after — last trailing comment describing `a` (stops at `//`, ends_line, or before own-line). Trailing block comment with code after leads the next token. Replaces sites 3,4,6,8,14,17's walk.
- request_break_after / clear_break_after: write must_break_after on break_slot(a). Every WrapPass break writer uses them (fixed breaks, apply_list, apply_plan, macro rules, 3596).
- forces_break_inside(tokens, open, depth): replaces comment_inside_list, holds_breaking_comment, is_in_inline_brace_block scan. comment_after_open / comment_before_close stay as layout queries.

Then: WrapPass writes comment breaks once (first rule); normalisation loop
goes. Line breaker can_break_before calls comment_can_break_before (cost 1000
stays). CommentPass and force_own_line deleted (B1); readers read
must_break_before. AlignPass shares_row `//` check and line_starts
force_own_line go. line_continues()'s own-line comment rule (1504-1509) stays.

## Deleted

CommentPass, force_own_line (formatter_token.hpp:682) + 6 reads, loop
3614-3624, 3077-3080, deferral loops 3092-3105/3288-3303,
holds_breaking_comment, comma_carries_line_comment, comment_inside_list, walks
in list_comma_break/input_break_end, scan in is_in_inline_brace_block. ~150-200 lines.

## Risks

None expected on well-formed input; site 3596 may change (bug fix + test).
Task 1 proves no writer clears must_break_before on an own-line comment after
3614 before deleting force_own_line. comment-role invariant guards line starts.

## Verification

Formatter tests unchanged; [invariants] (comment-role, not-idempotent,
align-miss), [align-oracle], [cst-oracle]; corpus drift zero; guard test:
CommentRole:: / comment_kind == Line appear only inside the API.

## Tasks

1. API + temporary invariant (own-line comment has must_break_before; force_own_line equals it); corpus; delete force_own_line and CommentPass; CLAUDE.md pass list.
2. Fixed breaks and deferral loops through request_break_after/break_slot; delete normalisation loop.
3. Lists: sites 6-10, list_comma_break, list_layout, classify_list, broken_list_kind, is_in_inline_brace_block → API; delete helpers.
4. Line breaker can_break_before, read_input_breaks, AlignPass shares_row/line_starts → API; guard test; formatter-contracts.md comment-role.

## Owner decision

B1: yes, delete both (CLAUDE.md pass list updated).
