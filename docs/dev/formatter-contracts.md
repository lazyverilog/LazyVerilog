# Formatter invariants and option contracts

`tests/test_formatter_invariants.cpp` checks properties every formatter output
must have, over a corpus and many option combinations. Example tests pin one
output each; these catch the corner cases nobody wrote an example for.

## Corpus

- `tests/fixtures/formatter_corpus/*.sv` — small style files, one theme each
  (nesting, comments, preprocessor, Verilog-95, classes, SVA, ...).
  `r_crlf.sv` keeps CRLF line endings (`.gitattributes`).
- `tests/rtl/hpc60/` — generated blocks. Files of 64 KiB or more run only
  with the default options.
- `tests/rtl/lazyverilog_formatter_corpus/rtl/` — macro-heavy header.

Add a file to `formatter_corpus/` when a bug needs a shape the corpus lacks.

`LAZYVERILOG_FORMAT_CORPUS` (directories, separated as `PATH` is) adds every
`.sv`/`.svh`/`.v` file under them to the corpus the oracles and the
syntax-coverage test read (`tests/formatter_corpus.hpp`). The nightly
formatter corpus job points it at the pinned external corpora; locally:

```bash
scripts/fetch-corpora.sh ibex cva6 cv32e40p
LAZYVERILOG_FORMAT_CORPUS=$PWD/tests/rtl/ibex:$PWD/tests/rtl/cva6:$PWD/tests/rtl/cv32e40p \
  build/lazyverilog-tests "[align-oracle],[cst-oracle],[syntax-coverage]"
```

