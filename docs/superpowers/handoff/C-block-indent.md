# C. Block indentation from items (audit rank 6)

Status: draft for owner approval. Base: origin/main d63b323.

## Why

clang gives every line one UnwrappedLine::Level from the parser;
ContinuationIndenter adds columns inside the line. IndentPass::run_blocks()
still rebuilds levels with its own scope stack, outer-unit stack, closer table
and header overrides, though the item parser (③) knows every item's level,
footer and brace-less body. ③ left this alone on purpose.

## Current state (formatter_passes.hpp)

1. IndentPass::run_blocks() 4552-4693:
   - scope stack IndentScope (4490-4493) over ScopeOpen/ScopeClose and BlockBeginLike/BlockEndLike macros, closed by closer_matches() (4495-4520, copy of StructureParser::closes(), formatter_items.hpp:276-301) and scopes_closed_by() (4529-4544; extra-end/endfunction recovery);
   - OuterUnit stack (4570): default_indent_level_inside_outmost_block, nested units, unit closers;
   - brace_less_bodies() (458-490, from item facts);
   - format-off replay of disabled_region_scope_keywords (4580-4615; parser region() does the same, items.hpp:1663-1685);
   - overrides: header import +1 (4645-4648); header `#` (4649-4650); PortList `(` at header indent (4653-4655, find_header_keyword_before); unit closers (4660-4663); outermost opener at 0 (4664-4666); directives col 0 (4667-4668).
2. WrapPass line_indent/indent_anchor (cost search, list_indent_rule()).
3. run_lines() 4697-4707.
4. AlignPass indent_shift (shift_column_anchored_lines() 6135).
5. format_tokens() merged re-indent (formatter_branches.hpp:292-317).

Item facts: item_level, item_parent, item_body, member_kind.

Known differences item_level vs run_blocks level (confirm in Task 1):
outermost unit body with option = 0; blocks crossed whole by the item walk
(struct/union bodies, `{` ScopeOpen in parens like `randomize() with {}`,
begin/fork in macro args); header import (+1); malformed input (extra
closers, open chain at EOF, format-off regions).

## Design

- block_level (new SyntaxFacts uint16_t from StructureParser): item token → item_level; inside an item → item_level + blocks opened inside it still open (clang Line.Children). One rule.
- in_outer_unit (parser fact, or parser reads the option — C1). Level = block_level - (option == 0 && in_outer_unit ? 1 : 0).
- Header import (C2): role HeaderImport; continuation line of the header item (line_continues() true) → header + indent_size. `#` and `(` overrides go.
- Directives stay col 0.
- run_blocks() becomes: base_indent = level * indent_size + directive rule. Recovery is the parser's alone.
- run_lines(), indent_shift, branch re-indent stay.
- Merged stream copies block_level and in_outer_unit.

## Deleted

IndentScope, closer_matches(), is_declaration_scope(), scopes_closed_by(),
brace_less_bodies(), OuterUnit stack, format-off replay, three header
overrides, find_header_keyword_before's IndentPass use. run_blocks ~140 → ~25 lines.

## Risks

None on well-formed input expected. Malformed input may differ — guard
"broken code damages only its own lines" (test_formatter_regressions.cpp) and
formatter-contracts.md "Broken code". WrapPass measures with base_indent, so
level changes change breaks under column_limit. Keep item_level meaning
(searchable() 3911-3920) — separate block_level.

## Verification

Task 1 differential test (old run_blocks vs new level, both option values,
repo corpus + LAZYVERILOG_FORMAT_CORPUS) → zero or owner-accepted classes;
[cst-oracle] row "block level"; tests unchanged; [invariants]; drift zero
(default, all_align, limit 60); mutant in tools/mutate_formatter.py.

## Tasks

1. Parser writes block_level, in_outer_unit; differential test; fix parser to zero diffs or list them.
2. HeaderImport role + line_continues() rule; drop three header overrides; zero drift.
3. Rewrite run_blocks; delete scope stack, closer table, outer-unit stack; merged copy list; [cst-oracle] row.
4. Docs: CLAUDE.md Formatter, formatter-contracts.md Broken code + indent paragraph.

## Owner questions

C1. Option applied by the parser, or IndentPass via in_outer_unit?
C2. Header import at header + 1 as a continuation line: keep?
