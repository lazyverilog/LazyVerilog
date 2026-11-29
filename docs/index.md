---
layout: home
title: LazyVerilog
titleTemplate: A fast, practical SystemVerilog LSP

hero:
  name: LazyVerilog
  text: A fast SystemVerilog LSP.
  tagline: Written in C++, parsed by slang. For Neovim and VS Code.
  image:
    src: /logo.webp
    alt: LazyVerilog logo, a sleeping otter resting on the letters LV
  actions:
    - theme: brand
      text: Installation
      link: /installation/
    - theme: alt
      text: Features
      link: /features
    - theme: alt
      text: Usage
      link: /usage/
    - theme: alt
      text: Configuration
      link: /configuration
---

## Install

Both editors download the matching `lazyverilog-lsp` server on first use.

### Neovim

Requires **Neovim 0.11 or newer**.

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

More in [Install for Neovim](/installation/neovim).

### VS Code

Install from the
[Visual Studio Marketplace](https://marketplace.visualstudio.com/items?itemName=lazyverilog.lazyverilog-vscode),
then open a `.sv` file. More in [Install for VS Code](/installation/vscode).

### Then

Add a [`lazyverilog.toml`](/usage/) to your project. It points LazyVerilog at your filelist.
