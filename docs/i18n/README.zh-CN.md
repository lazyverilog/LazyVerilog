> 本文档由 Claude 自动翻译生成，内容以英文原版 [README.md](../../README.md) 为准。

<p align="center">
  <img src="../../docs/public/logo.webp" alt="LazyVerilog logo" width="260">
</p>

<h1 align="center">⚡ LazyVerilog</h1>

<p align="center">
  <b>面向 RTL 开发的快速、实用的 SystemVerilog LSP。</b>
</p>

<p align="center">
  <a href="https://github.com/lazyverilog/LazyVerilog/actions/workflows/ci.yml"><img src="https://github.com/lazyverilog/LazyVerilog/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/lazyverilog/LazyVerilog/actions/workflows/release.yml"><img src="https://github.com/lazyverilog/LazyVerilog/actions/workflows/release.yml/badge.svg" alt="Release"></a>
</p>

<p align="center">
  <a href="https://github.com/lazyverilog/LazyVerilog/stargazers">
    <img alt="GitHub stars" src="https://img.shields.io/github/stars/lazyverilog/LazyVerilog?style=for-the-badge&logo=starship&label=%E2%AD%90%20Stars&color=ffd166&labelColor=2b2d42">
  </a>
  <a href="https://github.com/lazyverilog/LazyVerilog/releases/latest">
    <img alt="Latest release" src="https://img.shields.io/github/v/release/lazyverilog/LazyVerilog?style=for-the-badge&logo=github">
  </a>
  <a href="https://github.com/lazyverilog/LazyVerilog/issues">
    <img alt="GitHub issues" src="https://img.shields.io/github/issues/lazyverilog/LazyVerilog?style=for-the-badge">
  </a>
  <a href="https://github.com/sponsors/kjoonha">
    <img alt="Sponsor kjoonha" src="https://img.shields.io/badge/Sponsor-kjoonha-ea4aaa?style=for-the-badge&logo=githubsponsors&logoColor=white&labelColor=2b2d42">
  </a>
</p>

<p align="center">
  <a href="../../README.md">English</a>
  ·
  <a href="https://github.com/lazyverilog/LazyVerilog/blob/main/docs/i18n/README.ko.md">한국어</a>
  ·
  <b>简体中文</b>
</p>

<p align="center">
  <a href="#demo">演示</a>
  ·
  <a href="#comparison">对比</a>
  ·
  <a href="#features">功能</a>
  ·
  <a href="#getting-started">快速上手</a>
</p>


<p align="center">
  LazyVerilog 是一款用 C++ 编写的 SystemVerilog LSP，支持 neovim 和 vscode。
  它为真实的 SystemVerilog 项目提供格式化、lint、代码导航、悬停提示、自动补全、Inlay Hints 以及 RTL 代码操作（Code Action）。
</p>

<p align="center">
  <img src="../../assets/videos/AutoInst.gif" alt="Auto-instantiation: generate a module instance with its ports connected" width="720">
</p>

<p align="center">
  <sub>如果 LazyVerilog 帮你节省了时间，点个 ⭐ 可以让更多 RTL 工程师发现它。</sub>
</p>

&nbsp;

<a name="demo"></a>

## 🎬 演示

<details>
<summary><b>🎨 格式化</b></summary>

![Formatting](../../assets/videos/Format.gif)

</details>

<details>
<summary><b>🚨 Lint 诊断</b></summary>

![Lint diagnostics](../../assets/videos/lint_diagnostics.png)

</details>

<details>
<summary><b>⚡ 自动补全</b></summary>

![Auto-complete](../../assets/videos/AutoComplete.gif)

</details>

<details>
<summary><b>🌳 RTL 层次树</b></summary>

![RTL tree](../../assets/videos/RtlTree.gif)

</details>

<details>
<summary><b>📂 代码折叠</b></summary>

![Folding](../../assets/videos/Folding.gif)

</details>

<details>
<summary><b>🧭 跳转到定义</b></summary>

![Go to definition](../../assets/videos/GoToDef.gif)

</details>

<details>
<summary><b>🔗 Interface 连接</b></summary>

![Interface connect](../../assets/videos/InterfaceConnect.gif)

</details>

<details>
<summary><b>🧩 自动例化</b></summary>

![Auto-instantiation](../../assets/videos/AutoInst.gif)

</details>

<details>
<summary><b>🔌 自动连线</b></summary>

![Auto-wire](../../assets/videos/AutoWire.gif)

</details>

