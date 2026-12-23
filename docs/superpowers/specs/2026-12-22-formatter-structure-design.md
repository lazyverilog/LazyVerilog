# Formatter structure: one branch path, one annotator, one item parser

Status: draft for owner approval. Owner decisions are marked **(owner)**; calls
the author made are marked **(author's call)**.

## Why

Formatter fixes keep adding one rule per case: a keyword added to a list, one
more `prev_code()` scan, one more continuation condition. The structural audit
(clang-format as the reference, artifact "lazyverilog formatter 구조 감사",
built from commit c3449f0) traced most of them to two missing layers that
clang-format has:

- **No item structure.** clang-format's `UnwrappedLineParser` splits the file
  into lines (one statement, declaration or block header each) once. Every
  later stage knows "first token of a line = item start" and "a break inside a
  line = continuation". lazyverilog answers "does an item start here?" and "is
  this break a continuation?" in eight separate places
  (`at_statement_start()`, `prefixed_item_start()`, `after_timing_control()`,
  `follows_module_item_boundary()`, `starts_new_statement_keyword()`,
  `macro_statement_end()`, `continues_from_prev()`,
  `simple_statement_end_from()`/`controlled_body_extents()`), each with its own
  keyword list.
- **No single annotator.** clang-format's `TokenAnnotator` gives every token
  one `TokenType` in one place, and consumers only test it. lazyverilog keeps
  28 booleans in `TopologyFacts`, 99 inline predicates, and 38 `prev_code()`
  classification scans inside consumer passes (Wrap 11, Indent 3, Align 8,
  spacing 16). The same keyword sets are copied 5-7 times and disagree.

A third, smaller cause: when a file's `` `ifdef `` chains do not balance,
`branch_runs()` gives up and the whole file takes the legacy path, which keeps
three per-pass `` `ifdef `` state machines alive.

The owner wants these fixed at the root, so that new syntax stops costing one
exception each (**owner**: "케이스별로 고치기 쉽다면 끝도없어서 좋은 구현이
아니라니까"; remove per-context exceptions).

## Goals

1. One branch path: every file with a conditional directive is laid out per
   branch, balanced or not.
2. One annotator: every token's role and every bracket's kind is decided once,
   in the fact stage. Consumer passes read it and never classify.
3. One item parser: item boundaries, brace-less body extents and macro
   statement ends are decided once. "A break inside an item is a continuation"
   replaces the continuation whitelist.
4. The cost-based line breaker (spec
   `docs/superpowers/specs/2026-12-21-formatter-operator-breaking-design.md`
   on branch `docs/operator-breaking-design`, not yet on main) is built on
   the item structure: its "statement line" is an item.

## Non-goals

- No change to what the formatter decides on balanced, well-formed input,
  except the bugs listed under "Expected output changes". Each part is a
  refactor first.
- Not in these three parts (audit ranks 3, 4 rest, 6): the general alignment
  engine, the single break API for comments, moving block indentation onto
  item levels. They come later, on top of this.
- No slang syntax tree in the formatter path (see Approaches, B).

## Anti-goals

- A new keyword list, a new `prev_code()` scan in a consumer pass, or a new
  `` `ifdef `` state machine, added to make a case pass.
- An item parser that refuses input. Unparseable code, unexpanded macros and
  half-written files must still format, as today.

## Constraints

- Everything in `CLAUDE.md` "Formatter" still holds: token-based, idempotent,
  token stream never changes (`exit 2` safety), each pass writes only its own
  metadata, no `input_trivia` reads except the three listed exceptions, no
  per-pass `` `ifdef `` state machines inside a run.
- Header-only, `namespace svfmt`, C++ as the rest of `src/features/`.
- Each part is its own PR, squash-merged after an independent review and green
  CI on all platforms. Order: ① → ② → ③ (**owner**).
- Performance: format time stays within the existing `[scaling]` guards;
  ③ adds one linear pass.

## Approaches

### ① Unbalanced `` `ifdef `` (audit rank 7)

| | Approach | Trade-off |
|---|---|---|
| **A (chosen)** | `branch_runs()` accepts unbalanced chains; delete the two state machines that only the fallback uses. Keep SyntaxPass's machine, which also runs on the merged stream; replacing it is a later PR. | Small. Removes the fallback for every file. |
| B | Also replace SyntaxPass's merged-stream machine now (take each token's syntax facts from the run that owns it). | Bigger and touches the merge; split out so ① stays small. |

**Owner chose A.**

