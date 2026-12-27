# Configuration

Everything is set in `lazyverilog.toml`. The server uses the nearest one above each file you open, so
two projects open side by side each use their own.

## Without a lazyverilog.toml

A file with no `lazyverilog.toml` above it still gets cross-file features. The server indexes the
folder the file belongs to as an *implicit project*:

- your editor's workspace folders, when it sends them: the folder VS Code opened, or the git
  checkout of each file the Neovim plugin opens (never the directory nvim was started in), or
- the nearest version-control checkout above the file (a `.git`, `.hg` or `.svn` directory).

Every `.sv` and `.v` file under that folder is indexed, and every directory that holds a `.svh`,
`.vh` or `.svi` header is an include directory. Directories that hold tool output are skipped:
dot-directories, names starting with `build`, `out`, `work`, `sim_build`, `obj_dir`, `xcelium.d`,
`INCA_libs`, `csrc`, `node_modules`, and names ending in `.runs`, `.cache`, `.sim` or `.gen`.
Directory names and `*.ext` patterns in `.gitignore` are skipped too. A subtree with its own
`lazyverilog.toml` belongs to that project instead.

An implicit project is a guess, so it does less than a filelist:

- No defines. `` `ifdef `` blocks that need one stay inactive.
- No whole-design compilation, so no elaboration diagnostics.
- Two modules with the same name are both indexed. Go to definition ranks the nearer one first.
  Rename refuses the name until a `lazyverilog.toml` says which files belong together.
- Nothing is written into your tree. Index shards go to the user cache:
  `%LOCALAPPDATA%\lazyverilog\i` on Windows, `~/Library/Caches/lazyverilog/i` on macOS, and
  `$XDG_CACHE_HOME/lazyverilog/i` (default `~/.cache/lazyverilog/i`) elsewhere.

The home directory, the folders above it, and a drive or filesystem root are never indexed this way.
A folder that holds more than 5000 source files or 300000 entries, or takes longer than 5 seconds to
list, is not indexed until you say so. The server asks once, with **Index anyway** and **Skip**:

- **Index anyway** lists the whole folder with no limit and indexes it. A large tree can take a while
  and use a lot of memory (opentitan's 4000 sources peak at about 1 GB while they index).
- **Skip**, or closing the question, leaves the folder unindexed. The server works on open files only,
  and refuses to rename what another file could use.

The answer holds until the editor restarts; `lazyverilog.rescan` does not ask again. An editor that
cannot ask shows a message instead, and the folder is skipped. To avoid the question, add a
`lazyverilog.toml`, or exclude directories (below).

When you save a new `lazyverilog.toml` in the folder, the folder becomes an ordinary project. The
server drops the implicit project and its cache.

### Turning it off or narrowing it

The client sends these in `initializationOptions`:

```json
{ "lazyverilog": { "implicitProject": "auto", "implicitProjectExclude": ["vendor/**", "sim"] } }
```

| Key | Value | Effect |
|-----|-------|--------|
| `implicitProject` | `"auto"` (default) | Workspace folders, else the version-control checkout |
| | `"workspace"` | Workspace folders only |
| | `"off"` | No implicit projects: a file with no `lazyverilog.toml` is handled on its own |
| `implicitProjectExclude` | string[] | Globs relative to the folder. A matching directory or file is skipped |

The server also takes `--implicit-project=off|workspace|auto` on its command line, for a site-wide
wrapper. `initializationOptions` override the flag. In Neovim, pass the flag with
`cmd_args = { "--implicit-project=off" }` in `setup()`.

### New and deleted files

The server lists the folder again when the editor reports that a `.sv`, `.v` or header file came or
went, when you save a file it does not know yet, and before every rename. So a rename also changes a
file that was created a moment ago in a terminal. The limits above are not applied again to a folder
that is indexed, except by `lazyverilog.rescan`. While the server still waits for your answer to
**Index anyway**, a rename of a file that only that folder can index is refused.

VS Code reports new files, and so does Neovim on macOS and Windows. Neovim on Linux reports none: there,
go to definition and references do not see a file made outside the editor until a rename, or the
`lazyverilog.rescan` command, which also reads every file of the folder again.

### Files a rename cannot change

A rename changes only files that are indexed: the `.sv` and `.v` files of an implicit project or of
your filelist, and what they `` `include ``. Before it edits anything, it also looks for the name in
the files under the project folder that are **not** indexed:

- a header that no indexed file includes,
- a `.svi`, `.vp`, `.svp` or `.inc` file that no indexed file includes,
- with a `lazyverilog.toml`, a source file that the filelist leaves out. For a file the filelist names
  outside the project folder, or a `+incdir+` folder there, the other files in the same folder count too,
  not those in its subfolders.

