# Name resolution

How find-references, rename, signature help and argument hints decide what a written name
means.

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
| uses | name, scope, what stands before it (an expression), its role (plain, the first name of a path `a.b`, named argument, port, parameter, end label), position |
| exprs | the types and receivers above as small shared trees: name, member, scoped, select, call, specialization, `this`, `super` |
| includes, imports | the scope each stands in |
| unexpanded | macros the file calls that its parse had no definition of |
| pasted | arguments a macro makes a part of another token (`` get_``A ``, `` 8'h``A ``), with the name that is made: no use of what they spell, unless there is one as well. Then the made name changes too (`Resolver::made()`): it is checked like the name itself, and the rename is refused unless every use and declaration of it is made by a call that changes; slang is patched to tell (`PreprocessorMetadata::pasted`, in `CMakeLists.txt`) |

A file's text stands in the scope around its `include`, which can be one that another
file opened: `class o;` in one header, `endclass` in the third. By which scope that is, the
order of the whole text decides (`Enclosing`), not what one file shows. Such a scope is
`ScopeKind::Elsewhere` in the graph of the file that goes on in it, with its name, and
`goes_on` says which file opened it. An `include` stands before all that it reads: a file that
ends a scope stands in it, and what follows the end is in a scope further out. `names::Project`
finds the scope in the opener's graph, by the name and the place, and `whole()` and `parts()`
treat the two as one. Where that graph is not there, or has two such scopes, a name looked up
through the scope is Unknown and the rename is refused.

What such a text means depends on what is around it. So a file that opens a scope for another
file or goes on in one, and each file that `include`s it, has a `Shard` for every text that reads
it (`Project::text()`: the file that nothing `include`s), as a header has one for every scope
that it is read in. `module tb;` in a header of many tests is a scope of each test. A lookup in
it, by a declaration, an `import`, an `extends` or a member, meets only what that test has: no
step filters anything. From outside, the scope is the one of any test, as with a module that is
declared twice. Its declarations in all of them are one name (`Resolver::twins()`): what two
tests both declare changes in both.

A text that reads the opener twice has each of its scopes twice, whatever the opener's graph
says, and which one another file goes on in is not known (`Project::one_reading()`).

When what opens the scope is in a branch of a conditional that ends before the scope does
(`Opened::in_branch`), another configuration has another head there: `class o extends a;` or
`class o extends b;` with one body. In the text behind it a name is known if that text declares
it, or if a package has it (`k::name`). What it could have from the head, or from further out, is
Unknown. So is which virtual method one that it declares overrides: a rename is refused if there
is another virtual method of the name.

The guard of a header is no such branch. A guard is the `` `ifndef `` that a file begins with, with
the `` `define `` of the same name behind it, and the `` `endif `` that the file ends with: all the
text of the file is in it, so every configuration reads that once. Two headers with one guard, the
first of them `include`d in a branch that is off, break this: the other configuration reads the
first and not the second. That is not looked for, and a rename of a name that only the first
one's head leads to does not see the text behind the second.

A buffer whose text the index has read is what the index says it is (`project_files()`), so an
answer is the same whether a file is open or not: by itself a text that ends a scope of
another file cannot be read. A rename waits until the index has read every buffer.

An unsaved edit of a header is read again by one closed file that `include`s it. The others keep
the graph of the saved text until the header is saved. Each graph has the scopes that a text
leaves open (`Graph::leaves`), and what it read of the files that it `include`s
(`Included::leaves`). If these are not all equal for a header, an edit has ended the scope that
such a file goes on in, or has opened another in it: which one goes on there is not known, in any
file that `include`s the header. An edit that leaves the same scopes open changes nothing here.
The same is so of a header that a macro of its includers makes end the scope in one and not in
another, whichever is read first.

Nothing in it depends on another file. `names::Project` puts an included file in
at each scope that `include`s it (a `Shard` for each), so a class file knows its
package, and two packages that include one file each have its class. A file also
says which projects have it by their filelists (`File::projects`, handed down from a
file to what it `include`s): of several files that
declare one unit, one of the same filelist comes first, then the nearest by path.
That is asked for each project the file is of; where the answers differ (a shared
header, and a package `p` in each project) the use is Unknown.

## The resolver (`src/name_resolver.hpp`)

`resolve(use)` follows the language's lookup rules over the graphs of the project
and gives one of:

- **Found**: the declaration.
- **Foreign**: certainly nothing the project declares (`q.size()` of a queue).
- **Unknown**, with the reason: a type that is not known here, or a name that has
  to be declared where nothing declares it. With declarations: it is one of
  these, or something the project does not declare.

A type the project does not declare (`Outside`) keeps what its `#(...)` gives it:
a member of `uvm_tlm_fifo #(item)` can be one of `item` (`Given`). A name before a
dot that nothing in sight declares is looked for upward, as the name of an
instance or a generate block anywhere. The branches of an `` `ifdef `` and of a
generate `if` are *twins*: what two of them declare by one name is one family.

`clash()` answers for a new name: whether a use of the target would mean
something else by it, or a use of it the target. A rename asks before it edits.

What shows one answer (`Analyzer::callees()`: signature help, argument hints) asks a
resolver made `For::Display`. A type parameter is then its default, where a rename has to
reach every type the project gives it; and a class that the text does not see is the one
that a single package has, for a file no package `include`s yet. Both resolvers read the
same graphs.

It has no notion of the name being searched for, so it cannot be tuned for one
request. References are the uses whose answer is in the target's *family*: the
declarations the language makes one name (a prototype and its body, an override
and what it overrides, a non-ANSI port and its declarations, a clocking signal and
the signal). A rename is refused when any use of that name is Unknown and could
be the target, and the message gives the reason. Which files count is decided
apart from the resolver (`ProjectFilter`): a file is of the project around it and
of each project whose filelist names it or what `include`s it.

A rename also asks about files the index does not hold (`Analyzer::left_behind()`). The
server lists them (`not_indexed_for_rename()`), and all of them are read, not parsed.
Parsed are those that write the name, call a macro that does, or call one that can make the
name: `names::made_of()` tries to put it together of the words in the parentheses of the
file's macro calls and those of the macros it calls, at any depth. When a use of the name
means nothing so far, in an indexed file or not, so are the files that can declare what
stands before it (`names::may_declare()`), and what those need in turn: `c.depth` in one
file, `class more_c extends cfg_c` in a second, which does not write `depth`. The resolver
then answers over the project with their graphs added. A use of the target it did not find
before, or one in doubt, refuses the rename, also in an indexed file whose type only such
a file declares. A file that nothing includes says nothing of where it goes, so uses in it
outside any module or package are asked about once more as if the scope that declares the
target `include`d it (`LeftOut::if_included()`): each such file by itself, and all of
them together, as one can need what another declares. Only what the file itself or what
`include`s it declares settles a use: the scope that takes the text comes before the top of
other files and before `import q::*`. That a class can inherit the name from a library's is
no answer either. What is renamed comes from the project without them: they only ever
refuse. A name that no other file can reach (`Project::reach()`) skips the reading.

A file the parser gave up on with its macros keeps the graph of its text alone and the
definitions it was tried with (`File::gave_up_with`): it stops a rename when those write
the name, or when its own text does and the resolver cannot say what that means.

## Macros

A macro has no graph and no scope: a name means one macro in all of the project. So its
places come from the text of each file (`names::each_macro()`), not from what the parse
saw, and are kept in its shard (`SyntaxIndex::macro_references`): also those in a branch that
is switched off, in a `` `define `` nothing uses, and of a macro that only another file
defines. Comments and strings do not count, nor does a `` `x `` whose `x` is a parameter
of the `` `define `` around it.

A name can be put together: `` `get_``k ``, `` `m `` of a parameter `m`, or the same behind
an `` `ifdef `` or `` `undef ``. It is kept as its
parts, with `*` for what only a use tells. A rename is refused at such a call when
`names::makes_macro()` can make the name with the words that calls are given; only then are
the files read (`Analyzer::made_call()`). It is refused as well when nothing in the project
defines the macro, when the configuration of a project that names it does, when a file
that is not indexed names it (`names::macro_written_on()`), and when the new name is a macro
already or a parameter where the macro is called (`Analyzer::macro_clash()`).

## Text the parse did not look at (`src/unread_names.hpp`)

A tree has no names for a branch an `` `ifdef `` switched off, or for the
arguments of a macro that is not defined. A shard lists the words of its file that
the graph has no place for (`SyntaxIndex::unlisted_names`), so a request knows
without reading it whether a file writes the name there. Only then is the file
parsed again, from its text rewritten line for line so that the parse reads more of
it (`names::readings()`): first every branch taken, with the macros expanded, which
tells what they do with an argument; then, for what is still unread, the calls as
calls of a system task.
The graphs of that go to the resolver as a second reading (`File::again`), and
what is still unread stays a reason to refuse.

A macro can write the name in its own text, and be called in such a branch, or have
its text there. A shard lists the words of its `` `define `` texts as well
(`SyntaxIndex::macro_words`). The macros that write the name, also by the macros they
call, are found from it (`NameWriters`), and each of their calls that no reading has
such a name of is unread like the name itself: `` `SETF(c) `` in a branch that is off,
or `` `V `` whose text writes the name in the other branch of its definition. Which
definition a file has is told by the file and what it `include`s in any branch, else by
the nearest. What stands before the name in that text counts: a bare `clk` is of the
module around the call, only `u.clk` can be of another, and a member of a struct needs the
dot. So does a default of a parameter, which only a call without that argument writes.

A `.*` uses a name without writing it. It is listed like a word (`names::kWildcard`), in
`unlisted_names` and in `macro_words`, and a rename has each one that nobody read, or that a
macro can write there, read again as if it were the name (`names::unread_uses()`): the resolver
then says whether it connects what is renamed. It counts only where the module of the
instance can have a port of the name (`with_port()`): a graph has the port, or the file has
the name, or a way to write it, where nobody read. The module's name is looked for in the
statement of the `.*`; a macro called there can write any. One that stays unread stops the rename of
any port, and of what is seen where it stands. The graph has a use without a module for the
`.*` of a pattern or a module's own port list: read, and of no name. Not looked for: the `.*`
of a file that no index holds and that does not write the name.

When a switched-off branch `include`s a file that has the name, or one that leads to such a
file, the file with that branch is read with it: only so is it known what the name means
there. The text is one, so the modules on both sides change together; where two modules
read it in the same way and only one is asked for, the rename stops. Which file an
`include` finds is `IncludeSearch`'s answer, and a place counts as read when the parser came
to it. The text with every branch taken can have two `include`s of a guarded file that no
configuration has both of, and the parser then skips the second. The graph of that reading has
an edge for it all the same (`names::KeptOut`), unless the `include` that did read the file,
itself or through another header, is in every configuration that comes to the second, or each
branch of a conditional with an `` `else `` has one (`names::Branches`). What stands in a package of the `include`d file means the
same wherever that is `include`d, so it asks for no such reading. A module or an interface
is nested in the one that has the `include` and sees the names there: only what it declares
itself is settled. A file that nobody
indexed and that has it is judged as the rest of those are, wherever it is. An `include` that the text of a macro has, or whose path is a macro, is not looked at.

A client can report no change of a closed file. So a rename first compares each with the
digest its shard was read from, or its time and size once that is done, and reads again
what differs (`Analyzer::read_again_what_changed()`).

Not looked for there: a name that such a macro puts together with ` `` `, the text of a
macro that only the configuration defines, a header named by a macro (`` `include `HDR ``).

A tool gives a file the macros of the files before it; the index parses each file
alone. A file that calls such a macro is parsed again with the project's definition
of it, the nearest by path, in front of its text (`Analyzer::expand_macros()`).
That is done at the first request and kept per file until its graph or those
definitions change: the first request after an edit of such a file costs one more
parse of it.

What is asked at every edit (`callees()`) does not wait for that (`Expand::Known`): it takes
the closed files as far as they have been read, and has the background loop read the rest,
which then has the hints asked for again. A definition may have changed since
(`Analyzer::macro_sources()`): what was read before is shown until the background has compared it,
and a rename or find-references compares it at once.

The project has one reading of a header. `callees()` shows nothing for a declaration in a header
that the open file `include`s and reads without that declaration (another `` `ifdef `` branch).

A file that is listed and `include`d has two shards when it does not read the same on its
own. Its graph is the one of the place that `include`s it.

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