<details>
<summary><b>🛠️ 自动端口列表</b></summary>

![Auto-arg](../../assets/videos/AutoArg.gif)

</details>

<details>
<summary><b>💡 悬停提示</b></summary>

![Hover](../../assets/videos/hover.gif)

</details>

<details>
<summary><b>💬 Inlay Hints</b></summary>

![Inlay hints](../../assets/videos/inlay_hint.png)

</details>

<details>
<summary><b>🔍 查找引用</b></summary>

![Find references](../../assets/videos/get_reference.gif)

</details>

<details>
<summary><b>✏️ 重命名</b></summary>

![Rename](../../assets/videos/rename.gif)

</details>

<details>
<summary><b>🔭 工作区符号</b></summary>

![Workspace symbols](../../assets/videos/workspace_symbols.gif)

</details>

<details>
<summary><b>📝 签名帮助</b></summary>

![Signature help](../../assets/videos/sig_help.gif)

</details>

&nbsp;

<a name="comparison"></a>

## ⚖️ 对比

LazyVerilog 与两款最常用的开源 SystemVerilog LSP 的对比：
[`verible`](https://github.com/chipsalliance/verible/blob/master/verible/verilog/tools/ls/README.md)
 和 [`svlangserver`](https://github.com/imc-trading/svlangserver)。

| | ⚡ LazyVerilog | Verible LS | svlangserver |
|---|---|---|---|
| UVM、类、package | ✅ | ⚠️ | ❌ |
| 运行时 | C++ | C++ | Node.js |
| 解析器 | slang | Verible | 自研索引器 |
| 诊断 | 解析、lint、语义 | 解析、lint | Verilator |
| 格式化 | ✅ | ✅ | 依赖 Verible |
| 跳转到定义 | ✅ | ✅ | ✅ |
| 查找引用 | ✅ | ✅ | ❌ |
| 重命名 | ✅ | ❌ | ❌ |
| 悬停提示 | ✅ | ⚠️ | ✅ |
| 自动补全 | ✅ | ❌ | ✅ |
| 签名帮助 | ✅ | ❌ | ✅ |
| Inlay Hints | ✅ | ❌ | ❌ |
| 符号 | ✅ | ✅ | ✅ |
| Lint 自动修复 | ✅ (`--fix`) | ✅ | ❌ |
| RTL 代码生成 | ✅ | ❌ | ❌ |
| RTL 层次视图 | ✅ | ❌ | ✅ |
| Interface 与连线 | ✅ | ❌ | ❌ |

⚠️ 表示部分支持或处于实验阶段。

&nbsp;

<a name="features"></a>

## 📊 功能

LazyVerilog 目前支持的功能：

| 功能 | 状态 | 说明 |
|---------|--------|-------|
| 格式化 | ✅ | 可通过 `lazyverilog.toml` 配置 |
| Lint 诊断 | ✅ | 解析诊断、可选的语义诊断，以及可配置的 lint/风格规则 |
| Lint 快速修复 | ⚠️ | 补全缺失的 `default`、添加 `automatic` 生命周期 |
| 跳转到定义 | ✅ | 模块、实例、端口、具名实参、符号和宏 |
| 查找引用 | ✅ | 在已打开文件和已配置的项目文件中查找符号与宏 |
| 重命名符号 | ✅ | 在项目文件范围内尽力而为地重命名 |
| 悬停提示 | ✅ | 显示模块、端口、信号、参数、typedef、子程序和宏的符号详情 |
| 自动补全 | ✅ | 上下文感知的自动补全 |
| 签名帮助 | ✅ | function、task、方法和构造函数 |
| Inlay Hints | ✅ | 例化时显示端口方向 |
| 文档符号 | ✅ | 当前文件的结构大纲 |
| 工作区符号 | ✅ | 模块、interface、package、类和方法；function、task 和 typedef；支持 `pkg::name` 查询 |
| RTL 层次树 | ✅ | 模块例化层次结构 |
| 自动例化 / 自动连线 / 自动端口列表 / 自动函数 / 自动触发器 | ✅ | 用于 RTL 代码生成的多种 Code Action |
| 项目级配置 | ✅ | 通过项目根目录的 `lazyverilog.toml` 实现完整自定义 |

&nbsp;

<a name="getting-started"></a>

## 🚀 快速上手

Neovim 与 VS Code 的安装、使用和配置说明：**https://lazyverilog.github.io**

环境要求：Neovim 插件需要 **Neovim 0.11 或更高版本**；VS Code 无需额外配置。
