# Code action: register a macro's formatter role — design (short)

Owner-approved 2026-12-23 (recorded as backlog) and 2026-12-24 ("전부다
진행해"). Principle the owner chose: formatting output stays a function of the
file plus the config only (clang-format style). The formatter never reads
macro definitions itself; the LSP helps the user write the config.

## Intent

The formatter must guess what an unknown macro expands to. For example,
`` x = `FOO `` then `logic y;` on the next line: without knowing that `FOO`
ends in `;`, the formatter reads `logic y;` as a continuation (6 columns).
The fix today is a config line the user must know to write:

```toml
[format.macros]
statement_terminator_like = ["FOO"]
```

The index already stores every `` `define `` body (`MacroEntry::body`, used by
hover). The LSP can propose the line.

## Goal

A code action on a macro usage whose role is not configured, offered when its
definition is found in the index and its body maps to one role:

| body | role |
|---|---|
| ends with `;` (after trimming, ignoring a trailing comment) | `statement_terminator_like` |
| a complete statement or block: starts with `begin`/`if`/`for`/`case`/... and ends with `end`/`;` | `statement_like` (check `docs/formatter/macros.md` for the exact roles and their meaning; follow its definitions) |
| an expression with no `;` | `object_like_expr` (object-like) or the function-like expression role |

Title like: `Register FOO as statement_terminator_like in lazyverilog.toml`.
Accepting it edits the `lazyverilog.toml` that governs the file (the project
root `ProjectRootResolver` finds; create `[format.macros]` or append to the
existing array, keeping the file's other content and comments). No toml for
the file ⇒ no action (never create a project by side effect).

Not offered when: the macro is already listed in any `[format.macros]` role;
the definition is not found; several definitions disagree (different roles);
the macro is whitespace-sensitive (multi-line define the formatter already
freezes) — say so in the code comment.

## Non-goals

- The formatter does not change. `lazyverilog-fmt` and CI give the same output
  with or without the index.
- No automatic registration; the user accepts each action.

## Constraints

CLAUDE.md: handlers use `config_for(uri)`; no AST walks or whole-project
merges on the request path (read the published index snapshot); hand-built
JSON through `json_quoted()`; Windows guards. Existing code-action plumbing in
`src/features/code_action.cpp`.

## Verification

Unit tests for the body → role mapping (each row, plus disagreeing
definitions, already-registered, no toml); an LSP-level test that the action
appears and its WorkspaceEdit produces the expected toml (both "new section"
and "append to array"); the repo's own `lazyverilog.toml` still has no
unknown keys; docs: a short section in `docs/formatter/macros.md`.
