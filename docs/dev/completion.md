# Completion

`textDocument/completion`, answered by `complete()` in `src/features/completion.cpp`.
Trigger characters: `.`, `:` and `` ` ``. `completionItem/resolve` is not advertised.

Completion decides *where* the cursor is and *how* the list is ordered. What a name
means, and so which names there are, is the name resolver's answer
([name resolution](name-resolution.md)), the same as for go-to-definition, references and
rename. Do not collect names from the syntax tree or the index here.

## Steps

```
complete()
  members_before()   behind a `.` or `::`?  Analyzer::members_after()
  detect_context()   where else is the cursor
  the items          of that context, see below
  keep_best()        order, drop what does not match, cut at the limit
  details            types, only of the items that are sent
```

## Contexts

| Written | Context | What is offered | From |
|---|---|---|---|
| a name | `Identifier` | what is in scope, this file's macros, keywords, snippets, system names | `Analyzer::visible_at()` |
| `@(posedge ` | `EventControl` | the values in scope | `Analyzer::visible_at()` |
| `foo.` | `MemberAccess` | members of the type; the methods of an array, a string, an enum | `Analyzer::members_after()` |
| `pkg::`, `cls::` | `PackageScope` | what the package or the class has | `Analyzer::members_after()` |
| `u_x (.` | `NamedPort` | ports that are not connected yet | `DesignUnits::find()` |
| `sub #(.` | `Parameter` | parameters that are not given yet | `DesignUnits::find()` |
| `f(.`, `cls #(.` | `Argument` | arguments or parameters that are not given yet | `Analyzer::members_after()` |
| `` ` `` | `Macro` | macros of the file and of its project | the syntax tree, the published snapshot |
| `new ` | `NewExpression` | classes | the indexes |
| `extends `, `implements ` | `BaseClass` | classes | the indexes |
| `` `include " `` | `IncludeFile` | files and folders | the directories |

The context is read from the text in front of the cursor and, for a named connection and
for the keywords, from the syntax tree. Places in the tree are places in the edited
document only through `DocumentPlaces`: an offset of a token that an `` `include `` or a
macro brought is an offset in another buffer.

### What is in scope

`Resolver::visible()` walks the way `lookup()` does, from the scope around the cursor
(`Graph::scope_at()`) outwards, and lists instead of looking for one name:

- a block, a function or task, a class with what it extends, a generate block, a module or
  package, the file, each with what it imports;
- a local variable only behind its declaration, an import only behind the `import`;
- last, what the other open buffers declare outside of any design unit, when they are of a
  project of this file (`ProjectFilter`).

Two things mean something when written but are not listed: design units of closed files, and
what another file imports outside of a design unit. They would bury the rest.

A name found twice is offered once, as the nearest declaration.

### After `.` and `::`

The name graph marks a `.` or `::` with nothing written behind it yet
(`Role::Unwritten`), so the text before it is resolved like that of any other use. The
nearest class comes first, then what it extends; of an array or a queue only its methods are
offered. Nothing is offered when the type is not known. A name that stands apart from the
dot, on the next line or past a directive, counts as not written behind it: the parser reads
on, but it is the next statement.

The dot of `f(.a(1))` and of `cls #(.T(int))` is answered in the same way: `Graph::behind()`
says what a name stands behind and how (`names::By`). Which arguments are given already is
the syntax tree's to say, of the innermost list around the dot.

### Keywords and snippets

Which ones depends on the smallest syntax node around the cursor: a module, a statement, a
class or a covergroup (`infer_keyword_context()`). System tasks and functions are in none of those lists: a value
stands in all of them, so `append_system_names()` is asked in each.

## `include files

`IncludeFile` is answered by `include_file_items()`; it
reads no index, AST or snapshot.  Candidates, first source wins for an equal
inserted path: the including file's directory, the `+incdir+` directories of its
project (`ProjectParseInputs::for_path()`), then filelist headers whose
`project_root_for()` is the file's own root or none (asked once per header
directory, never by path prefix, so a nested project's headers stay out).  Headers sort before subdirectories,
subdirectories before sources.  A subdirectory item carries
`editor.action.triggerSuggest`; `/` is not a trigger character because it also
starts every comment.  A file item's edit also replaces what follows the cursor
up to and including the closing `"` on the line (an auto-closed quote, the rest
of a path being changed); a folder item stops before that quote.  On Windows a
typed `\` separates directories too.

The context is found by scanning at most 512 bytes either side of the cursor,
and `completion_document_state()` does not wait for a parse after a `.` inside
an include path.

Listings are cached per directory (one `directory_iterator` pass, 2500 entries
at most, a larger directory skipped whole; at most 16384 directories, then the
cache is dropped) and dropped by a watcher create/delete in that directory, a
config reload, or a `didOpen`/`didSave` of a file its parent's cached listing
lacks (one hash lookup, for clients that send no watcher events; `didSave` is
advertised for this alone).  Keys are the spelling: a `./` or `../` segment is
folded lexically, but on Windows a typed `Sub/` for `sub` keys apart from the
watcher's path.  New subdirectories are not reported by the extension-based
watcher globs.  `tools/include_completion_smoke.py` (ctest
`include-completion-smoke`) drives this through the server.

## Order

`score_of()` gives each item one number; each line weighs more than all below it:

1. a literal of the enum that is assigned to (`state = `),
2. a value that has the type of what is assigned to (`Resolver::fitting()`),
3. a name that starts with what is typed,
4. how near it is declared,
5. how closely it matches.

What does not match at all is dropped. At most `kMaxCompletionItems` are sent for a name or a
macro, with `isIncomplete`, and the client asks again as more is typed. `sortText` is the
position in the list.

## While typing

The request comes right behind the edit that typed the character, before that text is
parsed. Behind a `.`, `::` or `` ` `` the request waits for the parse for a while; for a name
it takes the declarations of the parse before, never the context. See
[edit-perf.md](edit-perf.md), "completion right behind the keystroke".