The repo corpus is small: in December 2026 it held 519 parent/child syntax
shapes against 1,874 in ibex, cva6 and cv32e40p, and not one `a[i].b = c;`
(#237). `[syntax-coverage]` lists the missing shapes, most frequent first,
and the share of the external corpus's parent/child pairs whose shape the
repo corpus holds ("occurrences covered": most missing shapes occur once or
twice). The nightly fails under `LAZYVERILOG_SYNTAX_COVERAGE_MIN` (99%).

To close a gap: `tools/gen_expr_shapes.py <report> tests/fixtures/formatter_corpus/w_expr_shapes.sv`
writes one line for each missing expression-in-expression or
expression-in-context shape it has a template for, keeping the lines the
file already has; the rest (statements, declarations, coverage, SVA) go in
a hand-written fixture such as `x_tb_shapes.sv`.

## Configs

The default options, every aligner on, and 200 seeded random mixes drawn
from the option table (`kRandomConfigs`; the invariants test case stays
near 10 s in RelWithDebInfo). The tightness check runs its tight config
alone and over 8 random mixes with every aligner forced tight. A failure
names its config as `random_config(N)`; rebuild it in a test with the same
seed. The draw uses `std::mt19937` output directly, never
`std::uniform_int_distribution`, whose results differ between standard
libraries: macOS once ran other configs than Linux and Windows.

## Invariants

| Check | Holds when |
| --- | --- |
| throws | `format_source()` does not throw (token-stream safety) |
| not-idempotent | formatting the output again changes nothing |
| align-miss | every token AlignPass gave a `target_column` renders at that column, unless it starts its line |
| align-off-grid | with `tab_align`, an aligned column is a multiple of `indent_size`, from the left margin. A `,` no aligner places is not seen |
| align-loose | with all minimum widths 0, not adaptive and `tab_align` off (tab stops pad by design), an aligned column touches at least one member of its block: some line has only one blank (or its own spacing) before it -- or a line of the block without that column fills the section before it (`input alu_op_e op_i` sets where `[7:0]` starts on the `logic` lines; the longest port name sets where `[16]` starts; the last enum name has no `,`). The lines of one list are one block, up to a line of it still past `column_limit`; the later lines of a broken statement or declaration end one |
| call-too-long | `break_policy = "auto"`: a call left on one line does not end past `column_limit` when its `(` is inside the limit |
| comment-role | a comment read back from the output is own-line or trailing as it was formatted and one that describes the item before its comma (`a, /* c */` at a line's end, `ends_item`) still ends its line |

SyntaxPass decides a comment's role, and once the operators' roles are known,
which comments are an operand's (`mark_operand_comments()`); `formatter_breaks.hpp` is the only
reader among the passes (`formatter.cpp`'s safety net compares the comment
kinds of input and output). It says what the role means for the lines around the comment: an
own-line comment starts and ends its line, a trailing `//` and a `/* */` that
ends its source line after a comma (`ends_item`) end their line, a
break after a token goes after the comments that trail it, and a block comment
with code after it leads the next list item. One between an operator and its
operand (`a + /* x */ b`) is the operand's (`CommentLead::Operand`): the line
search may end a line before it, at the operator's cost. WrapPass writes the
comments' own breaks before any other. A list rule may take back the break before the token after a
`//`, never the comment's own: the `//` still ends its line, which is what
keeps `comment-role` true. Guard: invariant "only the break API reads a comment's
kind and role".

`align-miss` makes AlignPass keep its promises: an aligner sets a column only
where the renderer can reach it. A column a line's own text overruns (a long
initializer before `;`) gets no target on that line.

An adaptive `var_declaration` section keeps its configured width, so a
name wider than section3 + section4 overruns the preferred `,`/`;` column;
that column then moves to where the text ends instead of being promised
inside the name.

`call-too-long` looks only at calls the cost search is sure to have a reason
to break. It skips gate terminals, task and function formals (they follow
`[format.function_declaration]`), calls nested in another call or a bracket,
and, with `layout = "hanging"`, one-argument calls. Those skips are the
check's only: the search breaks a statement as a whole and may break a nested
call as readily as the call around it, or neither. Alignment padding is
subtracted, because WrapPass runs before AlignPass and does not count it.

`align-past-limit`: alignment gives way at `column_limit`. No line that
holds an aligned column ends past the limit (a trailing `//` comment not
counted). The engine settles this group by group (`rows_that_leave()` in
`formatter_align.hpp`): the lines that would not fit even in a group of their own
leave first, for they have to go in any order and widen the columns of the others.  Then
of the lines a group's columns push past the limit, the widest unpadded one leaves, the rows on either side of it are two groups, and
so on until every line fits. A narrower group moves no line further right, so
one walk from the widest line down finds them all; a group of thousands of
lines costs O(n log n). A row counts every line its columns move: its own, and
those that hang under a token on them.

## Option contracts

Each option owns some aspects of the output. Changing it may change those
and nothing else:

| Aspect | Meaning |
| --- | --- |
| breaks | which tokens share a line |
| blank | blank lines between lines |
| indent | leading whitespace of a line |
| space | whitespace between tokens on a line |

| Options | Own |
| --- | --- |
| `blank_lines_between_items` | blank |
| every `align`, `align_adaptive`, `*_min_width`, `*_width` | space, indent |
| `tab_align`, every `[format.spacing]` option | breaks, space, indent |
| `instance.port_indent_level` | space, indent |
| `indent_size`, `default_indent_level_inside_outmost_block` | breaks, indent, space |
| `function_call.*`, `function_declaration.*`, `module.*` | breaks, indent, space |
| `statement.begin_newline`, `statement.wrap_end_else_clauses` | all four |

`blank_lines_between_items = 0` has one exception: a blank line inside a
construct (between a module header's `)` and `(`, between two port
connections of a `bind`) breaks the line only while it is kept. Removed, the
construct joins again, because a break left in its place would be joined by
the next format. The contract test drops those blank lines from the two
external files that have them.

Spacing and alignment options own indent only through hanging continuation
lines, which sit under a column of the line above (`compute(alpha,` /
`        beta)`). Alignment options do not own breaks: WrapPass runs before
AlignPass and measures every line unaligned. Spacing options do: WrapPass runs before
SpacingPass, and `LineGeometry::gap()` measures every gap with `spacing_gap()`,
the same rule SpacingPass prints with, so a line is measured as it will be
printed.

`column_limit` is applied by one cost search (`solve_segment()`,
`formatter_line_breaker.hpp`), which `WrapPass::break_long_lines()` runs on a
whole statement: its operators and its lists together, not one list at a time.
The width is everything printed on the line, so the `;`, what follows a `)`
(`fn(a) ? x : y;`) and a trailing `//` comment count. There are no separate
length rules per list: `classify_list()` says only, by structure and options,
whether a list must break, may or must not. Each column past the limit costs
far more than a break, so when no layout fits the search may still break a
line to leave fewer columns past it. A statement the search cannot take whole
(`searchable()`) has each line that runs past the limit searched on its own.

A macro's arguments are a call's (`BracketKind::ArgList`, as clang-format
reads an unknown macro call): the search breaks inside them as inside a
call's arguments, and with no limit a user break there counts as in a call.
Only `kept_macro_arguments()` are not: arguments that hold statements
(SyntaxPass's `holds_statements`: a `;` in them outside a nested
parenthesis, a statement's or a brace body's item) and a
whitespace-sensitive macro's (MacroPass's `suppress_wrapping`). Those break
only at the macro's own list lines.