### ② One annotator (audit rank 2)

| | Approach | Trade-off |
|---|---|---|
| **A (chosen)** | `TokenRole` and `BracketKind` enums plus one `keyword_traits` table, filled once in SyntaxPass with a context stack; consumers read them; a test forbids classification scans in consumer passes. | Medium. Every later fix adds one role in one place. |
| B | Keep the booleans, dedupe the keyword lists into shared functions. | Small, but consumers still classify; the duplication comes back. |

**Owner chose A.**

### ③ Items (audit ranks 1 + 5)

| | Approach | Trade-off |
|---|---|---|
| **A (chosen)** | An item parser (`StructureParser`, a step of the fact stage): one forward, keyword-driven recursive-descent pass that splits tokens into items, as clang-format's `UnwrappedLineParser`. Every other pass reads items. | Large, but deletes the boundary and continuation lists. |
| B | Use slang's syntax tree for items. | slang cannot parse code with unexpanded macros or errors properly, and the formatter must format it. Stays a test oracle (`[cst-oracle]`). |
| C | Keep the eight deciders, move them behind shared helpers. | Small, but the lists stay and so does the stream of issues. |

**Owner chose A.**

## Design

### ① One branch path

`branch_runs()` (`formatter_branches.hpp`) returns an empty result only when
the file has no conditional directive. Every case that returns `{}` today
takes a run instead:

