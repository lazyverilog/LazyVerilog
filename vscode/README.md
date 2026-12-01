# LazyVerilog for VS Code

**A fast, practical SystemVerilog language server for RTL coding.**

LazyVerilog brings formatting, linting, navigation, hover, completion, inlay hints and RTL code
generation to Verilog and SystemVerilog files. The server is written in C++ on top of the
[slang](https://github.com/MikePopoloski/slang) parser, so it handles real projects, UVM, classes
and packages included.

![Auto-instantiation: generate a module instance with its ports connected](https://raw.githubusercontent.com/lazyverilog/LazyVerilog/main/assets/videos/AutoInst.gif)

## Getting started

1. Install this extension.
2. Open a `.sv`, `.svh`, `.v` or `.vh` file.

The extension downloads the matching `lazyverilog-lsp` server on first use; nothing else is needed.
Without a `lazyverilog.toml`, the server indexes the workspace folder. Put a `lazyverilog.toml` at
the project root to set the file list, defines, include directories, formatter and lint options; see
[Configuration](https://lazyverilog.github.io/configuration).

## Features

| Feature | Notes |
|---------|-------|
| Formatting | Token-based and configurable via `lazyverilog.toml` |
| Lint diagnostics | Parse, semantic and configurable lint/style rules |
| Lint quick fixes | Add a missing `default`, add an `automatic` lifetime |
| Go to definition | Modules, instances, ports, named arguments, symbols and macros |
| Find references / Rename | Across open files and configured project files |
| Hover, completion, signature help | Context-aware, for modules, ports, signals, parameters, typedefs, subroutines and macros |
| Inlay hints | Port directions on instantiations |
| Document / workspace symbols | Modules, interfaces, packages, classes, functions, tasks, typedefs; `pkg::name` queries |
| RTL hierarchy | Module instantiation tree in the activity bar, forward and reverse |
| RTL code actions | AutoInst, AutoWire, AutoArg, AutoFunc, AutoFF (`Ctrl+.`) |
| Interface / Connect | Inspect and edit instance connections; connect two modules through the hierarchy |

### Formatting

![Formatting](https://raw.githubusercontent.com/lazyverilog/LazyVerilog/main/assets/videos/Format.gif)

### RTL hierarchy

![RTL tree](https://raw.githubusercontent.com/lazyverilog/LazyVerilog/main/assets/videos/RtlTree.gif)

### Auto-wire

![Auto-wire](https://raw.githubusercontent.com/lazyverilog/LazyVerilog/main/assets/videos/AutoWire.gif)

### Lint diagnostics

![Lint diagnostics](https://raw.githubusercontent.com/lazyverilog/LazyVerilog/main/assets/videos/lint_diagnostics.png)

More demos: [lazyverilog.github.io/demos](https://lazyverilog.github.io/demos).

## Commands

Open the Command Palette with `Ctrl+Shift+P`:

| Command | Description |
|---------|-------------|
| `LazyVerilog: Format Document` | Format the file |
| `LazyVerilog: Lint Current File` | Show diagnostics for the file |
| `LazyVerilog: Lint All Files` | Show diagnostics for all indexed project files |
| `LazyVerilog: Show RTL Hierarchy` | Open the module hierarchy |
| `LazyVerilog: Show RTL Hierarchy (Reverse)` | Open the reverse hierarchy from the current module |
| `LazyVerilog: Refresh RTL Tree` | Rebuild the tree shown in the RTL Hierarchy view |
| `LazyVerilog: Interface` | Inspect and edit instance connections |
| `LazyVerilog: Connect` | Connect two modules through the hierarchy |

Saving formats the file only when `[format].enable_format_on_save = true` is set in
`lazyverilog.toml`; `editor.formatOnSave` is not needed.

## Settings

| Setting | Default | Description |
|---------|---------|-------------|
| `lazyverilog.serverPath` | `""` | Path to a `lazyverilog-lsp` binary. If empty, uses `PATH` or downloads the server. |

For other file extensions, map them to a language in `settings.json`:

```json
{
  "files.associations": {
    "*.sverilog": "systemverilog",
    "*.vp": "verilog"
  }
}
```

## Links

- Documentation: [lazyverilog.github.io](https://lazyverilog.github.io)
- Source and Neovim plugin: [github.com/lazyverilog/LazyVerilog](https://github.com/lazyverilog/LazyVerilog)
- Issues: [github.com/lazyverilog/LazyVerilog/issues](https://github.com/lazyverilog/LazyVerilog/issues)

If LazyVerilog saves you time, a ⭐ on [GitHub](https://github.com/lazyverilog/LazyVerilog) helps
other RTL engineers find it.
