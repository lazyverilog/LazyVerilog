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
that a single package has, for a file no package `include`s yet. Where a name leads
(go-to-definition, hover) asks one made `For::Definition`, and what can be written one made
`For::Completion`. All four read the same graphs.

What the parse did not read (a branch that is off, the text of a `` `define ``, an argument
that a macro drops, as an assertion macro does outside of simulation) has no names in the
graph. Hover and definition read such a place again (`names::read_unread()`), and completion
answers from a parse that has the branch on, the text of the macro, or the default of a
parameter, as code (without what only a `` `define `` has: `` `` ``, `` `" `` and the `\` at
the end of a line), or the call as one of a system task (`Analyzer::read_at()`).

An edit that declares a signal asks `OwnNames` whether the name is declared where it is used.
It is this resolver over the text that is edited and what that `include`s.

An end label (`endfunction : name`) has one right answer, the name of the scope that ends
there, and completion offers that alone (`Analyzer::closed_at()`): the name of a body outside
of its class is not declared around it.

Completion lists what is in scope (`Resolver::visible()`): the walk of `lookup()`, from the
scope around the cursor (`Scope::begin`, `end`) outwards. It then asks which of the names it
offers have the type an assignment needs (`Resolver::fitting()`): each is looked up where the value is typed, so an import, a class
that is inherited from or a nearer declaration counts as it does in the code. An enum is
an expression of its own (`ExprKind::Enum`), the type of its variables and its members
alike, so it needs no name to be told from another.

It has no notion of the name being searched for, so it cannot be tuned for one
request. References are the uses whose answer is in the target's *family*: the
declarations the language makes one name (a prototype and its body, an override
and what it overrides, a non-ANSI port and its declarations, a clocking signal and
the signal). A use in a file that several modules `include` is one text that means
another declaration in each: a reference of every one of them, and no rename of one can
change it. A rename is refused when any use of that name is Unknown and could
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

## Go to definition and hover (`src/definition.cpp`)

Both ask the resolver, through `Analyzer::declaration_of()`; there is no second set of
rules. So each place that references list leads to the declaration, which the nightly
`[invariants]` run checks on cva6 and ibex. They want the likeliest place rather than
certainty, which is what `For::Definition` is:

- of several answers, and of one in doubt, the first is taken;
- a type parameter is what the project gives it, else its default: `req_i.valid` of a
  `parameter type req_t = logic` is `valid` of the struct that an instance passes. When
  nothing says what the type is, the member has no definition: `req` of `bus_o.req` is
  never the module's own signal `req`. Completion, which only suggests, then takes the
  nearest type with the parameter's name for it (`Resolver::namesake()`), at each dot of
  `mst_resp_i.b.id`;
- `lanes.count` is taken for `lanes[0].count`.

What the cursor is on decides the rest: of `.clk,` it is the port of the instance, on the
name that declares an instance it is the module, and a name in the text of a `` `define ``
means what it does where a call writes it. A name in text the parse did not look at is read
again as for references (`Analyzer::read_unread()`). A macro's name is looked up apart, see
below.

How the declaration is written is said in one place for every kind of it, open or closed:
`names::Decl` has where the text of its type, its dimensions and its default is
(`names::Text`, a distance from the name), and `DeclarationTexts`
(`src/declaration_text.hpp`) reads it out of the file. Hover, signature help and the
completion of members show that. What a macro makes is not in the file, so there the graph
has the text itself. A new thing to show about a declaration is a new part of `Decl`, never
a second reading of the source.

Of same-named modules, a file that a filelist names comes before a buffer that is only open
(`File::unlisted`), for every feature. A feature that needs what the module declares, such as
the ports for AutoInst, asks `DesignUnits::find()`. It takes the declarations from what is
published and open, and `names::nearest_units()` chooses, which is also how this resolver
does: one rule, without the names of the whole project being read again at every edit.

## Macros

A macro has no graph and no scope: a name means one macro in all of the project. Which
files those are is `Analyzer::MacroScope`'s answer, by the rule names have
(`ProjectFilter`): the projects of the file that asks, and those that share a file that
defines the macro with them; of a project without a definition, those of the one that
go-to-definition finds. Another project with a definition of its own, in its files or its
configuration, is left alone; one that uses the name without any makes a rename refuse. Its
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

When a switched-off branch `include`s a file that has the name, or one that leads to such a
file, the file with that branch is read with it: only so is it known what the name means
there. The text is one, so the modules on both sides change together; where two modules
read it in the same way and only one is asked for, the rename stops. Which file an
`include` finds is `IncludeSearch`'s answer, and a place counts as read when the parser came
to it. What stands in a design unit of the `include`d file means the
same wherever that is `include`d, so it asks for no such reading. A file that nobody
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

## Known limits

The index reads a file in one configuration and keeps one meaning of each name. What another
configuration, or another place that `include`s the file, would make of it is not worked out.
These are accepted limits, not open bugs. In them a rename can change a part of the places, or
one too many, without a message:

- **A `.*` in a branch that is off.** It writes no name, so nothing says that it connects the
  port or signal that is renamed.
- **An `include` in a branch that is off** is followed when its path is written out, but not in
  each case:
    - an include guard can keep the header out when the branches are read together,
    - the path can be a macro, or the `include` be in the text of one,
    - a module or interface nested in the header is taken to mean the same everywhere.
- **A conditional that decides what a name outside of it means:** another `import`, base class,
  type or instance in each branch, or a nearer declaration in one of them.
- **A header that uses a macro each includer defines differently,** such as
  `` class o extends `BASE; ``. The index has the header as one of them reads it.
- **A class, function or module that one file opens and another ends.** What a file between them
  writes is taken to be in the scope around it.
- **An unread name in a part of a library** that no index holds and an open file `include`s.

The other way round, a rename that could be done is refused when many guarded `include`s of one
file each stand in a branch of their own, or when a file of a library that no index holds has the
name and only another such file says where it goes. The latter is slow as well: each of those
files is parsed at every request.

**Do not patch these one by one.** Each case that is closed has another behind it, because the
cause is the one configuration. Closing them needs declarations, imports and scopes that carry
the condition they exist under, and a lookup that answers for each. To refuse whenever a
conditional could matter is no way out: that stops renames in much of ordinary code.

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