The indent comes from `LineGeometry::line_indent()`: the column the search gave
a line it placed (`WrapMetadata::line_indent`), else the block indent
`IndentPass::run_blocks()` set before WrapPass ran (the item parser's
`block_level`), or on a line of a broken list `list_indent_rule()`, the rule WrapPass
also sets those lines' indents by once it is done (`IndentPass::run_lines()`
takes them), plus a level on a line that continues its statement. A blank line
BlankLinePass keeps starts a line.

The invariants test checks, for every call left on one line that is not inside
another list or a bracket, that the end of that line `LineGeometry` predicts
(`column()` of the line's last token plus its width, the `;` and a trailing
comment included) equals the rendered one (`call-estimate`).

The search takes statements in source order and measures only up to the
statement it is breaking, so `LineGeometry` caches line starts, widths, indents
and gaps; `invalidate()` drops what a statement's breaks can change. Walking
back to the line's start for every query made a statement of n calls O(n^3).
`[formatter][scaling]` guards it.

The test flips every value of every option from eight base configs (default,
all aligners on, six random mixes) and
compares each corpus file's output with the base output. Lines are matched by
their text with all whitespace removed; once those differ, the breaks
changed and nothing finer is compared.

A new option goes into the table in `knobs()` with the aspects it owns.

## CST oracle

The formatter never uses slang's parser: it must format code that does not
parse, so SyntaxPass and WrapPass decide what a token is from the tokens
around it. `tests/test_formatter_cst_oracle.cpp` keeps those heuristics
honest on code that does parse. For every corpus file slang parses without
errors, each formatter token is matched by source offset to the syntax node
that owns it, and these facts are compared with the grammar:

| Fact | Grammar |
| --- | --- |
| `role` `DesignUnitOpen` | keyword of a module/interface/program/package header, class, checker, primitive or config |
| `role` `Prototype` | `function`/`task` of a body-less prototype or DPI export; `class` of `typedef class` |
| `bracket` `PortList` | `(` of a unit header's ANSI or non-ANSI port list (not a modport's) |
| `role` `CaseItemColon` | `:` of a case, pattern-case or randcase item |
| `bracket` `Replication` | inner `{` of `{n{...}}` and `'{n{...}}` |
| enum body (`WrapListKind::EnumBody`) | `{` of an enum type |
| `role` `BlockNameColon` | `:` of a block name |
| `role` `PatternKeyColon` | `:` after a key of an assignment or structure pattern |
| `bracket` `ArgList`/`PortList`/`SubroutineFormals` | every `(` of an argument list is one (one way) |
| `bracket` `ParamList` | every `(` of a parameter port list or value assignment is one (one way) |
| `role` `DeclaratorName` | name of each declarator of a variable, net, genvar or member declaration without a type body, and of a port, header or body; a macro only where no word past the type can be the name (`` my_t `NM ``, not `` logic a `KEEP ``) |
| `role` `InitializerAssign` | `=` of such a declarator's initializer |
| `role` `ConnectionOpen` | `(` of a named port connection, or of a named parameter override of an instance |
| `block_level` (separate test, "block levels agree with slang's nesting") | how many blocks and brace-less bodies each source token stands in, on the branch slang compiled |
| `starts_item` (separate test, "items agree with slang statement and member starts") | first token of every statement and member slang reports, both ways, on the branch slang compiled and on the merged stream; the item parser's granularity differs on purpose where `start_difference()` names the class (a footer, `else`, a do-while's `while`, a case item's labels, a constraint block item, a property body; a block opener in its header, a timing control, an ANSI port, a class-item qualifier, a header import, an assertion's null action, a bind's instantiation) |

