# Part B2: one layout path for comments (design, version 3, no code)

Version 1: partB2-design-v1.md. Review: partB2-design-review.md.
Base: main 7b3cf7f (#305, same tree as c6d3a8f), plus abded6a, 91d328d and the own-line half of 260ac58. "b7" is part-b, 3f385ca.
[M] measured by me. [RM] measured by the reviewer, not repeated. [R] read in code only. [A] argument, not proved.
Clang: 23.1.8 run; source read at LLVM main, so lines may differ.

**What changed from version 2**
- PR S is built. Its numbers and its bound are in section 1 (i).
- (m) is new: the search had no LastSpace. PR 5b, before PR 6, is built.
- (n) is new: a macro argument that holds statements is never laid out. PR 7 waits for PR N.
- 9a keeps overflowing_blocks(), break_block() and their loop until 9b. The line-by-line path obeys PR 10's pins.
- 8d and 8e come last, as new behaviour.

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
| m | A level's next line was indented from the level's own indent, not from the line the level stands on. | The search state: clang's LastSpace. | 5b |
| n | A macro argument that holds a `;` is kept as text: no statement in it is an item, and nothing in it breaks for length. | The item parser (SyntaxPass's holds_statements): its statements are items. Then kept_macro_arguments() is left with whitespace-sensitive macros. | N |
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

### (i): built, fix/search-state-limit
- Past 10,000 states two states are equal if they agree in next token, column, start of line, the layout of the innermost list, and where the line may break next. Then 32 states per token, cheapest first. The levels are shared.
- The last part of the key is new since version 2. Without it a cheap state that can break nowhere stands for a dearer one that can, and 49 of 161 large random expressions cost more than on main. With it, 0 of 854. [M]
- Sharing the levels was not enough by itself: `f(` 3000 deep and `{` 200 deep still passed 8 GB, because the number of states grows, not their size. Hence the bound per token. [M]
- Against main at 40: `f(` 1000 deep 0.61 -> 0.17 s and 813 -> 73 MB; depth 11 nest 0.77 -> 0.16 s; depth 13 nest 3.45 -> 1.95 s, 300 -> 382 MB. [M]
- **Open: the depth 13 nest has more columns past the limit in total, 290,092 -> 365,939.** Its longest line goes from 19,774 to 90 and its cost from 176,773,149 to 760,620. The sum counts a line's columns once, the cost charges them per token, as clang does. The prototype's lower sum, 294,573, came from the missing key: its cost was 198,057,213.
- Corpus 0 of 1376 at no limit, 60, 40; 2 files with all aligners at 100, both better. [M]

### (n): a macro argument that holds statements (PR N, design)
Main today, limit 80. The same constraint in `randomize() with` breaks:
```
    `CHECK_RAND(
      item,
      if (valid) { x inside {[32'h0000_0000:32'h0000_ffff], [32'h0001_0000:32'h00ff_ffff], ...
    )
```
- **Wrong decision:** finish_roles() marks the argument list holds_statements when it finds a `;`. The parser then splits nothing in it into items, and kept_macro_arguments() forbids every break in it. That also covers the arguments beside it.
- **clang** formats such an argument: a `{}` in it is a child block, a list in it breaks, and it may break after a `;`. [M, C++ with a macro call]
- **Measured:** with kept_macro_arguments() true only for whitespace-sensitive macros, `if (c) { ... }` arguments come out right, `dist`, `inside` and calls included. Two statements side by side do not: `rd inside {cfg.gpr}; rd !=` / `gpr;` breaks in the second one, because to the search they are one expression. So the parser has to come first. Corpus: 27 files at no limit, 21 at 60, 25 at 40; columns past the limit 548,280 -> 544,831 at 60. One file is unsettled at no limit (riscv_instr_cover_group.sv), not traced.
- **Order:**
  1. StructureParser reads such an argument as a body: each statement an item, its `;` the item's end. No output change alone.
  2. holds_statements goes. mark_broken_blocks() treats a block in it as any other in parentheses, so block_as_text is left for frozen macros.
  3. The argument is one item of its list. Its statements break as a statement block's do: one that does not fit, or is followed by a broken one, starts a line.
- `begin`/`end`, `case` and `else` in an argument have no braces. They need the same item facts as in a body. Not measured.
- PR 7's `dist` rule then has no case where it makes a line longer: a block in such an argument breaks or fits.
- **To decide:** `` `M(x, a == 1; b == 2;) `` fits on its line: keep it (clang does, and main), or a line per statement? I recommend keeping it. And at no limit, 27 files change because a list the user broke once is then laid out: accept?

## 2. Target design
**2.1 Comment facts are input only.** CommentFacts holds two facts: the comment starts its line, the comment ends its line. No pass writes them after the lexer and parser. WrapMetadata::comment_role goes.

**2.2 One segment per statement.** Every broken list is a ListCandidate. searchable() and the line-by-line path go.

**2.3 One function gives a list's allowed layouts and its kind** from the options and the breaks inside it. read_lists() asks it for fixed breaks, can_break() for a chosen one.

**2.4 The block's layout is in the state (h).** At a statement block's `{` the state takes Kept or Broken, as a list takes its layout.
- Broken: the body is a child segment, solved on its own at the column the state gives. Its cost is added; the statement goes on at the `}`. Results are cached by block and column.
- Kept: the body's tokens are the statement's own.
- A break inside, fixed or chosen, allows only Broken. More than one statement at a limit does too, as today.
- For a searched statement overflowing_blocks(), break_block() and that loop are not used any more. They go with the line-by-line path in 9b, which fills `overflow` too.

**2.5 The other retry.** With no limit, a refused statement has the user's breaks joined and is searched again. With 2.6 nothing is refused, so it goes in PR 9b. The reason it exists is a kept break where no layout has one: such a break must be joined before the search, by the one rule that keeps breaks (read_input_breaks()).

**2.6 Who lays out what, once the fallback goes**
| Shape | Owner |
|---|---|
| Struct, union, enum body | Child segment as in 2.4, always Broken. The statement sees the `}`. |
| Statement block in parentheses | 2.4 |
| Ports, parameters, modports, instances, enum items | ListCandidate (PR 8a-c) |
| Event lists, gate terminals, non-ANSI port rows, declarators | A list that may break and need not be one item per line (PR 8d, 8e) |
| Any other bracket with a fixed break inside | The bracket takes the break; its lines stand at the bracket's own level indent, as clang's plain ParenState |
| Macro argument that holds statements | A body in its list's item: each statement an item (PR N) |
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
5. The line-by-line path, still there until 9b, reads the same pins: no break where one is pinned out, and a pinned break always.
6. Price: the later branch's new items may run past the limit, since a pinned Whole list does not open for them.

Expected to settle: u1.sv, 444, 571, 966. 2069, 2231 and 209 are not traced. [M: prototype C does not settle 2069 or 2231]

## 5. Gates
Every PR: corpus drift at no limit / 60 / 40 / all_align; fuzz and generators no worse than the parent; [scaling]; independent review.

**New, for every comment PR:** tools/comment_gate.py REF NEW OUTDIR. It puts numbered comments into token gaps of the corpus, five copies per file (inline, block at a line end, `//` at a line end, both kinds on their own line), at limits 0, 40, 60. It checks:
- settle: a second run changes nothing;
- code: no token or comment lost or moved;
- limit: no file has more lines past the limit than with REF;
- twin: `/* c */` at a line end is laid out as `//` there, and on its own line too.

Also, since the second review: a copy with a comment that starts its line with code after it, and one with two comments together; comment_gate/80/m2.sv as a fixed input, which fails 16c6047; the sum of display columns past the limit, not the count of lines; a twin that fails in a new way counts as new; the plain number of files that differ. It says nothing about blank lines, macros, directives or other options.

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
| 5b | m: LastSpace (built) | plain code at a limit; corpus 0 / 1 / 8 files | an `if (` on its own line after a case label; `=` on its own line | medium |
| 6 | f, no `else if` rule | blank line in a statement; 2 corpus files | same column with and without a comment after the blank line | medium |
| N | n: the parser reads the argument's statements | macro arguments with a `;`; corpus 20-30 files | `` `CHECK_RAND(item, if (v) { x inside {...}; }) `` past the limit | medium: visible in UVM code |
| 7 | b (built, on hold until N) | a `dist` in a macro argument kept as text; corpus 0 | `// c` and `/* c */` give the same `dist` | low |
| S | i: clang's cut-off, layout in the key, shared stack, bound for nesting | large statements only | last item alike after 10 and 3000 items; `f(` 300 deep stays under a memory bound | medium: time and memory (built) |
| 8a | Instances | items see their comma | a 3-connection instance past the limit | medium |
| 8b | Parameters, ports, modports | same | one per list | medium |
| 8c | Enum items | same | same | low |
| 9a | h: child segments; the retry over kept blocks goes | none meant | a kept block past the limit is solved in one search | medium. break_long_line() also fills `overflow`, so overflowing_blocks(), break_block() and the loop stay until 9b for that path |
| 10 | g | unbalanced chains only | u1.sv; 444, 571, 966 | high |
| K | j: own-line comment with code after it, and runs (ruling 1) | `/* a */ x = 1;` stays | that line, and `/* a */ /* b */ x` | medium: main splits them today |
| 11 | LineEnd from 0ba00fb, the rest of 260ac58, 3f385ca | a `/* c */` that ended its input line ends its output line | `a, /* e */` / `b` stays | medium |
| 12 | a + c + k | a comment before code goes with that code, or the line ends after it | the tests of 599f707, 25d7c20, 554881d, ca23ef2; prototype A's 4 causes | high: the core |
| 9b | d: opaque tokens; the fallback and searchable() go | statements with a region, frozen macro or inline comment of several lines | 897755b's test; a region in an expression past the limit; pe/t80/m2.sv with each shape in place of its comment | high: rare shapes, little corpus cover |
| 9c | d610480 | region in a list: one item per line | its 2, and ev/r.sv at 40 | low after 9b |
| 12b | b412df3 | a statement with an own-line comment of several lines is searched; corpus 1 file at 40 | its own, and pe/t80/m2.sv at 80 | low after 12 |
| L | l: `= {` stays together at a limit | plain code at a limit | `x = {` past the limit | medium: visible in user code; corpus not measured |
| 8d | Event lists, gate terminals | they break for length | `@(posedge a or ...)` past the limit | medium: new breaks in user code |
| 8e | Declarators, non-ANSI port rows | same | `logic a, b, c;` past the limit | high: every long declaration at a limit, and the aligners read these lines |

- **8d and 8e are new behaviour, not repairs, and come last** (decided). Today these never break for length. [M: k.sv] PR 9b takes them as lists that break only at fixed starts.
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
1. PR S: is the depth 13 nest's higher sum of columns acceptable, given section 1 (i)?
2. PR N: the two questions in section 1 (n).
3. lay_out_list() has a formula of its own for a list that opens at a line's end: from max(start of the line, the level's indent). clang uses LastSpace. Using it there changes 21 files at no limit and 112 at 40, with fewer columns past the limit (1,408,266 -> 1,406,045). One rule in place of two, but visible: `case (` / `{a,` becomes `case ({` / `a,`. A PR of its own? [M]

### Order of (k), measured on a prototype [M]
The break after a leading comment is one term in can_break_before(). It repairs all 7 cases that hold PR S. It does not settle alone:
- without PR S under it, 58 of 952 large statements change on a second run (greedy finish); with it, 0;
- two comments together (`foo(a, /* c1 */ /* c2 */ b, ...)`): the second run splits them (j);
- `, /* c */` at the end of an input line: 7 of 1958 at 80 (the line end of PR 11).

## Not checked
- Nothing in PRs 8-12, K, L or section 4 is built. 2.4's cost of solving child segments per column is not measured.
- PR N: only step 2 was tried, on a copy.
- Section 3 is an argument.
- k and l: seen by the reviewer; I ran only pe/t80/m2.sv.
- Clang's behaviour marked [RM] was not run again.
- Range formatting, Windows, macOS.

## Rulings on version 3 (coordinator)
1. Breaking event lists and declarators for length (8d, 8e) comes last, as new behaviour in PRs of their own.
2. Order for K: (B). Row j (comment runs), PR 11 (line-end fact) and the part of PR 12 that keeps chosen and fixed breaks equal
   come first, then K. K is not merged while two comments together stop settling.
3. No break is offered before `,` `;` `)` `]` after a comment: a comma leads an item only after a line that has to end.

## Order after the row j prototype (2026-12-25)

Row j and PR 11 are one decision: a comment breaks the line where the input did (it starts its
line, it ends its line). Alone they leave 13 comment cases at limit 40 and up to 31 generated files
that change on a second run, all because a break the search chose is treated differently once it is
read back as a fixed one. So that difference goes first:

1. Chosen and fixed breaks are equal inside the search: `read_lists()`, `mark_candidates()`, then
   `can_break()` (the last changes 32 corpus files at no limit).
2. A statement with a body inside it is searched around the body instead of line by line
   (`searchable()`); needs a short design.
3. Row j with PR 11, without a special rule for a comment after a comma.
4. K (break after a leading comment), then the multi-line comment search (16c6047).

## Order after step 1 (replaces the order above)

1. A fixed break is a break. Two PRs: a list or case item holding one does not fit its line (671cce1); an operand may break
   inside after an operator that starts the line (2634fe1).
2. Search around a body: `end while (` first, then `body_of()`; design below.
3. Row j with PR 11, no comma rule, plus the line break after a comment that leads an item; then "a level that may not break does
   not take a fixed break" (5befac0, held: before 3 it leaves 43 generated statements without a layout).
4. K, then 16c6047. The rest of step 2 (its PRs 3-7) may come after 3.

With no column limit a fixed break is taken anywhere, as clang-format does; only the search asks the level.

## Step 2 design: search around a body; the line-by-line fallback goes

### What happens today

`break_long_lines()` collects a statement's lines and calls `break_statement()`. When that returns false, `break_long_line()` searches each line alone: the columns of the lines before are lost, and a second run can read the result as something else. It returns false for two reasons: `searchable()` refuses the statement, or the search has no layout.

Statements of more than one line that take the fallback (step 1's sources, 1376 corpus files; the generated set is fuzzB_limit60, 5219 files):

| Who refuses | corpus, no limit | corpus, 40 | generated, 60 | Example |
|---|---|---|---|---|
| `searchable()`: a bracket with line starts inside that the search does not break in | 17 | 12 | 859 | `#(parameter type t = struct packed {` ... `}, ...)`; `@(posedge clk // c`; an argument of a whitespace-sensitive macro |
| `searchable()`: a comment of several lines | 3 | 2 | 2954 | `y = a + /* m` / `m */ b;` |
| `searchable()`: two items on one level | 4 | 0 (24 of one line) | 15 | `end while (a && ...);` |
| no layout: a fixed break inside macro arguments that hold statements | 8 | 8 | 533 | `` `DV_CHECK_RANDOMIZE_WITH_FATAL(req, // c`` / `a < 1; b < 2;)` |
| no layout: every level refuses the fixed break (0 today; with the held commit 5befac0, "a level that may not break does not take a fixed break") | 0 | 0 | 43 | 29: a list item led by a `/* */` (`{1, /* b */ [2 // c` / `: 3]}`), gone in a prototype that lets the line end after that comment. The rest: prose left by a broken comment, and `assign a = b, c = d ? e : // c` / `f;` |
| `searchable()`: text that is not laid out (format off), a directive | 0 | 0 | 397 | |

One-line statements are refused by the same function; there the line simply stays too long. `end while (...)` past the limit is never broken (12 lines in the corpus at 40, 6 at 80; `while` after a one-statement `do` is), nor is `@(posedge a or negedge b)` (589 at 40, 18 at 80), nor a line with a comment of several lines. That is the same defect, seen without a comment.

### What clang-format does

A lambda's body is not part of the statement's search. The tokens are children of the `{`: `formatChildren()` lays the child lines out on their own, at the indent of the level that holds the `{`, and the search goes on at the `}`. The body adds its penalty and one fact: whether the `}` starts a line. More than one child, or a comment at a line's end, means it does (`return false` = no layout on one line). A comment of several lines is one token: the line goes on after its last line, and `mustBreak()` ends the line after it. When there is no layout ("Could not find a solution") the line is left as it is.

We have the first half: a broken statement block in parentheses (`breaks_block`) is skipped (`bodies` in `break_long_lines()`), and its statements are searched after. Only `with {`, `->  {` and the like get it.

### The structure

**One question, `body_of(open)`: does this bracket hold items of its own on lines of their own?** The item parser knows it (`item_level` inside is one more, `starts_item`). If yes, the statement's search steps over the inside, and the closer is a fixed start of the statement. No bracket kind is named in the search. That covers a struct or union body and nested constraint sets, and the code that exists for `breaks_block`.

The rest are missing facts, each with one owner:

1. **Macro arguments that hold statements** (`holds_statements`): the parser does not split them into items, so they are neither a list nor a body. The parser should; then they are a body. Until then they stay whole, and the search steps over them as over a body.
2. **`end while (`**: `while` after `do ... end` is the tail of the `do` statement, not a second item. The parser marks it so; `searchable()` then sees one item.
3. **A comment of several lines** is a token with a first and a last line: `SegmentTokens::width()` gives the first, a new `tail()` the last, and the line ends after it, as clang does. Needs `comment_must_break_after()` to say so, or the second run differs. This changes text on a line today (`m */ b`).
4. **`@( ... )`** and the other kinds `breaks_inside()` leaves out: to be decided kind by kind against clang (`@(` as a grouping, a strength never).
5. **A comma between declarators** (`a = b, c = d`): no break after it is offered, so an operand after it may never break. The search needs that break (clang has it). It is the one real statement without a layout once a line may end after a leading comment.

**Then the fallback is not needed.** What is left is text the formatter does not lay out (format off, a directive's own lines inside). Such a statement keeps its lines, as clang does. `break_long_line()` and `break_statement()` become one function (a one-line statement is a statement with no fixed starts), and the rule for a refused layout is written once: keep the lines, and say so in a debug build's assert, so a new dead state fails a test instead of falling into another layout. At no limit the "join the user's breaks and search again" loop stays: it is about user breaks, not about this.

### Cost

- Search time: a body is skipped, so statements get smaller than their token count. A parameter list with structs is now one search instead of one per line: 58 lines in the largest corpus case; the state limit bounds it.
- Output: the corpus changes only where the table has a number, plus one-line `end while (` (12 lines at 40, 6 at 80) and `@( ... or ... )` (589 at 40, 18 at 80, by far the largest part). The declarators' comma is not counted yet.
- Risk: item 3 (comments) and item 1 (parser). Item 4 is small in code and the largest in output.

### PRs, in this order

1. `end while (`: the parser's fact. Small, 12 lines at 40.
2. `body_of()`: a struct body in a parameter list; `breaks_block`'s skipping goes through it. After this no corpus parameter list takes the fallback.
3. The comma between declarators gets its break.
4. Statements in macro arguments stepped over as a body.
5. Comments of several lines.
6. `@( ... )`.
7. The fallback goes: one function, one rule for no layout.

Row j with PR 11 needs 2 only (of its 18 unsettled places, the 15 I read all use the fallback; which row each uses must be read again after 2). So 1-2, then j, then 3-7 is possible too. The held commit goes in after the leading-comment break, which is part of j's step, and before 7.

### Open questions, answered (2026-12-25)

- 3: as clang-format: with initialisers each declarator on its own line past the limit, plain names packed.
- 5: yes, a comment's last line ends the line at no limit too, as clang-format does. It changes default output, so it is its own
  PR with the corpus diff read.
- Statements in a macro's arguments stay whole for now; splitting them into items is an open item, not part of this.

## Row j: the cause, and the step (2026-12-26)

Who an inline block comment belongs to is answered in three places: `can_break_before()` ("never before a comment"),
`line_break_slot()` (the token before it) and `comma_break_slot()` / `comments_leading()` (the code after it). We break the line
after `/* b */`; read again, the comment ends a line and belongs to the code before it, so the layout changes.

The fix: an inline block comment belongs to the code after it. A break allowed by the token before it (operator, `=`, comma,
opener) goes before the comment; a break after it is allowed, at clang-format's penalty of 1000, only when the comment starts its
line, with the code at the comment's column. One function answers for openers, commas and the search.

It removes: the "never before a comment" rule, the list of tokens after which a comment may be broken, `line_break_slot()`'s own
answer, and perhaps the held commit's special look at the code after a comment.

Order: first small PRs that stand without it (a comma after a comment's line; a statement after a leading comment is searched, if
main shows it; the column in a case item's statement; `dist` read before its block breaks), then the owner change with row j,
PR 11 and 5befac0, then K and 16c6047.

