# Formatter: block indentation from items — design

Owner-approved 2026-12-24: part C of the structure follow-up (audit rank 6),
after part B. Decisions: C1, the parser writes `in_outer_unit` and IndentPass
applies `default_indent_level_inside_outmost_block`; C2, a module header's
`import` stays at header + 1, as a continuation line of the header item.
Refactor: no output change on well-formed input.

## Why

clang-format's parser gives every line one `UnwrappedLine::Level`;
the indenter only adds columns inside the line. `IndentPass::run_blocks()`
still rebuilds levels from tokens with its own scope stack, outer-unit stack,
closer table and header overrides, though `StructureParser` already knows
every item's level, footer and brace-less body. Two owners of one fact.

## Today (`formatter_passes.hpp`, by name)

- `IndentPass::run_blocks()`: `IndentScope` stack over ScopeOpen/ScopeClose and
  block macros; `closer_matches()` (a copy of `StructureParser::closes()`) and
  `scopes_closed_by()` (recovery: `endfunction` pops an open `begin`, an extra
  `end` pops nothing); `OuterUnit` stack; `brace_less_bodies()`; replay of
  `disabled_region_scope_keywords` (`StructureParser::region()` does the same).
- Overrides there: header `import` (+1), header `#`, the `PortList` `(`, unit
  closers, the outermost opener at 0, conditional directives at 0.
- Kept as they are: `run_lines()`, `indent_shift`, WrapPass's `line_indent`,
  AlignPass's `shift_column_anchored_lines()`, the merged re-indent in
  `format_tokens()`.

## Design

1. `SyntaxFacts::block_level` (uint16_t), written by `StructureParser` for
   every token: the item's `item_level`, plus the blocks opened before the
   token in its item and still open there (a `struct` body, `with {` in
   parentheses, a `begin`/`fork` in a macro argument, and the block the
   item's own header opens), plus the brace-less bodies inside parentheses
   (what `nested_level` counts; that field goes with the old stack). The
   opener and the closer of a block stand at the level around it. So a
   header's tokens after its keyword are one level deeper than the keyword:
   a comment between `module m` and `#(` stands there today. A module
   header's own `#` and port list `(` are the exception: the parser gives
   them the keyword's level, and its `import` the keyword's level + 1. `item_level` keeps its meaning:
   WrapPass's search reads it.
2. `SyntaxFacts::in_outer_unit` (bool), written by the parser: the token is in
   the body of an outermost design unit.
3. IndentPass: `level = block_level - (option == 0 && in_outer_unit ? 1 : 0)`,
   `base_indent = level * indent_size`; a conditional directive is at 0. No
   stack, no keyword, no closer table.
4. Role `HeaderImport` on a module header's `import` keyword.
   C2's column is its `block_level` (point 1), at both values of the option.
   `line_continues()` answers false for a header's own `import`, `#` and
   `(`: whatever stands before the keyword (an attribute, `extern`), they
   are placed from the line the keyword stands on, and when that line is a
   continuation (`extern // c` / `module m // d` / `(`) WrapPass measures
   them from its column (`place_header_line()`). Every other header line
   past a prefix (`virtual class c // c` / `#(`) takes clang-format's one
   continuation indent, as before.
5. The merged stream copies `block_level` and `in_outer_unit`, as it does
   the other item facts.

Recovery on broken code is the parser's alone. Where the two owners disagree
today, the parser's answer wins only if the guard "broken code damages only
its own lines" holds; else the parser learns the missing recovery rule.
A token opens or closes a block in one place (`mark_block_level()`) and
wherever it stands: a written keyword, a `[format.macros]` block macro, a
keyword a format-off region hides, one in a macro's argument that its item
leaves unmatched. What a block macro stands for is not written, so its end
closes the innermost block of any opener but a design unit's, and any closer
closes a block it opened. Only a design unit's end keyword looks for its own
written opener first, then takes the macro's block, then the innermost unit.
A block's place is decided when it opens (`open_block()`) and never moved: one that a
macro's argument leaves open lies where the keywords would put it without the
macro, and after a closer in the same item an `else` goes on at the closer's
place (`go_on()`), anything else ends the brace-less bodies around. An
`end` or a `join` after `` if (c) `MY_BEGIN `` stands in the `if`'s column, the
macro's own end in the macro's. With no unit open its opener was
not read as one (an unknown macro, a typo): it closes nothing and stands at the
file's level.

Two old levels are wrong on well-formed code, and the parser's replace them
(ruled 2026-12-25): a block a format-off region opens right after a brace-less
body stood one level too deep, and with
`default_indent_level_inside_outmost_block = 0` a unit inside a file-level
block (`if (A) begin class c; ...`, an include fragment) stood at column 0.

One output change is decided apart from the refactor (owner, 2026-12-24): a
struct or union body holding only macros (no `;`) is a block like any body, so
its lines are one level in. `mark_struct_bodies()` runs before the brace roles
are set, and every `StructBody` `{` is a ScopeOpen.

## Deleted

`IndentScope`, `closer_matches()`, `is_declaration_scope()`,
`scopes_closed_by()`, `brace_less_bodies()`, the `OuterUnit` stack, the
format-off replay, the three header overrides.

## Risks

- Malformed input (extra closers, an open chain at end of file, format-off
  regions with unmatched keywords) can move.
- WrapPass measures with `base_indent`, so a wrong level also moves breaks
  at a limit.

## Verification

- Task 1 differential check, old `base_indent` against the new, at both
  option values, over the repo fixtures and the corpus: zero, or each class listed.
- Drift at three configs: 0 files differ, 0 refused, 0 non-idempotent.
- `[invariants]`, `[cst-oracle]` with a block-level row, a mutant in
  `tools/mutate_formatter.py`.
