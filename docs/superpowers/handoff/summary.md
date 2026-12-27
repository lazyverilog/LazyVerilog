# Formatter structure, next parts: summary (2026-12-24, origin/main d63b323)

Drafts: A-align-engine.md (audit rank 3), B-comment-breaks.md (rank 4 rest),
C-block-indent.md (rank 6). Parts ①②③ are merged.

## Order: B → C → A

1. B, one break API for comments (S–M, low risk). No output change expected.
2. C, block levels from items (M, medium risk). No output change on well-formed input; malformed recovery may differ (guarded).
3. A, one alignment engine (L, medium–high drift risk). Refactor first: zero drift; each unification an owner-approved follow-up.

## Sizes

| Part | Lines (add / delete) | Tasks |
|---|---|---|
| B | +120 / −200 | 4 |
| C | +80 / −190 | 4 |
| A | +900 / −1,800 | ~10 |

## Owner questions

- A1. `port_declaration.section5_min_width = 0` turns off ANSI port comma alignment (formatter_passes.hpp:5808, 5813, 5824). Rule: 0 never selects a mode. Align them?
- A2. Group boundaries: a comment line continues a var group but ends a statement group; blank lines end none. clang ends groups at both by default. Keep per aligner, or unify (which way)?
- A3. Statement rows inside a loop's `begin` body are never aligned (4782-4815, performance-era, not clang). Keep?
- B1. Delete CommentPass and CommentMetadata::force_own_line (WrapPass sets the same breaks)? Pass list in CLAUDE.md changes.
- C1. default_indent_level_inside_outmost_block = 0: parser takes the option (clang NamespaceIndentation), or parser writes `in_outer_unit` and IndentPass applies it?
- C2. Module header `import` at header + 1 level, as a continuation line of the header: keep?

Findings: two writers set ANSI port columns (5412-5448, then 5649-5836). Possible bug: modport `),` break at 3596 not moved past a trailing comment.

## OWNER DECISIONS (2026-12-24, "모두추천대로")
- Order B → C → A.
- A1: s5 = 0 aligns ANSI port commas too (0 = no minimum only).
- (DROPPED by the owner on 2026-12-27, see ALL-OPEN section 4) A2: every aligner ends a group at a comment line AND a blank line (clang default AcrossEmptyLines/AcrossComments false). Output change for align users accepted.
- A3: drop the loop-begin-body exception; statements in loop bodies align like any block.
- B1: delete CommentPass and CommentMetadata::force_own_line.
- C1: parser writes `in_outer_unit`; IndentPass applies default_indent_level_inside_outmost_block.
- C2: keep header `import` at header + 1, as a continuation line of the header item.
