# LSP Features

Standard Language Server Protocol features. None of these need configuration except where noted.

| Feature | What it does |
|---------|--------------|
| Hover | Kind, type, and documentation of the symbol under the cursor |
| Go to definition | Jumps to the declaration. A class name two packages both declare goes to the one the file imports (an explicit `import p::name` before a wildcard), then the nearest by path; rename picks the same class. Works in the arguments of a macro, on the field names of `'{mode: 1}` and in a branch that an `` `ifdef `` switches off. On the name of an instance it goes to the module. A member of a `parameter type` object (`req_i.valid`) goes to the struct that an instance passes; when nothing tells the type, it has none |
| Find references | All uses of a symbol, including macros (`` `WIDTH `` at its `` `define `` or any use). A class method reports its whole override chain, the same set rename edits |
| Rename | Renames a symbol across all references. Keywords cannot be renamed. The new name has to be an identifier (`\a+b` too) that is not taken where the symbol is seen. Refused with a message when the server cannot find the symbol's declaration (for example a member inherited from a library class that is not in the filelist) or when a module declared more than once in an implicit project would be renamed. A class method renames its whole override chain: the base declaration, every override, `extern` and out-of-block bodies, `super.` calls and calls through any handle. The rename is refused, naming the declaration, when that chain reaches a file outside your project (a library such as uvm-core, another project, or a file in no project while yours has one). When a base class is not indexed at all, the rename is refused only if a `super.` call in the chain shows the method overrides something there; an override that never calls `super.` is renamed without the base. Every way to write a use counts: `C::m`, `C#(4)::m`, `pkg::C::m`, a typedef of the class, `a.b.m`, an inherited method written bare. An argument of an `extern` method is renamed in the class and at the body, with the calls that name it (`.a(1)`). What cannot be renamed completely is refused with the place that stops it, and `prepareRename` gives the same answer (while the project is still being read it answers at once, and the rename itself waits): a use whose owner cannot be told (a receiver the project does not declare, or one of a type parameter that is given both the class and an unrelated one), a name that a macro's own text writes, and a name that a file of another project uses too. A file that several filelists name is of all those projects, and is renamed in all of them that are loaded; a project none of whose files was opened is not known to the server. A method of an interface class and the classes that `implements` it rename together. A use in a branch that an `` `ifdef `` switches off, or in the arguments of a macro that is not defined in the project, is renamed as well, and so is a declaration that both branches write. A port, parameter or package member of a unit that one project declares twice is renamed in both. A macro is renamed in every file that names it, also in an `` `ifdef `` or a branch that is switched off, and refused where another macro puts its name together (`` `get_``k ``) or nothing in the project defines it. Between two methods of one name where neither is virtual there is no chain: they rename separately |
| Document highlight | Marks every occurrence of the symbol under the cursor in the current file; for a virtual class method, every occurrence of its override chain |
| Selection range | Expands the selection step by step to each enclosing piece of syntax (smart selection) |
| Completion | Context-aware suggestions; see [Completion](completion.md) |
| Signature help | Parameters while typing a call or a `#(...)` list; triggers on `(` and `,`. `handle.method(`, `target = new(` and `super.new(` follow the declared type through typedefs, packages, type parameters and inheritance; when the type is not known, or its class declares no constructor, nothing is shown |
| Document symbols | Outline of the current file; see below |
| Workspace symbols | Search across the project; see below |
| Inlay hints | See below |
| Folding ranges | See [Folding](../folding/index.md) |

Cross-file features need the project indexed through a filelist. See
[Design & filelist](../design/index.md).

## Limits of rename

The server reads each file in one configuration: the defines and `include`s of your project. Look
over the result of a rename when the name is used in code like this:

- a `.*` connection, or an `include` by way of a macro, in an `` `ifdef `` branch that is off
- code after an `` `ifdef `` that picks another `import`, base class or type:

```systemverilog
`ifdef A
import a::*;
`else
import b::*;
`endif
initial val = 1;      // only the val of the branch that is on is known
```

- a header that several files `include` with different values of a macro it uses
- a class or module that starts in one `include`d file and ends in another

## Document symbols

The outline of the current file: modules, interfaces and packages with their ports, parameters,
signals, functions, tasks, instances, modports and generate blocks; classes with their properties and
methods; typedefs with their enum members and struct fields.

## Workspace symbols

A case-insensitive substring search over the open files and the indexed project files (the filelist,
or the [implicit project](../configuration.md#without-a-lazyverilog-toml)):

- modules, interfaces, packages and classes, and each class's methods, always;
- functions and tasks of packages and modules, and typedefs (struct, enum, other), once the query is
  not empty.

`scope::name` matches `name` inside a package, class or module whose name contains `scope`, and
`::scope::name` needs the scope to match exactly. An exact name ranks first, then a prefix, then a
match at the start of a `_`-separated word, then anything else; at equal rank, modules, interfaces and
packages come before classes, and classes before their members. At most 100 results are returned.

## Inlay hints

Inside each module instantiation, LazyVerilog shows the direction and type of every connected port,
and an `N/M` count of connected ports at the opening parenthesis. Instances of modules from the
filelist show hints once the background index is ready, so a file opened at startup may briefly show
none.

Inside classes, a positional argument of a call shows the name of the formal it is for:

```systemverilog
en.configure(this, size: 1, lsb_pos: 0, access: "RW", volatile: 0, reset: 1'h0, has_reset: 1, ...);
uvm_config_db#(virtual bus_if)::set(null, "uvm_test_top.*", "vif", bus);  // nothing: known by heart
super.new(name, parent);                          // nothing: the arguments say it
drv = my_driver::type_id::create("drv", this);    // nothing
phase.raise_objection(this);                      // nothing: one argument
```

The call is resolved through the declared type of the handle, typedefs, packages, type parameters and
inheritance, for hints and signature help the same way as for find-references and rename. Where those
have to be sure, hints may use the likely answer (see the limits below). These show nothing:

- a call that cannot be resolved, for example on a handle whose class is not indexed;
- the calls every UVM user knows by heart: `uvm_config_db` and `uvm_resource_db` (also as
  `uvm_config_int`, `uvm_config_string`, `uvm_config_object` and `uvm_config_wrapper`), and
  `uvm_report_info` and the other report calls;
- a call that does not fit the declaration: too many arguments, or one missing that has no default.
  A call you are typing gets its hints once it is complete;
- a call with one argument, a named argument (`.size(8)`), and a call written inside a macro's body;
- an argument that contains the formal's name (`m_cfg.addr` for `addr`), `this`, a text for `name`,
  `null` for `parent` or `cntxt`, and a `UVM_...` constant;
- a call inside `obj.randomize() with { ... }`, whose names are those of `obj` first; `local::f(...)`
  there is a call of your own class and gets its hints;
- a formal called `a` or `x1`, whose name would not help.

A name longer than 24 characters is cut with `…`. Calls outside classes show nothing.

Known limits:

- **Type parameters.** Inside a generic class, a handle of type `T` is read as the default of `T`,
  because the class is written once for every use. If a user of the class passes an unrelated type,
  its methods may name their arguments differently. Outside the class, and in a class that extends
  it, the type given in `#(...)` counts.
- **A class the file does not see**, because no other file includes the file yet or something it
  imports is not indexed, is taken from the package that has it, when only one package has a class of
  that name.
- **A base class that is not indexed** may have a method that hides one of the package: a call without
  a handle shows the names of the package's.
- **A header read differently** by the open file and by the first file that includes it (`` `ifdef ``)
  has no names for what the open file does not read there.
- **No names** for a call whose meaning differs between the places that `include` its file.

Inlay hints are on by default:

```toml
[inlay_hint]
enable = true           # false: no hints at all
argument_names = true   # false: only the hints of module instances
```

## Folding ranges

They are on by default:

```toml
[folding]
enable = true
```

Neovim asks for folds and inlay hints on every edit. With `enable = false` the server answers with
nothing. To stop the requests altogether, also set `folding = false` or `inlay_hints = false` in the
Neovim [`setup()`](../installation/neovim.md).
