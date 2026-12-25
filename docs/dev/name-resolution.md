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

| includes, imports | the scope each stands in |
| unexpanded | macros the file calls that its parse had no definition of |

Nothing in it depends on another file. `names::Project` puts an included file in
at each scope that `include`s it (a `Shard` for each), so a class file knows its
package, and two packages that include one file each have its class.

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

## Text the parse did not look at (`src/unread_names.hpp`)

A tree has no names for a branch an `` `ifdef `` switched off, or for the
arguments of a macro that is not defined. A shard lists the words of its file that
the graph has no place for (`SyntaxIndex::unlisted_names`), so a request knows
without reading it whether a file writes the name there. Only then is the file
parsed again, from its text rewritten line for line so that the parse reads more of
it (`names::readings()`): the calls as calls of a system task, every branch taken.
The graphs of that go to the resolver as a second reading (`File::again`), and
what is still unread stays a reason to refuse.

A tool gives a file the macros of the files before it; the index parses each file
alone. A file that calls such a macro is parsed again with the project's definition
of it, the nearest by path, in front of its text (`Analyzer::expand_macros()`).
That is done at the first request and kept per file until its graph or those
definitions change: the first request after an edit of such a file costs one more
parse of it.

## Cost

`names::build()` is a second walk of the tree at index time, in place of the one that
listed occurrences. `LAZYVERILOG_TRACE_PERF=1` reports it as `names`
([startup-perf.md](startup-perf.md)). The answers of a request are remembered with the
project's graphs, which are replaced when a buffer or the index changes.

## Rules

- A new way to write a use is a new expression or role in the graph builder,
  never a check in a feature.
- The resolver reads graphs only: no source text and no syntax tree.
- When the answer is not certain it is Unknown with a reason, never a guess.
