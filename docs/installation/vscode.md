# Install for VS Code

Install LazyVerilog from the
[Visual Studio Marketplace](https://marketplace.visualstudio.com/items?itemName=lazyverilog.lazyverilog-vscode),
then open a `.sv`, `.svh`, `.v`, or `.vh` file. The extension downloads the server on first use.

Without a `lazyverilog.toml`, the server indexes the workspace folder. See
[Without a lazyverilog.toml](../configuration.md#without-a-lazyverilog-toml).

## Use your own server binary

```json
{
  "lazyverilog.serverPath": "/path/to/lazyverilog-lsp"
}
```

## Other file extensions

The extension starts for `.sv`, `.svh`, `.v` and `.vh` files. For a project's own extensions
(see [`[design].source_extensions`](../design/index.md#file-extensions)), map them to a language
in `settings.json`:

```json
{
  "files.associations": {
    "*.sverilog": "systemverilog",
    "*.vp": "verilog"
  }
}
```

## Install from a VSIX

If the Marketplace version is not available yet, download the `.vsix` from the latest
[GitHub Release](https://github.com/lazyverilog/LazyVerilog/releases/latest), then:

1. Press `Ctrl+Shift+P`.
2. Run `Extensions: Install from VSIX...`.
3. Select the downloaded file.

Next: [Usage in VS Code](../usage/vscode.md).
