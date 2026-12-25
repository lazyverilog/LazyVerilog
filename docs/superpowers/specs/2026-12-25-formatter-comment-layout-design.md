# Part B2: one layout path for comments (design, no code)

Base: a7f7cfe (tasks 1-4). Source branch: part-b, 3f385ca. "b7" is its output.
[M] measured here. [R] read in code only. Clang: 23.1.8 run; source read at LLVM main, so lines may differ from 23.1.8.
Fuzz = drift sets fuzzB_limit60, optB1, optB2 (18,133 files). Gen = reviewB2/ovw, 900 generated files per limit.

## What clang does
1. A comment has no layout role. Two input facts decide: a break before it if it started its input line, a break after it if it is a `//` or the last token on its input line (`mustBreakBefore`, TokenAnnotator.cpp:6091-6096; `isTrailingComment`, FormatToken.h:824). `//` and `/* */` differ only in the second fact. [R]
2. Every other break after a comment is the search's, cost 1000 (TokenAnnotator.cpp:4587). [R]
3. What a break does to the levels around it is computed in the search state (`addTokenOnNewLine`), the same for a forced and a chosen break. [R] One thing differs: a forced break adds ColumnLimit to a list's length. [R]
4. Clang does not settle here. An expression's level starts at an inline comment; on the next read the comment is trailing, `ExpressionParser::next()` skips it, and the column moves. [M: t7/w.cpp, 3 statements move on run 2] We must not copy this part.
5. In a later `#if` pass, a shared token keeps the first pass's break or no-break (`getDecision()`, UnwrappedLineFormatter.cpp:1508; `Finalized`, 1227). [R]
6. Format-off text is ordinary tokens of the statement, marked Finalized; the statement around it is still searched whole. [M: t7/p.cpp]

