# Part B2: one layout path for comments (design, version 2, no code)

Version 1: partB2-design-v1.md. Review: partB2-design-review.md.
Base: main 7b3cf7f (#305, same tree as c6d3a8f), plus abded6a, 91d328d and the own-line half of 260ac58. "b7" is part-b, 3f385ca.
[M] measured by me. [RM] measured by the reviewer, not repeated. [R] read in code only. [A] argument, not proved.
Clang: 23.1.8 run; source read at LLVM main, so lines may differ.

**What changed from version 1**
- The state limit is a decision of its own, with its own PR, before any list joins the search. Commit points are not needed for large flat lists [M]; memory at deep nesting is the open problem instead.
- Decision (h) is new: the statement block's layout is in the state.
- (b) is smaller than version 1 said, and its rule is the opposite one: a `dist` follows its block. PR 7 does that and is built.
- d610480 waits until after PR 9b, b412df3 until after PR 12.
- Each shape has a named owner once the fallback goes.
- "One search is enough" has a stricter premise.
- PR 10 cannot leave a run without a layout.
- PR 8 is five PRs. A PR for own-line comments with code after them comes before PR 11.

## What clang does
1. Two input facts of a comment decide: a break before it if it started its input line; a break after it if it is a `//` or the last token on its input line. [R] TokenAnnotator.cpp:6091
2. A comment that starts its line with code after it keeps that code on its line. So does a run: `/* a */ /* b */ x = 1;` stays one line. [RM]
3. Every other break after a comment is the search's, cost 1000. What a break does to the levels around it is computed in the state, the same for a forced and a chosen break. [R]
4. Clang does not settle here: an expression's level starts at an inline comment, and on the next read the comment is skipped. [M] We must not copy this.
5. Past 50,000 states it compares states without their stacks and stays a best-first search. [R] UnwrappedLineFormatter.cpp:1500
6. A lambda's body is laid out in the search (`formatChildren()`): its penalty is part of the state's. [R]
7. In a later `#if` pass a shared token keeps the first pass's break or no-break. If no layout is left it formats nothing. [R]
8. Format-off text is ordinary tokens of the statement, marked final. [M]

## 1. The wrong decisions and their owners
| | Wrong decision | Owner | PR |
|---|---|---|---|
| a | Layout facts are derived from a comment's role before the search, and the search then changes the role. | The search state. The role stays the input's. | 12 |
| b | Whether a `dist {}` in a block breaks is asked a second time, of the comments in the block. | mark_broken_blocks(): the `dist` follows its answer. | 7 |
| c | An expression's level starts at the comment even when the line ends after it. | past_fake_lparens(): the level opens at its first code. | 12 |
| d | searchable() refuses a statement, and a second path lays it out. An inline comment of several lines is one case. | The search. | 9b |
| e | Items of ports, enums, modports and instances are separate segments, so their comma is unknown. A comment that starts such a segment has no break after it. | ListCandidate: every broken list is one. | 8a-c |
| f | "Which breaks continue a statement" omits the blank line. | `fixed` in break_long_lines(). | 6 |
| g | Each branch run decides shared tokens again. | format_tokens(): the first run's decisions hold. | 10 |
| h | Whether a kept statement block breaks is decided after the search, which then runs again (overflowing_blocks(), break_block()). | The search state, at the block's `{`. | 9a |
| i | Past 10,000 states the search takes the cheapest next step and never goes back (finish_greedily()). | The search: the comparison of states. | S |
| k | An operand after a leading comment is kept whole, past the limit. on_current_line() forbids a break inside it, as clang does, but can_break_before() has no break after the comment when a `,` stands before it. Clang has one, cost 1000. Main does this too. | can_break_before(). | 12 |
| l | `=` / `{` go on two lines at a limit where clang keeps `= {`. Main does this too. | The search's break rules for a brace after `=` (can_break_before()). | L |
| j | A comment that starts its line always ends its line, so code after it moves to the next line, and each comment of a run too. | CommentFacts: two facts, starts its line and ends its line. | K |

### (b): a `dist` follows its block (PR 7, built)
- mark_broken_blocks() decides whether a block breaks, its comments included. is_in_inline_brace_block() then asked about the comments a second time.
- The two answers differ only for a block in a macro argument kept as text, which never breaks: with `// c` in it the `dist` took a line per row, with `/* c */` not. PR 7 removes the second question. Corpus 0 of 1376 at all four settings; 13 to 16 fuzz files per set. [M]
- Version 1 wanted "inner braces stay if they fit" in broken blocks too (prototype B). That made the corpus worse: 3 / 1 / 1 files (no limit / 60 / 40). In the 4 changes I read, 3 move `dist` rows from the block layout to a hanging one, with `}` on the last row's line. [M] Outside parentheses `dist {}` takes a line per row, and a broken block is laid out as one outside parentheses.
- This differs from clang, which keeps `{1, 2}` in a lambda. `dist` rows are a rule of ours for constraint bodies.
- part-b's `breaks_for_comment` was there because a break the search chose broke the block only on the second run. With (h) a chosen break inside a block means the block is Broken in that same state, so the flag has no reader left. [A]

### (i): measured prototype
fmt-pm4t replaces the greedy finish: past 10,000 states two states are equal if they agree in next token, column, start of line, and the layout of the innermost list. Limit 40. Main is fmt-p1.

| Input | main: longest line, time | prototype: longest, time, states |
|---|---|---|
| review's st/x.sv, 1000 items | 42, 0.10 s | 39, 0.09 s, 28,543 |
| 500 items | 35, one line more than needed, 0.05 s | 35, 0.04 s, 19,390 |
| 3000 items | 35, 0.15 s | 35, 0.18 s, 84,390 |
| sum of 8000 | 42, 0.11 s | 39, 0.10 s |
| 300 mixed items | columns past the limit 11,777 | 6,813 |
| random nest, depth 11 | 44,585 past, 1.97 s | 44,099 past, 1.14 s |
| random nest, depth 13 | 290,092 past, 5.5 s | **294,573 past, 8.4 s** |
| `f(` 300 deep | 0.17 s | **killed: out of memory** |
| `{` 200 deep | 0.09 s | **killed: out of memory** |

- Clang's key as it is (no stack at all) gives 99 columns on st/x.sv and 34,849 on the mixed items. Ours tries a list's layouts as separate states at its opener, which clang does not, so the layout must stay in the key. [M]
- States grow in proportion to the items: about 28 per item. **Commit points are not needed for a flat list**, call or instance. I would leave them out: the condition for an exact commit is narrow (review), and the cut-off already gives what they were for.
- Open: memory. Each state copies its whole stack. The PR must share the stack between states (a linked list of levels, copied only where changed), and needs a bound for nesting. Clang leaves both deep inputs on 3 lines, 1807 columns long, in 0.15 s.
- Corpus with the prototype: 0 of 1376 files change at no limit, 60 and 40. [M] So only made-up inputs reach the limit today; after 8a-c real port lists may.

## 2. Target design
**2.1 Comment facts are input only.** CommentFacts holds two facts: the comment starts its line, the comment ends its line. No pass writes them after the lexer and parser. WrapMetadata::comment_role goes.

**2.2 One segment per statement.** Every broken list is a ListCandidate. searchable() and the line-by-line path go.

**2.3 One function gives a list's allowed layouts and its kind** from the options and the breaks inside it. read_lists() asks it for fixed breaks, can_break() for a chosen one.

**2.4 The block's layout is in the state (h).** At a statement block's `{` the state takes Kept or Broken, as a list takes its layout.
- Broken: the body is a child segment, solved on its own at the column the state gives. Its cost is added; the statement goes on at the `}`. Results are cached by block and column.
- Kept: the body's tokens are the statement's own.
- A break inside, fixed or chosen, allows only Broken. More than one statement at a limit does too, as today.
- overflowing_blocks(), break_block() and that loop go.

**2.5 The other retry.** With no limit, a refused statement has the user's breaks joined and is searched again. With 2.6 nothing is refused, so it goes in PR 9b. The reason it exists is a kept break where no layout has one: such a break must be joined before the search, by the one rule that keeps breaks (read_input_breaks()).

**2.6 Who lays out what, once the fallback goes**
| Shape | Owner |
|---|---|
| Struct, union, enum body | Child segment as in 2.4, always Broken. The statement sees the `}`. |
| Statement block in parentheses | 2.4 |
| Ports, parameters, modports, instances, enum items | ListCandidate (PR 8a-c) |
| Event lists, gate terminals, non-ANSI port rows, declarators | A list that may break and need not be one item per line (PR 8d, 8e) |
| Any other bracket with a fixed break inside | The bracket takes the break; its lines stand at the bracket's own level indent, as clang's plain ParenState |
| Two items of one level on a line (macro arguments that hold statements) | One opaque token per argument kept as text |
| Format-off region, whitespace-sensitive macro, inline comment of several lines | One opaque token |
| Conditional directive | None inside a run: branch runs resolve it. A stray one ends the segment. |

**2.7 Opaque text has two widths.** The first line's width decides whether it fits where it starts. The last line's gives the column of the next token. A line in between past the limit costs the same in every layout, so it is not charged.

**2.8 After the search, passes ask the line, not the role:** "starts a line", "ends a line". AlignPass is the only later reader. [R]

**2.9 One place decides.** After PR 9b no loop goes around the search, and the only owner of a break near a comment is must_break() / can_break().

## 3. When one search is enough [A]
Let L1 be the layouts the first read allows and W the winner. The second read turns W's chosen breaks after comments into fixed ones. If
1. L2 is a subset of L1,
2. W is in L2, and
3. each layout in L2 costs the same as in L1, up to one constant, and ties keep their order,

then W wins again. What each needs:
- **Subset.** Today can_break() and must_break() return true for a fixed start before they look at `no_line_break`, `no_line_break_in_operand` or the Whole layout, and `forced_` lets a list expand whatever its parent allows. So L2 has layouts L1 had not. Rule: a chosen break after a comment is possible exactly where a fixed one would be, with the same effect on every level around it.
- **Winner.** 2.3 and 2.4 must give W's list and block layouts for the fixed breaks too. The four causes seen in version 1's prototype A belong here: a run of comments, a list's kind after `comment_after_open()`, the start of a bracket's lines, and (c).
- **Costs.** The break costs the same fixed or chosen. No discount: a discount reorders the queue and can flip a tie.
- **State limit.** Past it the search is no longer exact, so this proof does not hold there. The second read has fewer states and a later cut-off. Gate: large inputs with comments must settle too; if they do not, they go in the report as known.

Not covered by the proof: two comments that depend on each other's break through AlignPass's yielding. The gates in section 5 look for it.

## 4. Branch runs (PR 10): "no layout" cannot happen
A token owned by an earlier run enters a later run with that run's decision.
1. **What is pinned:** break or no-break before each token, comment facts, bracket facts, and each list's and block's **layout at its opener**. New items of the later branch follow the pinned layout.
2. **Precedence in must_break():** first a line end that cannot be avoided (`//`, directive, end of opaque text that ends its line); then the pin; then every other rule.
3. can_break() follows the same order: a pinned or unavoidable break is always possible, a pinned no-break never, unless step 1 requires the break.
4. So each position has exactly one move or two, never none. Assert `must_break() implies can_break()` in every search. Today this is false: a `:` that must break under `no_line_break` is a dead state. [RM]
5. Price: the later branch's new items may run past the limit, since a pinned Whole list does not open for them.

Expected to settle: u1.sv, 444, 571, 966. 2069, 2231 and 209 are not traced. [M: prototype C does not settle 2069 or 2231]

## 5. Gates
Every PR: corpus drift at no limit / 60 / 40 / all_align; fuzz and generators no worse than the parent; [scaling]; independent review.

**New, for every comment PR:** tools/comment_gate.py REF NEW OUTDIR. It puts numbered comments into token gaps of the corpus, five copies per file (inline, block at a line end, `//` at a line end, both kinds on their own line), at limits 0, 40, 60. It checks:
- settle: a second run changes nothing;
- code: no token or comment lost or moved;
- limit: no file has more lines past the limit than with REF;
- twin: `/* c */` at a line end is laid out as `//` there, and on its own line too.

It fails if NEW has a failure REF has not. 

Its first results, 300 files, 12,038 comments per copy: [M]
- main has 2 unsettled comments at 60 and 2 at 40, all `/* c */` at a line end.
- twin at a line end: 5,667 of 12,038 fail in main at no limit. That is PR 11's work. b7 has 92 of 10,329 (200 files, another seed), so part-b's form of it is not complete either. It also has more lines past the limit than main in 13 files at 60 and 5 at 40 (that copy).
- twin on its own line: 940 in main, 0 after `fix/leading-comma-own-line-comment`.
- **limit needs judgement.** That branch adds 115 lines past 40 (12,672 to 12,787), since `, input b` is two columns wider than `input b` on its own. The new count is exactly the one main already has for `// c` there.

PR 12 also: reviewB2/nset.py (1368 small expressions with comments, limit 40). b7 has 0 unsettled, prototype A 221. [RM]

## 6. PR sequence
| PR | Content | Output change | Test that fails first | Risk |
|---|---|---|---|---|
| 1-3 | abded6a, 91d328d, own-line half of 260ac58 | corpus 0 | their own | low (reviewed, ready) |
| 5 | dc083ae without its shortcut | none | ratio of one long run of comments to many short ones | low |
| 6 | f, no `else if` rule | blank line in a statement; 2 corpus files | same column with and without a comment after the blank line | medium |
| 7 | b | a `dist` in a macro argument kept as text; corpus 0 | `// c` and `/* c */` give the same `dist` | low |
| S | i: clang's cut-off, layout in the key, shared stack, bound for nesting | large statements only | last item alike after 10 and 3000 items; `f(` 300 deep stays under a memory bound | medium: time and memory |
| 8a | Instances | items see their comma | a 3-connection instance past the limit | medium |
| 8b | Parameters, ports, modports | same | one per list | medium |
| 8c | Enum items | same | same | low |
| 8d | Event lists, gate terminals | they break for length | `@(posedge a or ...)` past the limit | medium: new breaks in user code |
| 8e | Declarators, non-ANSI port rows | same | `logic a, b, c;` past the limit | high: every long declaration at a limit, and the aligners read these lines |
| 9a | h: child segments; the retry over kept blocks goes | none meant | a kept block past the limit is solved in one search | medium |
| 10 | g | unbalanced chains only | u1.sv; 444, 571, 966 | high |
| K | j: own-line comment with code after it, and runs (ruling 1) | `/* a */ x = 1;` stays | that line, and `/* a */ /* b */ x` | medium: main splits them today |
| 11 | LineEnd from 0ba00fb, the rest of 260ac58, 3f385ca | a `/* c */` that ended its input line ends its output line | `a, /* e */` / `b` stays | medium |
| 12 | a + c + k | a comment before code goes with that code, or the line ends after it | the tests of 599f707, 25d7c20, 554881d, ca23ef2; prototype A's 4 causes | high: the core |
| 9b | d: opaque tokens; the fallback and searchable() go | statements with a region, frozen macro or inline comment of several lines | 897755b's test; a region in an expression past the limit; pe/t80/m2.sv with each shape in place of its comment | high: rare shapes, little corpus cover |
| 9c | d610480 | region in a list: one item per line | its 2, and ev/r.sv at 40 | low after 9b |
| 12b | b412df3 | a statement with an own-line comment of several lines is searched; corpus 1 file at 40 | its own, and pe/t80/m2.sv at 80 | low after 12 |
| L | l: `= {` stays together at a limit | plain code at a limit | `x = {` past the limit | medium: visible in user code; corpus not measured |

- **8d and 8e are new behaviour, not repairs.** Today these never break for length. [M: k.sv] I put them after 8c, because PR 9b needs them to have a layout. If you want no new breaks yet, PR 9b can take them as lists that break only at fixed starts, and 8d/8e can come last. That is my preference: it keeps user-visible change out of the refactor.
- Clang packs declarators (`int a, b,` / `c;`), and our port lists take one item per line. 8e needs a decision on which one.
- **b412df3 is on hold until after PR 12.** Alone it puts valid lines past the limit: with a multi-line own-line comment earlier in the call, `/* mode */ make_mode(...)` runs far past 80, where main breaks it (reviewB2/pe/t80/m2.sv). [M] The cause is k in section 1, which main already has for a `//` or no comment; the refusal in searchable() only hid it. No condition goes into searchable() for it.
- **PR 9 has the same problem**, for every shape the fallback lays out today. So I split it: 9a (the block's layout) stays before PR 10; 9b (opaque tokens, the fallback goes) moves behind PR 12.
- The price: until 9b, the line-by-line path must not choose a break after a comment, since it cannot see the lists around it. That is one switch on the search, removed with the path in 9b. The table is in the order I propose.
- 5's shortcut: I use the review's form, `nodes.size() == from + 1`: one new node, nothing to compare. It cannot change the result. PR S removes that code anyway.

**Dropped or joined:** as in version 1 (9d07944, 897755b, e525401, b69d890, b6329dd, e42baf9 dropped, tests kept; 25d7c20, 554881d, ca23ef2 in PR 12).

## 7. Where I disagree with the review
1. **(b), "right owner".** decide_list() is not the owner. The block's layout is, and mark_broken_blocks() decides it. See section 1.
2. **Commit points.** Not needed for flat lists. [M, table in (i)] Deep nesting needs something else.
3. **"IgnoreStackForComparison" as clang has it** is worse than the greedy finish here (99 columns against 42). The list layout must stay in the key. [M]
All other points are taken as written.

## Decisions for the coordinator
1. 8d/8e last, as new behaviour of their own? I recommend it.
2. PR S: is a bound on nesting acceptable (past it, a bracket's contents stay on one line), as clang leaves such input alone?

## Not checked
- Nothing in PRs 8-12, K, L or section 4 is built. 2.4's cost of solving child segments per column is not measured.
- PR S's prototype ran on made-up inputs and the corpus, not on the fuzz sets or [scaling]. Nested lists in the corpus are far smaller than its problem cases.
- Section 3 is an argument.
- k and l: seen by the reviewer; I ran only pe/t80/m2.sv.
- Clang's behaviour marked [RM] was not run again.
- Range formatting, Windows, macOS.

## Rulings on version 2 (coordinator)
1. Breaking event lists and declarators for length (8d, 8e) comes last, as new behaviour in PRs of their own.
2. No nesting bound as a first answer: the search copies each state's stack, so memory grows with states times depth. Share the
   stack between states (immutable, parent-linked levels) first. A bound only if that measurably fails, and never worse than main.