"One way" facts are wider than the grammar node on purpose:
a call-shaped `(` (`ArgList`, `PortList`, `SubroutineFormals`) includes
instance ports and gate terminals, and a `ParamList` also opens a `#(` delay.
Only a `(` the grammar calls an argument or parameter list and the
formatter missed is a mismatch.

Tokens with no syntax node of their own -- inactive `ifdef` branches, macro
expansions, included files -- are skipped. Both oracles parse a file as a
project compiles it (`tests/formatter_corpus_tree.hpp`): with its own
directory and the `+incdir+` / `+define+` lines of a `lazyverilog.f` beside
it as include dirs and defines, so the hpc60 blocks, which `include their
`params.svh`, are checked too. Only the file's own tokens are compared; the
header's are in another buffer.

A new topology fact gets a row here and in `facts()`. Constructs the corpus
does not hold are texts in "formatter facts agree with the slang syntax tree:
rare constructs".

## One alignment engine

`AlignEngine` (`src/features/formatter_align.hpp`) computes every aligned
column, as clang-format's WhitespaceManager does. It reads no token. An
aligner in AlignPass gives it two things:

- an `AlignerSpec`: the cells (a field of text and the token after it that the
  column places), their minimum widths and blanks, and what ends a group;
- one `AlignRow` per line or list element: the width of each field and the
  tokens to place, read from the item parser's roles (`DeclaratorName`,
  `InitializerAssign`, `ConnectionOpen`, `ItemComma`, ...).

A new aligner is a spec and a row reader. When a row cannot say what a
construct needs, the model gets a field for it; the aligner computes no column
itself. The invariant "the alignment engine computes every column" checks that:
only the function that takes the engine's columns and the one that moves them
with their line may set a `target_column`. It is a check of the source text: it does not see a write
through a reference to the whole `AlignMetadata`, and it says nothing about how
a row reader reads its tokens.

A row reader classifies nothing either. Which operator a statement assigns
with (`StatementAssign`, `NonblockingAssign`), where a declaration ends
(`DeclarationEnd`), which `[` opens a declarator's dimension
(`TrailingDimensionOpen`) and what a port starts with (`PortDirection`,
`PortTypeName`) are the item parser's roles. The invariant "consumers do not
classify tokens" checks that AlignPass asks no token's kind, trait or depth
but for two lexical reads it lists: the `assign` that counts for the target's
column, and a `{` left open at the line's end.

`tests/test_formatter_align.cpp` tests the engine on hand-made rows, and
`tests/test_formatter_regressions.cpp` the aligners on source text.

## Align oracle

The aligners also decide from the tokens around them which lines are theirs.
`tests/test_formatter_align_oracle.cpp` formats each cleanly parsing corpus
file with no aligner on and with one aligner on, and checks that every code
token whose blanks before it (or whose column, at a line start) changed sits
inside a syntax node that aligner owns:

| Aligner | Syntax |
| --- | --- |
| `var_declaration` | data, net and genvar declarations; class properties; struct members |
| `port_declaration` | port declarations and ANSI/non-ANSI port lists |
| `statement` | expression statements, continuous and procedural assigns, parameter declarations, coverpoint and cross bins, `option`/`type_option` assignments |
| `instance` | module, interface and gate instantiations |
| `enum_declaration` | enum types |
| `modport` | modport declarations |

`axil_in_ifs[i].awready = r;` padded as a declaration (#237) fails it. A new
aligner gets a row here and in `aligners()`.

## Nightly corpus job

`.github/workflows/formatter-corpus-nightly.yml` runs, over ibex, cva6 and
cv32e40p: the two oracles; `tools/format_corpus_sweep.py` (no refusal, no
crash, idempotent) under each config in `tests/fixtures/format_sweep/`; the
syntax-coverage list; and, in a second job, line and branch coverage of
`src/features/formatter*` by the `[formatter]` tests
(`-DLAZYVERILOG_COVERAGE=ON`, gcovr). Reports are in the job summary and the
uploaded artifacts; the coverage job also uploads its Cobertura report to
Codecov by OIDC (no token secret; needs the Codecov GitHub App on the org).
`codecov.yml` keeps Codecov informational.

## Drift on pull requests

`format_corpus_sweep.py --baseline <old fmt>` also formats each file with
another build and groups how the output moved by shape: names, numbers and
strings blanked, a dimension's contents collapsed to `[]`, keywords and
whitespace kept, keyed on a hunk's first line out and first line in. A change
that moves one construct everywhere reads as one group, with its count and an
example. `.github/workflows/formatter-drift.yml` runs it on every pull
request that touches the formatter: the pull request's build against its
base's, over ibex, cva6 and cv32e40p, under the sweep configs, into the job
summary. Drift is for review; a refused, crashing or non-idempotent file
fails the job.

## Mutation testing

`tools/mutate_formatter.py` breaks one classifier at a time on purpose
(the item parser's `StructureParser::declares_variable()`, which sets
`DeclarationStart`; `mark_struct_bodies`, the list decisions around struct
bodies, ...), rebuilds the tests and runs `[formatter]~[scaling]`. A mutant
the tests do not kill is a decision no test pins down: add a test that fails
with it. Each mutant is one exact snippet of its source file
(`formatter_items.hpp` or `formatter_passes.hpp`) that must occur once there,
so a refactor that moves one makes the tool stop and ask for it to be
re-derived. It takes one
rebuild per mutant (about 10 minutes each), so it is run by hand, not in CI;
add a mutant for each new classifier.

## Broken code

The formatter must not let one syntax error spread past its own lines.
SyntaxPass drops a `(` or `[` still open at a keyword that can never stand
inside one (`endmodule`, `always_ff`, `assign`, `begin`, ...) or at a `;`
outside a `for` header, a macro argument and an assertion's property; a
unit-level keyword drops unclosed braces too. The item parser closes blocks by
kind (`StructureParser::closed_block()`, whose comment has the table):
`endfunction` also closes a `begin` left open inside the function, an extra
`end` with no `begin` to close closes nothing. What a `[format.macros]` block
macro opens or closes is not written, so its end closes the innermost block
whatever opened it, and any closer closes a block it opened; a design unit is
the exception: only its own kind of keyword ends it, and that looks for its own
unit first. One that names no open unit (`endclass` in a module) closes a
macro's innermost block, else the innermost unit, and with no unit open
nothing, standing at column 0. The levels it leaves are `block_level`;
`IndentPass` recovers nothing of its own. Guard: "broken code damages only its
own lines" in `tests/test_formatter_regressions.cpp`.

A keyword or block macro opens or closes its block wherever it stands
(`StructureParser::mark_block_level()`, the one place): at an item's edge, in a
macro's argument (`` `W(begin) ``) or hidden in a format-off region. Its place
is decided once, when it opens (`open_block()`): a block that a macro's
argument leaves open lies where it would without the macro
(`` `W(end else begin) ``, `` if (a) `W(if (b) begin) ``). Guard: "a
macro in place of a block's keyword moves no other line" in
`tests/test_formatter_invariants.cpp`.

Merge conflict markers (`<<<<<<<`, `|||||||`, `=======`, `>>>>>>>` at
column 0, then a space or the end of the line) are lexed as one token per
line and take the conditional-directive kinds, as in clang-format: the
marker lines stay verbatim at column 0 and each side is formatted as an
`` `ifdef `` branch. Guard: "merge conflict markers stay intact".