When one of them uses the same thing, or the server cannot tell, the rename is refused and the message
names the file:

```systemverilog
// rtl/pkg.sv
package p;
  class cfg_c;
    int depth;           // rename this
  endclass
endpackage

// tb/debug_utils.svh: nothing includes it
function void show(p::cfg_c c);
  $display("%0d", c.depth);
endfunction
```

```text
`depth` is also used at tb/debug_utils.svh:3, which is not indexed; not renaming it. ...
```

Nothing says where a header belongs that no file includes. When it uses the name without saying whose it
is, as a list of assertions does with the signals of a module, the rename is refused if the file could
belong where the name is declared:

```systemverilog
// rtl/top.sv
module top(input logic clk, input logic req_i);   // rename req_i
`ifdef FORMAL
  `include "top_sva.svh"                           // not read: FORMAL is not defined
`endif
endmodule

// rtl/top_sva.svh
a1: assert property (@(posedge clk) req_i |-> ##1 !req_i);
```

Add the file to the filelist, or `` `include `` it, and rename again. A file that uses the same word for
something else does not stop the rename, and neither does a name that only its own block can use.

The folders an implicit project skips (`build`, `out`, dot-directories, those in `.gitignore`, and the
ones you exclude) are not looked at, in a project with a `lazyverilog.toml` either. A source you keep
there is left as it is, without a message, unless the filelist names it.

There is also no message when the server knows no project folder at all: `implicitProject` is `"off"`, or
the file was opened outside a workspace and a git repository, and there is no `lazyverilog.toml`. Only
the open files and what they include are renamed then.

In a project with thousands of files that are not indexed, a name that many of them use takes a few
seconds.

## Minimal example

```toml
[design]
vcode = "demo/vcode.f"
define = ["RTL_SIM"]

[format]
enable_format_on_save = true
indent_size = 4

[lint.statement]
enable = true
case_missing_default = true
```

Lint rules are all off until you turn them on: `[lint].enable` defaults to `true` and only switches
everything off, while each category (`[lint.statement]`, `[lint.naming]`, ...) needs its own
`enable = true` plus the rules you want. See [Linter options](linter/options.md).

## Complete example

The `lazyverilog.toml` from the repository root, imported here so it cannot drift from the file the
project tests against.

<<< ../lazyverilog.toml

## Index cache

The index of each project file is cached on disk, so a restart does not parse the project again:

- In a project with a `lazyverilog.toml`: `.cache/lazyverilog/index` next to that file. Add `.cache/`
  to your `.gitignore`.
- Files under no project: `lazyverilog/index` in the user cache directory (listed above).
- Implicit projects: `lazyverilog/i` in the user cache directory.

An entry is reused only when the file, its includes, its defines and include directories are
unchanged, compared by content, not by timestamp. You can delete the directory at any time; the next
start indexes the files again.

## CPU use

Indexing uses up to 8 worker threads, never more than the CPUs this process may use: its CPU affinity,
a container CPU quota (cgroup), and the batch scheduler's allocation. The scheduler variables read are
`SLURM_CPUS_PER_TASK` (Slurm), `LSB_DJOB_NUMPROC` (LSF), `NCPUS` (PBS Pro) and `PBS_NUM_PPN`
(Torque); the smallest one set wins. `OMP_NUM_THREADS` is not read.

## Option reference

| Topic | Page |
|-------|------|
| Filelist and defines | [Design & filelist](design/index.md) |
| Formatter | [Options](formatter/options.md), [macro policy](formatter/macros.md) |
| Linter | [Linter options](linter/options.md) |
| Semantic diagnostics | [Background compilation](diagnostics/background-compilation.md) |
| Folding and inlay hints | [LSP features](lsp/index.md) |
| RTL tree | [RTL tree](rtl-tree/index.md) |
| Code generation | [AutoInst](autoinst/index.md), [AutoWire](autowire/index.md), [AutoArg](autoarg/index.md), [AutoFunc](autofunc/index.md), [AutoFF](autoff/index.md) |

## Mistakes in the file

A value of the wrong type or out of range, an unknown key, and an unknown section such as a misspelled
`[fromat]` are reported, all in one message. The server shows it as a warning
(`window/showMessage`) and as a diagnostic on `lazyverilog.toml`, and the command-line tools print it
to stderr. The rest of the file still applies: a bad value keeps its default, and an unknown key or
section is ignored. A string option set to something other than its listed values is reported too, but
it may not act like the default (`binary_operator_spacing = "Both"` puts no space around `+`, where the
default `"both"` puts one on each side), so fix it. A TOML syntax error is different: then the whole file is ignored and every option keeps its default.
