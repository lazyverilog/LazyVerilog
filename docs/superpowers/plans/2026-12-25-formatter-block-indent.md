# Block indentation from items: plan

Design: `docs/superpowers/specs/2026-12-25-formatter-block-indent-design.md`.

## Global constraints

- No output change on well-formed input, except task 5. After every task: build, `[formatter]`, drift
  against the binary before the task at three configs (default,
  `tests/fixtures/format_sweep/all_align.toml`, `column_limit = 60`): 0 differ, 0 refused, 0 non-idempotent.
- `item_level` keeps its meaning and its readers.
- Passes never classify tokens; the new facts are written in `StructureParser` only.
- One commit per task.

## Tasks

1. **The parser writes the facts.** Add `block_level` and `in_outer_unit` to `SyntaxFacts`
   (`formatter_token.hpp`), write them in `StructureParser` (`formatter_items.hpp`), log them
   (`formatter_log.hpp`), copy them onto the merged stream (`formatter_branches.hpp`).
   Unit tests first: nested units, `struct` in a port list, `with {` in an `if`, `begin` in a macro
   argument, brace-less bodies, `if/else` chains, a format-off region that opens a block, an extra `end`,
   `endfunction` over an open `begin`. Then a differential check, IndentPass's level against the formula, at both values of
   `default_indent_level_inside_outmost_block`, over fixtures and corpus: fix the parser until zero, or
   list the classes left (malformed input only) in the report. The check stays until task 3.
2. **`HeaderImport`.** The role, its rule in `line_continues()`, and the header overrides (`import`, `#`,
   the port list's `(`) go from `run_blocks()`. Delete helpers that lose their last reader.
3. **IndentPass is arithmetic.** Rewrite `run_blocks()` from the facts; delete the scope stack, closer
   table, outer-unit stack, `brace_less_bodies()`, `SyntaxFacts::nested_level`, the format-off replay and task 1's differential check.
   First repair `tools/mutate_formatter.py` (its mutants `nested-call-in-struct-body` and
   `formals-with-struct-body` match no code any more), in a commit of its own. Add a `[cst-oracle]` row for the block level and a mutant in `tools/mutate_formatter.py`.
4. **Docs and guard.** CLAUDE.md Formatter section, `docs/dev/formatter-contracts.md` (Broken code, indent);
   extend the invariant "consumers do not classify tokens" so IndentPass has no keyword read left.
5. **A struct body holding only macros is indented** (owner decision, 2026-12-24): one level, like a body
   with fields. Its body is a block for the parser too; failing test first; list the changed corpus files.
