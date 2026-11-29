# Install for Neovim

Requires **Neovim 0.11 or newer**. The plugin uses the `client:request()` LSP API added in 0.11; on 0.10 its
commands (`:RtlTree`, `:Interface`, `:Connect`, …) fail, and `setup()` stops with an error.

With [`lazy.nvim`](https://github.com/folke/lazy.nvim):

```lua
{
  "lazyverilog/LazyVerilog",
  submodules = false, -- only needed for v2.2.1 and older
  ft = { "systemverilog", "verilog" },
  config = function()
    require("lazyverilog").setup()
  end,
}
```

With Neovim 0.12's built-in [`vim.pack`](https://neovim.io/doc/user/pack.html#vim.pack):

```lua
vim.pack.add({ "https://github.com/lazyverilog/LazyVerilog" })
require("lazyverilog").setup()
```

Open a `.sv` file. The first launch downloads the server.

## Options

Pass options to `setup()`:

```lua
require("lazyverilog").setup({
  cmd = "/path/to/lazyverilog-lsp",
  folding = true,
  inlay_hints = true,
})
```

| Option | Default | Effect |
|--------|---------|--------|
| `cmd` | auto | Use this server binary instead of `PATH` or the managed download |
| `cmd_args` | `{}` | Extra server arguments, e.g. `{ "--implicit-project=off" }` |
| `filetypes` | `{ "systemverilog", "verilog" }` | File types the server attaches to |
| `extensions` | `{ "sv", "svh", "v", "vh" }` | File extensions given a filetype and attached on open. An extension other than these four becomes `systemverilog`. Replaces the default list, so list all you use, e.g. `{ "sv", "svh", "v", "vh", "sverilog" }` with [`[design].source_extensions`](../design/index.md#file-extensions) |
| `folding` | `true` | Fold from the server's folding ranges |
| `inlay_hints` | `true` | Show inlay hints |
| `on_attach` | `nil` | `function(client, bufnr)` run after the plugin's own attach setup |
| `capabilities` | `nil` | Client capabilities passed to `vim.lsp.start()` |
| `rtltree` | `{ align = false, path = "cwd" }` | [RtlTree](../rtl-tree/index.md) window: `align` lines up the `[file]` column; `path` shows files as `"cwd"`, `"project"`, `"tail"` or `"absolute"`; `show_instance_name` / `show_file` (unset by default) override `[rtltree]` |

`root_markers` is no longer used: the server finds the nearest `lazyverilog.toml` itself. Passing it
shows one warning and is otherwise ignored.

Set `folding` or `inlay_hints` to `false` for very large files or a slow machine.

Without a `lazyverilog.toml`, the server indexes the git checkout around the file. See
[Without a lazyverilog.toml](../configuration.md#without-a-lazyverilog-toml).

Next: [Usage in Neovim](../usage/neovim.md).
