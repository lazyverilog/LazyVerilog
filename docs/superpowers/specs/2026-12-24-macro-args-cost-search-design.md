# Macro arguments in the cost search — design (short)

Owner-approved 2026-12-24, option (가).

## Intent

PR #295 made one clang-format-style cost search break every long line, except
inside a macro's arguments: `brackets_allow_break()` refuses any break whose
enclosing bracket is a `TokenRole::MacroArguments` `(`. So at `column_limit = 60`
`` `uvm_component_utils(my_agent#(CFG_T, DRIVER_T, ...)) `` stays one 75-column
line, where main before #295 broke the `#(` list. PR #295 names this as a known
limit. This PR removes it.

## Goal

A macro call's arguments break exactly like a function call's arguments, as
clang-format does (it reads an unknown macro call as a function call):

```
  UVM_COMPONENT_UTILS(
      my_agent<CFG_T, DRIVER_T, HOST_DRIVER_T, SEQUENCER_T,
               MONITOR_T>,
      aaaa)
  x = FOO(aaaaaaaaaa, bbbbbbbbbbbb, cccccccccccc,
          dddddddddd, eeeeeeeee);
```
(clang-format 23.1.6, LLVM, ColumnLimit 60.)

- With a limit: the search may break after the macro's `(`, after its `,`, and
  inside nested brackets in its arguments, with the same penalties and columns
  as a call's argument list.
- With no limit: a user break inside macro arguments is kept the way it is kept
  inside a call's arguments (Task 5/6 rules).
- `break_policy` / `arg_count` / `layout` treat a macro's argument list as a call's.

## Non-goals / anti-goals

- Whitespace-sensitive macros (multi-line `` `define `` bodies, configured
  `whitespace_sensitive`) stay frozen: `suppress_wrapping` tokens never break,
  and their spelling never changes.
- No per-macro special cases; no name compares. Facts come from the parser
  (items of a macro argument list), read in the line breaker.
- `` `define `` bodies are not touched.
- Removing `arg_count` / `break_policy = "always"` is the next PR, not this one.

## Approaches

- (가) chosen: macro arguments are a call's argument list everywhere.
- (나) rejected: break only inside nested brackets in macro arguments — keeps a
  macro-only exception and differs from clang.

## Left to the builder

- Where the parser records the items of a macro argument list (SyntaxPass, as for
  a call), and removing the MacroArguments refusals at formatter_line_breaker.hpp
  (~422, ~1154, ~1194, ~1658) in favour of the call path.
- The `macro_row` fixture comment says the parser does not split macro arguments;
  update it with the new layout from clang.
- Drift vs main (default, all_align 100, tight 60), 0 refused, 0 non-idempotent.
