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
   every token: the item's `item_level`, plus the blocks opened inside the item
   and still open there (a `struct` body, `with {` in parentheses, a
   `begin`/`fork` in a macro argument). The opener and the closer of such a
   block stand at the level around it. `item_level` keeps its meaning:
   WrapPass's search reads it.
2. `SyntaxFacts::in_outer_unit` (bool), written by the parser: the token is in
   the body of an outermost design unit.
3. IndentPass: `level = block_level - (option == 0 && in_outer_unit ? 1 : 0)`,
   `base_indent = level * indent_size`; a conditional directive is at 0. No
   stack, no keyword, no closer table.
4. Role `HeaderImport` on a design unit header's `import` keyword.
   `line_continues()` answers true for it, so C2's column is the general
   continuation indent, not an override. The header's `#` and `(` are tokens
   of the header item, so they have the header's level already.
5. The merged stream copies `block_level` and `in_outer_unit`, as it does
   the other item facts.

Recovery on broken code is the parser's alone. Where the two owners disagree
today, the parser's answer wins only if the guard "broken code damages only
its own lines" holds; else the parser learns the missing recovery rule.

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