## 1. The wrong decisions and their owners
| | Symptom | Wrong decision | Owner |
|---|---|---|---|
| a | retry, changes_with_comments(), WrapMetadata::comment_role | Layout facts are derived from a comment's role before the search, and the search then changes the role. | The search state. The role stays the input's. |
| b | breaks_for_comment, holds_line_comment() | Whether `dist {}` / `inside {}` inside a kept block breaks is taken from why the block around it broke. | decide_list(): that brace is a list like a concatenation. |
| c | in_value | A level starts at the comment even when the line ends after it (clang's item 4). | past_fake_lparens(): the level opens at its first code. Its column is the comment's only while both share a line. |
| d | 897755b, line-by-line search | searchable() refuses a statement, and a second path lays it out. | The search: what it cannot format is one opaque token in it. |
| e | `.rst_ni(` | Items of a list with its own rules (ports, enum, modport, instance) are separate segments, so their comma is unknown. | ListCandidate: every broken list is one, so the statement is one segment. |
| f | t7/l50/a.sv | "Which breaks continue a statement" (`fixed` in break_long_lines()) omits the blank line, which WrapPass has already made a break. | That one condition. |
| g | 2069, 2231, 209, 1495, 444, 571, 966 | Each branch run decides shared tokens again; the merge then mixes lines of different runs. | format_tokens(): the first run's breaks and roles hold for the later runs. |

d and e are one decision: which statements the search sees whole.

**How far the search is from settling by itself (a) [M].** Prototype A: no retry, and no break after a comment while a list around it is in the Whole layout.
- Corpus: 0 of 1376 files differ from b7 (no limit, 60, 40).
- Fuzz unsettled: 165 (b7: 2). Gen unsettled: b40 16, h40 28, b80 1, h80 0 (b7: 0).
- I read 11 of the 165. Four causes, each a layout fact taken from the role:
  1. a run `/* a */ /* b */` that gets one line per comment;
  2. a list's kind, hanging or block, from a comment after its opener (comment_after_open());
  3. where a bracket's lines start after such a comment;
  4. where an expression's level starts (c).
- So the design has these four to move into the state. More may appear in the other 154.

**(b) [M].** Prototype B always kept such braces inline. Corpus: 3 / 1 / 1 files change (no limit / 60 / 40). In the one I read, rows the user broke are lost. So "always inline" is wrong; a normal list keeps the user's breaks.

**(f) [M].** Prototype C added the blank line to `fixed`.
- Fuzz unsettled 2 -> 0; a.sv settles. Corpus: 2 files change per setting.
- One is right: a port list's lines after a blank line keep their indent.
- One is wrong: `else` / blank / `if` gets one indent more. `else if` is one header, so I would drop that blank line, in is_blank_line_boundary(). Not prototyped.

**(g) [M].**
- C does not settle 2069 or 2231.
- 444, 571 and 966 are unsettled in main too. 209 settles at a7f7cfe and not at 9d07944. 1495 settles at 9d07944.
- implB/t5/nl/u1.sv fails in main with no comment at all. So the cause is older than this branch.

## 2. Target design
1. **Comment facts are input only.** CommentFacts holds the two facts of clang's item 1, plus "leads code" from the parser. No pass writes them. WrapMetadata::comment_role goes.
2. **One segment per statement.** Every broken list is a ListCandidate. Opaque in the segment, with the width of their last line: a format-off region, a whitespace-sensitive macro, a macro argument kept as text, an inline multi-line comment. searchable() and the line-by-line path go.
3. **One function gives a list's allowed layouts and its kind** from the options and the breaks inside it. read_lists() asks it for fixed breaks; can_break() asks it for a chosen break after a comment. A chosen break then costs 1000 and does everything else a fixed one does.
4. **After the search, passes ask the line, not the role:** "starts a line", "ends a line". AlignPass is the only later reader. [R]
5. **Branch runs:** a token owned by an earlier run enters a later run with its break or no-break, comment facts and bracket facts fixed.

Why one search is then enough [argument, not proof]: a second read turns a chosen break into a fixed one. If all other costs and columns are equal, every layout with that break gets 1000 cheaper together, so the best one stays best. This fails at the state limit (10000), where the search turns greedy.

**Cost risk of point 2.** One search over a 2000-port instance would reach the state limit. The search must commit at each line start of a list that is broken for certain, where the state is known. That is today's per-item cost with the comma known. [R, not measured]

Too big for one step. Order: f, b, d+e, g, then a+c.
- a needs d+e: a comment's break changes lists only the whole statement shows.
- a needs g: otherwise two runs can choose two breaks for one comment.

## 3. PR sequence
Every PR: corpus drift at no limit / 60 / 40 / all_align, fuzz and generators no worse than its parent, [scaling], independent review.

| PR | Content | Output change | Test that fails first | Risk |
|---|---|---|---|---|
| 1 | d610480 as is | region in a list: one item per line. Corpus 0 [M] | its 2 (new, and 1 changed expectation) [M] | low |
| 2 | abded6a as is | comment after an attribute. Corpus 0 [M] | its own [M] | low |
| 3 | 91d328d as is | modport leading comma. Corpus 0 [M] | its own [M] | low |
| 4 | 260ac58, own-line half; test rewritten | `,` after an own-line `/* */` leads its item. Corpus 0 [M] | the own-line case | low |
| 5 | b412df3 as is | statement holding a multi-line own-line comment. Corpus 1 file at 40 [M] | its own | low; first step of d |
| 6 | f, with the `else if` rule | blank line in a statement. Corpus 2 files at most [M, without the rule] | l50/a.sv with an own-line comment and without: same column | medium: main's plain code moves |
| 7 | b | inner braces beside a `//` stay if they fit | `with { x dist {1 := 2}; // c` at a limit | medium: `dist` rows |
| 8 | every broken list a ListCandidate, commit points | only e: an item sees its comma | a 3-connection instance past the limit: the second one is laid out as the second argument of a call | high: cost, large instances |
| 9 | opaque tokens; the fallback goes | statements with a region, frozen macro or inline multi-line comment | 897755b's test, plus a region in an expression past the limit | high: rare shapes, little corpus cover |
| 10 | g | unbalanced chains only | u1.sv settles; 444, 571, 966 | high: a fixed break can leave a later run no layout; it must then keep the first run's |
| 11 | LineEnd (from 0ba00fb), rest of 260ac58, 3f385ca | a `/* c */` that ended its input line ends its output line | `a, /* e */` / `b` stays | medium: visible in user code |
| 12 | a + c: 599f707 with the break after, in the state; 25d7c20, 554881d, ca23ef2 join it | a comment before code goes with that code, or the line ends after it | the tests of those commits; prototype A's 4 causes, one case each | high: the core |
| 13 | dc083ae, what still applies | none | its [scaling] ratio | low |

**Independent on a7f7cfe.** d610480, abded6a and 91d328d: confirmed. Their sources apply alone and together, corpus 0 of 1376 at no limit and 40, all 367 regression cases pass with the three applied, and on a7f7cfe exactly 4 fail. [M] The only merge conflict is the place in the test file.
**25d7c20 is not independent.** It gives `or` the rule of line_may_end_after(), which 599f707 introduces. It moves to PR 12.

**Go as they are:** d610480, abded6a, 91d328d, b412df3.
**Rewritten:** 0ba00fb, 599f707, 260ac58 (split), dc083ae.
**Joined into PR 12:** 25d7c20, 554881d, ca23ef2.
**Dropped:**
- 9d07944: not judged on its own. It settles 56 of the 60 fuzz files 599f707 leaves [M, four sets]; PR 12 must do that by design. Its test stays.
- 897755b (PR 9), e525401 (PR 10), b69d890 and b6329dd (PR 12; the tests stay).
- e42baf9: with whole statements the code before the comment is always in the segment (PR 8). Its tests stay.

PR 12 must not be split into "comment leads code" and "line may end after it". The first alone ran more lines past the limit than main: b5 618 against 548 at block 40 [M, earlier].

## Decisions for the coordinator
1. Run of comments on one line: main gives each its own line, clang keeps `/* a */ /* b */` together. [M] I would keep main's, and have the search do the same when it ends a line after a run.
2. `else` / blank line / `if`: drop the blank line? I recommend it.
3. PR 11 before 12, or together? Separate is easier to review, but users see two changes.

## Not checked
- PRs 6-12 are not built as designed; A, B and C are partial prototypes (tools/implB/p, outside the branch).
- PRs 4 and 5: compiled and drifted on a7f7cfe; their tests were not run there.
- The cost of commit points, and whether pinned breaks always leave a layout.
- all_align for the prototypes, range formatting, Windows and macOS.

## Rulings (coordinator, 2026-12-25)
1. A run `/* a */ /* b */` on one line follows clang: it stays together. The owner's rule is that clang decides layout. Its own small
   PR before PR 12, not part of it.
2. `else` / blank line / `if`: clang-format keeps the blank line and gives the `if` one continuation indent (run and checked), so
   that is the layout; no `else if` rule.
3. PR 11 is separate from PR 12.
4. The independent review (`2026-12-25-formatter-comment-layout-review.md`) is accepted in full: its PR order replaces the
   one above, d610480 waits for PR 9, and event lists, port rows and declarators join PR 8 as its last step.
