# Name resolution

How find-references and rename decide what a written name means.

## Why

A shard used to store, for each identifier, a guess of its owner as a string
(`class_member::C::m`, `name:m`). The guess was made with one file in view, so
`a.b.m()` or `C::m` of another file had no owner, and a request filled the gap
with rules over the file's text. Each new way to write a use needed another
rule, and a missing rule was a silent partial rename.

A shard now stores what was **written**, not what it means. One resolver answers
what it means, with the whole project in view.

## The name graph (`src/name_graph.hpp`)

Built from the syntax tree in one walk, for a closed file's shard and for an open
buffer alike, and stored in the shard:

| Table | Holds |
|---|---|
| scopes | unit, package, module, class, subroutine, block, generate block, struct, covergroup, clocking block, `with` clause; each with its parent and, for a class, what it extends |
| decls | name, kind, scope, type, number of dimensions, position |
| uses | name, scope, what stands before it (an expression), its role (plain, named argument, port, parameter, end label), position |
| exprs | the types and receivers above as small shared trees: name, member, scoped, select, call, specialization, `this`, `super` |

Nothing in it depends on another file. An included file's own shard keeps the
scopes around its `include`, by name, so a class file knows its package.

## The resolver (`src/name_resolver.hpp`)

`resolve(use)` follows the language's lookup rules over the graphs of the project
and gives one of:

- **Found**: the declaration.
- **Foreign**: certainly nothing the project declares (`q.size()` of a queue).
- **Unknown**, with the reason: a type that is not known here.

It has no notion of the name being searched for, so it cannot be tuned for one
request. References are the uses whose answer is in the target's *family*: the
declarations the language makes one name (a prototype and its body, an override
and what it overrides, a non-ANSI port and its declarations, a clocking signal and
the signal). A rename is refused when any use of that name is Unknown and could
be the target.

## Rules

- A new way to write a use is a new expression or role in the graph builder,
  never a check in a feature.
- The resolver reads graphs only: no source text, no syntax tree, no request-time
  parse of a file the project lists. Text the preprocessor skipped is the one
  exception: it is in no tree, so its file is read with the branches switched.
- When the answer is not certain it is Unknown with a reason, never a guess.