| Input | Today | New |
|---|---|---|
| Chain still open at end of file | `{}` | The chain is closed at end of file. Its branches are counted as if an `` `endif `` followed the last token. |
| `` `else ``/`` `elsif `` with no open chain | `{}` | A plain directive line: it opens no branch, belongs to whatever branch encloses it, and is present in that branch's runs. |
| `` `endif `` with no open chain | `{}` | Same: a plain directive line. |
| Second `` `else `` in one chain | `{}` | Starts one more branch, like `` `elsif ``. |
| Format-off region hides a directive of an outer chain (`disabled_region_hides_directive`) | `{}` | The region stays one token, printed as written, and acts as the conditional directives it hides that do not open and close inside it, in order (a hidden `` `else `` makes the region the chain's `` `else ``). Ignoring them instead would pair two `begin`s with one `end` in a run and leak an indent level (test "a hidden `else in a nested chain leaves the outer indent alone"). **(author's call)** |

Code after a chain whose branches differ in block depth (one branch opens a `begin` the others do not) follows the first branch, as clang-format does. **(author's call)**

A run may then hold code that does not compile (a stray directive, or a
region's own code in every branch of the chain it hides a directive of). That is accepted: the region and the
directive lines print as written, and the code around them is laid out as
well as the visible structure allows. **(author's call)** This is the same
trade clang-format makes with unbalanced chains, and it keeps the owner's
"every file is laid out per branch, no exceptions" rule.

With no fallback left, a directive inside a run is always `branch_resolved`.
The three `` `ifdef `` state machines then stand as follows:

| Machine | Where it runs | ① does |
|---|---|---|
| `IndentPass::run_blocks()` `struct Branch { level, outer_units, open_bodies, scope_net, scopes }` (`formatter_passes.hpp:6187-6268`) | layout runs only; acts only on unresolved directives | delete: dead |
| `continuation_context()` `struct Branch { prev, opens, questions, conditional_colon }` (free function, `formatter_passes.hpp:2262-2320`, called by WrapPass) | layout runs only | delete its `` `else ``/`` `elsif `` restore (dead). Keep its `` `endif `` restore: it is live in every run and is a layout rule (`` [`ifdef W 63 `else 31 `endif `` / `:0]` continues from `[`), not branch selection. It goes away with `continuation_context()` itself in ③. **(author's call)** |
| SyntaxPass `mark_pattern_key_colons()` (`formatter_passes.hpp:4193-4212`) | layout runs (inert there) and the merged stream, where directives are unresolved | keep: live on the merged stream. It must accept a stray `` `else ``/`` `endif `` without touching an empty stack, and a chain left open at end of file. |

Replacing the merged-stream machine is option B, a later PR; ③'s rule for
facts on the merged stream (below) makes it removable.

Kept on purpose (owner-decided directive rules, not fallbacks): lists that hold
a directive expand, a directive right after `(` or right before `)` turns the
list to block layout, alignment groups break at a directive line, directives
print at column 0 on their own line.

`CLAUDE.md` "Formatter": the sentence on `branch_runs()` drops "improper
nesting" and the format-off exception.

### ② One annotator

Three new facts in `formatter_token.hpp`, written only by SyntaxPass:

- `TokenRole role` on every token. It replaces the role booleans and the
  consumer-side guesses. Initial values (a value per thing a consumer asks
  today; a builder may add more, never a parallel boolean):
  - colons: `CaseItemColon`, `BlockNameColon`, `ItemLabelColon`,
    `StatementLabelColon`, `PatternKeyColon`, `UseClauseColon`,
    `MinTypMaxColon`, `TernaryColon`, `RangeColon`, `BitSelectColon`;
  - `?`: `TernaryQuestion`;
  - `<=`: `NonblockingAssign`, `LessEqual`; `=`: `Assign`, `DefaultValue`,
    `EnumValue`, `NamedArgValue`;
  - `#`: `DelayHash`, `ParameterHash`; `@`: `EventControl`;
  - unary vs binary for `+ - & | ^ ~& ~| ~^ !`: `UnaryOperator`,
    `BinaryOperator`;
  - `None` otherwise.
- `BracketKind bracket` on every `(`/`[`/`{`/`'{` and its partner:
  `ArgList`, `PortList`, `ParamList`, `InstancePorts`, `GateTerminals`,
  `SubroutineFormals`, `Concat`, `Replication`, `Pattern`, `Dimension`,
  `Repetition`, `BraceBlock`, `StructBody`, `Grouping`, `ControlHeader`,
  `EventList`.
- `keyword_traits(TK)`: one constexpr table, the only place that says which
  keywords open a scope, close a scope (and what they close), control a
  statement, start an item, or end a design unit. `is_close_block()`,
  `is_outer_close()`, `closes_design_unit()`, `is_basic_sv_item_boundary()`,
  `closer_matches()`, `is_control_keyword()`, `is_single_stmt_control()`,
  `closes_control_header()` and the inline lists in `at_statement_start()`,
  `follows_generate_control()`, `follows_module_item_boundary()` and AlignPass
  `control_owned` read it.

SyntaxPass fills them with a context stack of open brackets (what each open
bracket is, and the expression context inside it), as clang-format's
`AnnotatingParser` does with `Contexts`. The existing booleans that a role or
bracket kind replaces are deleted in the same PR; `enclosing_open` and the
depth facts stay.

Macro roles (the `[format.macros]` config lookup) move to the fact stage,
before SyntaxPass, so no fact reads a later pass's decision. Where MacroPass
decides a statement end today stays until ③.

Consumers (IndentPass, WrapPass, CommentPass, SpacingPass, AlignPass,
BlankLinePass) stop calling `prev_code()`/`next_code()` to classify and stop
calling the classification predicates (`is_instance_port_open()`,
`is_relational_less_equal()`, `is_struct_or_union_body_brace()`,
`in_prefix_position()` and the like); they read `role`/`bracket`. Hand-written
depth loops in consumers use `enclosing_open`/`matching_token`.
Walking to a neighbour for layout (the previous token's width, the token that
starts this line) is not classification and stays.

Guard: a test in `tests/test_formatter_invariants.cpp` reads
`src/features/formatter_passes.hpp` and fails if consumer code calls
`prev_code(`, `next_code(` or any retired predicate. Consumer code is each
consumer pass's body (found by `class XPass final` and brace matching) plus
the free functions only consumers call; most classification lives there, not
in the classes (`spacing_gap()`, `line_continues()`, `continues_from_prev()`
until ③ deletes it, `list_indent_rule()` and their helpers). The test names
those free functions in a list next to the check; a free function joins the
list when a consumer starts calling it. **(author's call)** A layout-only walk that needs a
neighbour uses a differently named helper (`prev_on_line()` or similar) so the
guard stays a plain text check. **(author's call)**

**As built (part ②)** (the lists above were the initial values; these are final,
copied from `formatter_token.hpp`; builder calls, not the owner's):

- `TokenRole`: None, CaseItemColon, BlockNameColon, LabelColon, PatternKeyColon,
  UseClauseColon, MinTypMaxColon, TernaryQuestion, TernaryColon, RangeColon,
  DelayHash, ParameterHash, EventControl, SamplingEvent, NamedItemDot,
  StreamOperator, BlockItemSemicolon, ForHeaderSemicolon, ForkBlock, Process,
  PropertyOperator, Prototype, DesignUnitOpen, DoWhileWhile, IntraAssignRepeat,
  ScopeOpen, ScopeClose, MacroArguments, ArrayNewInit, LoopHeaderOpen,
  CaseHeaderOpen, RandJoin, TaggedMember.
- `BracketKind`: None, ArgList, PortList, ParamList, SubroutineFormals, Concat,
  Replication, Pattern, Dimension, Repetition, BraceBlock, StructBody, Grouping,
  EventList, ControlHeader, Strength, Stream, EnumBody, ModportPorts,
  ConstraintBrace, ClassParameterPorts.
- `KeywordTrait` bits (30 of 32 used): ControlWithHeader, SingleStatementControl,
  OpensBlock, ClosesBlock, OuterOpen, OuterClose, BlockDesignUnitOpen,
  ClosesDesignUnit, UnitLevelSync, ProceduralBlock, TypeKeyword, NetType,
  DeclarationLeading, DeclarationScope, StatementHeaderOwner, ClosesHeaderOwner,
  GenerateControl, LoopWithHeader, OpensCase, CaseHeaderBreak, QualifiedStatement,
  ConstraintControl, Assertion, FinalHostAssertion, OpensUnconditionally,
  StatementSync, ModuleLikeHeader, ItemBoundary, GenericCloser, PropertyArguments.
- `LexemeFacts::macro_role`: the lexer sets each macro's `[format.macros]` role, so
  no fact reads MacroPass. SyntaxPass's statement-end walk reads facts only
  (`statement_end_walk`); later passes run it with MacroPass's decision.
- Spec changes: `StatementLabelColon`/`ItemLabelColon` are one `LabelColon`;
  `SamplingEvent`, `NamedItemDot`, `StreamOperator`, scope and block roles, and
  `MacroArguments`, `ArrayNewInit`, `LoopHeaderOpen`, `CaseHeaderOpen`, `RandJoin`,
  `TaggedMember` were added; the six last are roles, not bracket kinds (a kind would
  replace the `(`'s own kind).
  `Strength`, `Stream`, `EnumBody`, `ModportPorts`, `ConstraintBrace`,
  `ClassParameterPorts` were added to `BracketKind`; `InstancePorts` and
  `GateTerminals` were not (③).
- Deferred to ③ (need an item start, which the fact stage lacks): the statement
  label `:` and the case-item `:` where the statement start is needed;
  `NonblockingAssign` vs `LessEqual`; the instance-port `(` (`InstancePorts`);
  `DelayHash` vs `ParameterHash` before `(` (today every `#(` is `ParameterHash`);
  unary vs binary operators. `ForHeaderSemicolon` covers any `;` inside parentheses.
  Known pre-existing bug for ③ (macro statement ends): a do-while whose body is a
  configured macro, `do \`MY_STMT(x) while (c);`, puts the `;` alone on the next line.
- Guard `invariant: consumers do not classify tokens` has an `item_allowlist` of
  27 predicate names (closed: `CHECK(size <= 27)`), 25 calls (item-dependent
  predicates left to ③); ③ empties it. It checks the consumer classes and every
  free function they reach (75), except the sanctioned layout walks and a
  `shared_with_syntax_pass` list (`instance_name_before`, `macro_invocation_end`).
- ③ checklist (debt the guard does not catch or part ② left):
  - Indirect neighbour reads: 106 `kind_is`/`has_trait(tokens[var])` in checked
    consumer code, 46 of a variable a layout walk set (by name; the test prints both).
  - `has_trait` on a bracket owner: none left (WrapPass's `CaseHeaderBreak` and
    AlignPass's `LoopWithHeader` reads are `CaseHeaderOpen`/`LoopHeaderOpen`).
  - Roles vs kinds on one `(`: `MacroArguments`, `ArrayNewInit`, `LoopHeaderOpen`,
    `CaseHeaderOpen` sit beside the bracket kind; ③ picks which one wins.
  - Three "statement-block brace" readers: `opens_statement_block()`,
    `opens_brace_body()` (adds `StructBody`), and the raw `BraceBlock || StructBody`
    mid-SyntaxPass (`mark_case_items_and_macro_statements`), where `BraceBlock` still
    covers braces `mark_list_bodies()` later makes `ConstraintBrace`.
  - `TopologyFacts::header_keyword` has two writers (`mark_header_keywords()`,
    `mark_header_owners()`).
  - The lexer's scope walk (`formatter_lexer.hpp` ~1000-1110) keeps its own closer
    table, opener rules and generic-closer list, duplicating `closer_matches()`,
    `SyntaxPass::keyword_role()` and `GenericCloser`.
  - `KeywordTrait` is an unscoped `uint32_t` enum with 2 bits left: widen to
    `uint64_t` (and scope it) before the next traits.
  - A demoted brace's `;` keeps a stale `BlockItemSemicolon`.
  - SyntaxPass's `in_property` loop duplicates `in_arguments_of`.
  - Bug: a do-while whose body is a configured macro (`do \`MY_STMT(x) while (c);`)
    puts the `;` alone on the next line.
- Intended output changes (all fixes): an instance right after `endcase`,
  `join`/`join_any`/`join_none` or a nested `endmodule`/`endinterface`/`endprogram`
  is laid out as an instance, not a call; `final` and `program` end an unclosed
  group like `initial`/`module`; a `'{` holding a `;` (invalid SV) indents its
  lines as a pattern, not a block (controller's ruling).

### ③ Items

The item parser is a step of the fact stage. SyntaxPass runs in three steps,
in this order, and stays the only writer of these facts:

1. brackets and depth (`matching_token`, `enclosing_open`, depths) and the
   roles and bracket kinds that need nothing else (ternary `?`/`:`, unary vs
   binary, `#` delay vs parameter, concat vs pattern, ...);
2. the item parser (a `StructureParser` class SyntaxPass calls), which writes
   items and also the roles and bracket kinds that depend on where an item
   starts: `StatementLabelColon`, `ItemLabelColon`, `CaseItemColon`,
   `NonblockingAssign` vs `LessEqual`, `InstancePorts` vs `ArgList`,
   `GateTerminals`;
3. the remaining roles that read items.

This removes the loop where an item needs roles and a role needs item starts:
each fact is written once, by the step that has what it needs. MacroPass keeps
only its config-driven flags. **(author's call)**

The item facts:

```cpp
enum class ItemKind {
    Statement, Declaration, Instance, CaseItem, Label, Attribute,
    MacroItem, BlockHeader, BlockFooter, DirectiveLine, CommentLine, Unknown
};
struct Item {
    size_t first, last;   // token indices, inclusive
    int level;            // nesting level: design unit, block, brace-less body
    ItemKind kind;
    size_t parent;        // enclosing item (the header that owns this body), npos at top
};
// per token:
size_t item;              // index of the item the token belongs to
bool starts_item;         // first code token of its item
```

Facts on the merged stream: AlignPass and BlankLinePass run once on the
merged stream after a fresh SyntaxPass. Per-token facts that hold no token
index (`role`, `bracket`, `starts_item`, the token's item kind and level) are
copied from the run that owns the token, like pass metadata is today; facts
that hold indices (`matching_token`, `enclosing_open`, `item`) are recomputed
by the merged SyntaxPass's step 1 only. The merged stream runs no item parser
and no role step, so it needs no `` `ifdef `` handling for them; consumers on
the merged stream read only the copied per-token facts. **(author's call)**
This matches how branch runs work: every layout fact comes from a run that
saw one branch. `[cst-oracle]` checks both the runs and the copied facts.

How it parses:

- One forward pass, keyword-driven recursive descent over code tokens, as
  `UnwrappedLineParser::parseStructuralElement()`. It reads SyntaxPass facts
  (`matching_token`, `role`, `bracket`, `keyword_traits`) and never scans
  backward.
- An item ends at its `;`, at the `)` of a control header (the body is the
  next item, one level deeper, with this header as parent), at `begin`/`fork`/
  `{` of a block (header), at the matching `end*`/`}` (footer), and at the
  macro statement end below.
- Labels and attributes: `l1:` and `(* ... *)` before an item are `Label` /
  `Attribute` items that are prefixes of the item they precede (parent = that
  item); a break after them inside the same statement is a continuation.
  **(author's call)** This one rule replaces the per-prefix cases (statement
  label, case label, timing control, attribute).
- Timing controls `@(...)`, `#d` are part of the statement they control.
- Brace-less bodies (`if`, `else`, `for`, `foreach`, `while`, `repeat`,
  `forever`, `do`, `case` items, `randsequence` productions, block macros)
  are items one level deeper with the header as parent. This replaces
  `simple_statement_end_from()`, `begin_end_statement_end_from()`,
  `controlled_body_extents()` and `extend_over_conditional_branches()`.
- Macro statement end, decided once, in this order: the macro's configured
  role; else `LexemeFacts::ends_source_line` plus whether the next token can
  start an item; else the same-line shape checks `macro_statement_end()` does
  today. The result is only an item boundary. `may_end_macro_statement`,
  `macro_line_continues`, `MacroMetadata::ends_statement`, `keeps_line_break`,
  MacroPass's re-query loop, `juxtaposed_macro` and `is_macro_item_boundary`
  are deleted.
- Comments: an own-line comment between items is a `CommentLine` item
  attached to the next item (clang-format's `distributeComments()`); a trailing
  comment belongs to the item it trails.
- Directive lines: between items, a directive line is a `DirectiveLine` item
  at level 0. Inside an item (in a port list, an expression, a statement) it
  belongs to that item and does not split it: the code after it continues the
  item, as today. **(author's call)** No output change.
- Recovery: anything the parser does not recognise is an `Unknown` item that
  runs to the next `;`, to a block keyword or to a closer of an enclosing
  bracket/block, whichever comes first. It never fails.

How consumers use it:

- "Does an item start here?" → `starts_item`. "Is this line break a
  continuation?" → the break is inside an item (not before its first token).
  `continues_from_prev()`'s 18 continue conditions and 12 vetoes,
  `at_statement_start()`, `prefixed_item_start()`, `after_timing_control()`,
  `follows_module_item_boundary()` and `starts_new_statement_keyword()` are
  deleted; their callers read items.
- IndentPass takes brace-less body extents and their level from items. Its
  scope stack and header-part overrides stay for now (audit rank 6, later).
- A continuation line's indent is what it is today (+1 indent level, or the
  list's own rule from WrapPass). The line breaker changes it later.
- AlignPass's line rebuild (`push_line`) groups by item instead of by
  re-parsed lines where it decides what a line is; its per-aligner exclusion
  lists stay until the alignment engine (later).

Verification: `[cst-oracle]` grows to item boundaries: for every fixture slang
parses cleanly, every slang statement/member start must be a `starts_item`
token and vice versa (with the listed known differences, e.g. prefixes).

**As built (part ③)** (builder calls, not the owner's, except where a ruling is
named; copied from `formatter_token.hpp`, `formatter_items.hpp`,
`formatter_branches.hpp`):

- `ItemKind`: None, Statement, Declaration, Instance, CaseItem, Label, Attribute,
  MacroItem, BlockHeader, BlockFooter, DirectiveLine, CommentLine, Unknown.
  `None` only on a token no item owns.
- Item storage is per token, no `Item` side table (`TokenStream` stays a
  `std::vector<Tok>`). `SyntaxFacts` fields: `item_first` (the item's first
  token, prefixes included: its identity; the spec's `item`), `item_parent`
  (the owning header's first token, npos at the top), `starts_item` (true
  exactly on an `item_first` token), `item_kind` (the kind of the token's own
  part: `l1` and its `:` are Label, the rest of `l1: x = 1;` Statement),
  `item_level` (`uint16_t`: design unit 0, each block, brace-less body and case
  item body one deeper; a footer at its header's level), `item_body` (on a
  header's first token: `ItemBody` None, Block, BraceLess, Action -- an
  assertion's action, at the assertion's own level), `member_kind` (on the
  first token of a member of a brace body the item walk crosses whole: a struct
  or union body, a `with {` block inside parentheses).
- `StructureParser` runs as SyntaxPass's step 2: one forward walk with an
  explicit frame stack (no recursion), then `loose_cases()`, `macro_ends()` and
  `item_roles()`, which writes the roles that read items. One step looks back:
  a `[`'s declarator test walks back to its list element's start, never past
  its item's first token (a declaration of N declarators with dimensions is
  quadratic in N, as before ③).
- `TokenRole` added: NonblockingAssign, RelationalLessEqual, PrefixOperator,
  TrailingDimensionOpen, MacroItemEnd, MacroLineBreak, ExpressionMacroEnd,
  ItemComma, ListComma, DeclarationStart, PackedDimensionOpen. The parser also
  writes CaseItemColon, LabelColon and DoWhileWhile, and DelayHash vs
  ParameterHash before `(`. `BracketKind` added: InstancePorts, GateTerminals,
  InstanceParams. `KeywordTrait` is an `enum class : uint64_t` (30 bits used,
  `using enum` keeps the spellings).
- Spec changes: no `StatementLabelColon`/`ItemLabelColon` (part ②'s one
  `LabelColon` stays); unary vs binary is `PrefixOperator` on an operator with
  no left operand (read with the token's kind), not `UnaryOperator`/
  `BinaryOperator`; a `<=` with no left operand is a PrefixOperator. Macro
  statement end: `StructureParser::decide()` is the one place, in the spec's
  order (configured role; `LexemeFacts::ends_source_line` plus whether the next
  token can start an item; the same-line shape checks); its result is the
  MacroItemEnd / MacroLineBreak role on the invocation's last token.
  DeclarationStart is the parser's answer to "does a declaration
  var_declaration lines up start here" (`declares_variable()`), apart from the
  item kind: `localparam`/`let` are Declaration items with no DeclarationStart.
- Deleted: `continues_from_prev()`, formatter `at_statement_start()`,
  `follows_module_item_boundary()`, `simple_statement_end_from()`,
  `begin_end_statement_end_from()`, `controlled_body_extents()`,
  `extend_over_conditional_branches()`, `may_end_macro_statement`,
  `macro_line_continues`, `MacroMetadata::ends_statement`, `keeps_line_break`,
  `juxtaposed_macro`, `is_macro_item_boundary`, `macro_statement_end()` and its
  `CaseColons`, `statement_end_walk`, `stmt_end`, `indent_scopes_opened` (now
  `item_body`), `continuation_context()` and its `` `endif `` restore,
  `is_var_decl_line()`, `starts_variable_declaration()`,
  `is_instance_port_open()`, `is_relational_less_equal()`,
  `in_prefix_position()`, `mark_case_items_and_macro_statements()`, the guard's
  `item_allowlist` and `through_allowlist` (the consumer predicates ③
  retired are on its `retired` list). `prefixed_item_start()`, `after_timing_control()` and
  `starts_new_statement_keyword()` moved into `StructureParser` as private
  helpers; no consumer calls them. `mark_header_owners()` is
  `mark_class_parameter_ports()` and no longer writes `header_keyword`.
- Continuation (`line_continues()` in `formatter_passes.hpp`): a line break
  inside an item is a continuation; a line that starts an item continues
  nothing. The rules kept, each the item's own layout rather than a
  continuation: the line after a format-off region starts afresh; an own-line
  comment inside an item continues as the line under it does; a directive line
  and a whitespace-sensitive macro's arguments keep their lines; the user's
  break after a MacroLineBreak macro continues; an Allman block opener stands
  at its header's column; at the item's own depth, a unit or scope header, an
  instance and a case item's labels lay out their own lines, the item's `;`
  alone closes at the first line's column, and after a broken list's `),`
  (ItemComma) the next part starts at the item's column; a line in or after an
  attribute instance; a broken list's own lines (its opener, each element, a
  leading comma, its closer); a brace-body member (`member_kind`) and the body's
  `}`; a closer closes at its opener's line unless the delimiter's code starts
  on a later line.
- Merged stream: `SyntaxPass::run(tokens, Items::Skip)` recomputes the index
  facts (`matching_token`, `enclosing_open`, the topology facts) and runs no
  item parser; `format_tokens()` then copies from the run that owns each token
  `role`, `bracket`, `paren_depth`/`bracket_depth`/`brace_depth`, `item_kind`,
  `member_kind`, `item_level`, `item_body`, `starts_item`,
  `in_clocking_block`, `in_property_expr`, `in_production`, `in_covergroup` and
  `in_modport`; `item_first` is rebuilt from the copied `starts_item` and
  `item_parent` is npos (no merged pass reads it). Depths are copied, not
  recomputed: a `{` in each branch closed once after the chain would leave every
  later token one brace deeper (part ③'s one drift on files with conditional
  directives: blank lines the user wrote after such a declaration are kept).
- Output changes (all owner-accepted): the ③ rows (`localparam // p` /
  `P = 1;`, `#5 // wait` / `y = 1;`, `l1: // first` / `x = 1;` continue);
  the do-while macro bug (`do \`STEP(i) while (i < 4);`); brace-less body
  extents from items (`always @(e) #1 begin ... end` keeps its body in the
  block, an SVA `always` inside an `ASSERT` argument, `if (a) assert (c) x;
  else y;`); `else // c` / `if` nests and `else /* c */ if` splits and nests
  (clang-format); `case (s) inside // c`'s first item; `f // c` / `(a, b);`
  continues; an `` `ifdef ``-split declaration continues; a DV macro's
  arguments holding `;` (their comments 2 columns right: deferred);
  `` st = en `SEMI `` / `if (!rst_n)`; array instances take the plain-instance
  port layout; `union packed {...} // u` / `u;` continues at 6, not 4; a
  declaration inside another item is not var-aligned; a scoped target
  (`p::x =`, `pkg::name =`, `local::x =`) and a label without LabelColon join
  the statement `=` group (a statement label with LabelColon still splits it,
  as the spec says).
- ③ checklist, status:
  - Done: `has_trait` on a bracket owner (none left); roles vs kinds on one
    `(` (both stay: the role says what the token does in its item, the kind
    what the list is; documented above `TokenRole`); the statement-block brace
    readers (the raw mid-SyntaxPass read is gone; `opens_statement_block()` and
    `opens_brace_body()` answer two documented questions); `header_keyword` has
    one writer (`mark_header_keywords()`); `KeywordTrait` scoped and widened;
    a dropped brace's `;` loses BlockItemSemicolon; `in_property` is
    `in_arguments_of()`; the do-while macro bug.
  - Deferred: G6, the lexer's scope walk (`formatter_lexer.hpp`), which keeps
    its own closer table, opener rules and generic-closer list (a lexer fact
    stage of its own); G1, indirect neighbour reads -- the guard counts, not
    checks, kind/trait reads through a variable: 95 in checked consumer code
    (69 free functions reached), 39 of a variable a layout walk set (106/46
    before ③).
  - Duplicates left (task 9 review): AlignPass's var_declaration reader keeps
    its own copies of the parser's declaration walks (`var_decl_semicolon`,
    `previous_decl_name`, `first_top_level_delim`) for the columns; the parser
    has two declaration recognisers (`classify_named()` for the item kind,
    `declares_variable()` for DeclarationStart), which disagree on
    `my_if.mp ifp;` with no output depending on it.
  - Known perf issue, for the final wave: "formatter: item parser is linear"
    (`[scaling]`) is flaky -- ratios up to 3.27 against its 3.0 limit; the cause
    is `case_frame()`, O(n·depth).

### Then: the line breaker

After ③ merges, branch `feat/cost-line-breaker` rebases onto it and continues
from its plan's Task 3. Its "statement line" is one item, and its backward
scans for ternary `?`/`:`, nonblocking `<=`, unary role, statement start,
for-header membership and in-function-declaration read `role`, `bracket` and
items instead (ledgered as a carry on that branch).

## Expected output changes

Everything else is unchanged; drift on the external corpora the nightly
workflow pins (`.github/workflows/formatter-corpus-nightly.yml`; locally
`ibex`, `cva6`, `cv32e40p`) must show only these, and each gets a regression test in the PR that fixes it.

| Part | Input | Today | After |
|---|---|---|---|
| ① | `` `ifdef `` without `` `endif `` at the end of a file, with an `` `ifdef X `` / `` `else `` split `if` earlier | the `` `else `` branch's `if (b)` nests under `if (a)` | both branches at the same indent, as with the `` `endif `` present |
| ② | an instance right after `endcase` | laid out as a call (`sub u1(.a(a), .bb(bb));`) | laid out as an instance, like its neighbours |
| ③ | `localparam // p` then `P = 1;` | `P = 1;` at statement indent | continuation indent, as `wire // n` / `e;` |
| ③ | `#5 // wait` then `y = 1;` | `y = 1;` at statement indent | continuation indent |
| ③ | `l1: // first` then `x = 1;` | `x = 1;` at statement indent | continuation indent, as a case item's body |
| ③ | ``do `STEP(i) while (i < 4);`` | the `while` is read as a loop with an empty body | read as the `do`'s closing `while` |

Not fixed here, on purpose: a statement label still splits a statement
alignment group (needs the alignment engine).

## Left to the builder

- Exact role and bracket-kind names beyond the initial lists, and the context
  stack's shape.
- How `Item` storage is laid out (vector plus per-token index is the
  suggestion).
- The order of consumer migrations inside ② and ③, as long as each PR deletes
  what it replaces and the guards pass.
- How to name the layout-only neighbour helper for the ② guard.

## Testing

- Every existing formatter test passes unchanged in each PR (except tests that
  pin a listed bug; those change with the fix, called out in the PR).
- `[invariants]`, `[align-oracle]`, `[cst-oracle]`, `[scaling]` pass.
- ①: tests for each new row of the table (open chain at EOF, stray `` `else ``,
  stray `` `endif ``, double `` `else ``, hidden directive), each idempotent.
- ②: the guard test; `[cst-oracle]` checks roles where slang gives them.
- ③: `[cst-oracle]` item boundaries; one test per deleted decider showing the
  case it handled still formats the same.
- Drift: before/after on the external corpus per PR; only the listed changes.
