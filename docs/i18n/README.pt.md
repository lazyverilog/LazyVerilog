> ⚠️ Esta é uma tradução automática gerada pelo Claude. O original em inglês é a referência oficial: [README.md](../../README.md).

<p align="center">
  <img src="../../docs/public/logo.webp" alt="LazyVerilog logo" width="260">
</p>

<h1 align="center">⚡ LazyVerilog</h1>

<p align="center">
  <b>Um LSP de SystemVerilog rápido e prático para codificação de RTL.</b>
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
  <b>English</b>
  ·
  <a href="https://github.com/lazyverilog/LazyVerilog/blob/main/docs/i18n/README.ko.md">한국어</a>
</p>

<p align="center">
  <a href="#demo">Demonstração</a>
  ·
  <a href="#comparison">Comparativo</a>
  ·
  <a href="#features">Recursos</a>
  ·
  <a href="#getting-started">Primeiros passos</a>
</p>


<p align="center">
  O LazyVerilog é um LSP de SystemVerilog escrito em C++ com suporte a neovim e vscode.
  Ele oferece formatação, linting, navegação, hover, autocompletar, inlay hints e code actions de RTL para projetos reais em SystemVerilog.
</p>

<p align="center">
  <img src="../../assets/videos/AutoInst.gif" alt="Auto-instanciação: gera uma instância de módulo com suas portas conectadas" width="720">
</p>

<p align="center">
  <sub>Se o LazyVerilog economiza seu tempo, uma ⭐ ajuda outros engenheiros de RTL a encontrá-lo.</sub>
</p>

&nbsp;

<a name="demo"></a>

## 🎬 Demonstração

<details>
<summary><b>🎨 Formatação</b></summary>

![Formatação](../../assets/videos/Format.gif)

</details>

<details>
<summary><b>🚨 Diagnósticos do linter</b></summary>

![Diagnósticos do linter](../../assets/videos/lint_diagnostics.png)

</details>

<details>
<summary><b>⚡ Autocompletar</b></summary>

![Autocompletar](../../assets/videos/AutoComplete.gif)

</details>

<details>
<summary><b>🌳 Árvore de RTL</b></summary>

![Árvore de RTL](../../assets/videos/RtlTree.gif)

</details>

<details>
<summary><b>📂 Dobramento de código</b></summary>

![Dobramento de código](../../assets/videos/Folding.gif)

</details>

<details>
<summary><b>🧭 Ir para definição</b></summary>

![Ir para definição](../../assets/videos/GoToDef.gif)

</details>

<details>
<summary><b>🔗 Conexão de interface</b></summary>

![Conexão de interface](../../assets/videos/InterfaceConnect.gif)

</details>

<details>
<summary><b>🧩 Auto-instanciação</b></summary>

![Auto-instanciação](../../assets/videos/AutoInst.gif)

</details>

<details>
<summary><b>🔌 Auto-wire</b></summary>

![Auto-wire](../../assets/videos/AutoWire.gif)

</details>

<details>
<summary><b>🛠️ Auto-arg</b></summary>

![Auto-arg](../../assets/videos/AutoArg.gif)

</details>

<details>
<summary><b>💡 Hover</b></summary>

![Hover](../../assets/videos/hover.gif)

</details>

<details>
<summary><b>💬 Inlay hints</b></summary>

![Inlay hints](../../assets/videos/inlay_hint.png)

</details>

<details>
<summary><b>🔍 Localizar referências</b></summary>

![Localizar referências](../../assets/videos/get_reference.gif)

</details>

<details>
<summary><b>✏️ Renomear</b></summary>

![Renomear](../../assets/videos/rename.gif)

</details>

<details>
<summary><b>🔭 Símbolos do workspace</b></summary>

![Símbolos do workspace](../../assets/videos/workspace_symbols.gif)

</details>

<details>
<summary><b>📝 Ajuda de assinatura</b></summary>

![Ajuda de assinatura](../../assets/videos/sig_help.gif)

</details>

&nbsp;

<a name="comparison"></a>

## ⚖️ Comparativo

Comparativo entre o LazyVerilog e os dois LSPs de SystemVerilog open-source mais utilizados:
[`verible`](https://github.com/chipsalliance/verible/blob/master/verible/verilog/tools/ls/README.md)
 e [`svlangserver`](https://github.com/imc-trading/svlangserver).

| | ⚡ LazyVerilog | Verible LS | svlangserver |
|---|---|---|---|
| UVM, classes, packages | ✅ | ⚠️ | ❌ |
| Runtime | C++ | C++ | Node.js |
| Parser | slang | Verible | indexador próprio |
| Diagnósticos | parse, lint, semântico | parse, lint | Verilator |
| Formatação | ✅ | ✅ | via Verible |
| Ir para definição | ✅ | ✅ | ✅ |
| Localizar referências | ✅ | ✅ | ❌ |
| Renomear | ✅ | ❌ | ❌ |
| Hover | ✅ | ⚠️ | ✅ |
| Autocompletar | ✅ | ❌ | ✅ |
| Ajuda de assinatura | ✅ | ❌ | ✅ |
| Inlay hints | ✅ | ❌ | ❌ |
| Símbolos | ✅ | ✅ | ✅ |
| Correção automática do linter | ✅ (`--fix`) | ✅ | ❌ |
| Geração de código RTL | ✅ | ❌ | ❌ |
| Visualização da hierarquia de RTL | ✅ | ❌ | ✅ |
| Interface e conexão | ✅ | ❌ | ❌ |

⚠️ indica suporte parcial ou experimental.

&nbsp;

<a name="features"></a>

## 📊 Recursos

O que o LazyVerilog suporta atualmente:

| Recurso | Status | Observações |
|---------|--------|-------|
| Formatação | ✅ | Configurável via `lazyverilog.toml` |
| Diagnósticos do linter | ✅ | Diagnósticos de parse, diagnósticos semânticos opcionais e regras de lint/estilo configuráveis |
| Correções rápidas do linter | ⚠️ | Adicionar um `default` ausente, adicionar um lifetime `automatic` |
| Ir para definição | ✅ | Módulos, instâncias, portas, argumentos nomeados, símbolos e macros |
| Localizar referências | ✅ | Símbolos e macros nos arquivos abertos e nos arquivos de projeto configurados |
| Renomear símbolo | ✅ | Melhor esforço em todos os arquivos do projeto |
| Hover | ✅ | Detalhes de símbolos para módulos, portas, sinais, parâmetros, typedefs, sub-rotinas e macros |
| Autocompletar | ✅ | Sugestões sensíveis ao contexto |
| Ajuda de assinatura | ✅ | Funções, tasks, métodos e construtores |
| Inlay hints | ✅ | Direções das portas na instanciação |
| Símbolos do documento | ✅ | Estrutura do arquivo atual |
| Símbolos do workspace | ✅ | Módulos, interfaces, packages, classes e métodos; funções, tasks e typedefs; consultas `pkg::name` |
| Árvore de RTL | ✅ | Hierarquia de instanciação de módulos |
| Diagrama | ✅ | Módulos, blocos e fios do buffer atual em ASCII art |
| Auto-instanciação / Auto-wire / Auto-arg / Auto-function / Auto-FF | ✅ | Diversas Code Actions para geração de RTL |
| Configuração local do projeto | ✅ | Personalização completa via `lazyverilog.toml` na raiz do projeto |

&nbsp;

<a name="getting-started"></a>

## 🚀 Primeiros passos

Instalação, uso e configuração para Neovim e VS Code: **https://lazyverilog.github.io**

Requisitos: **Neovim 0.11 ou mais recente** para o plugin do Neovim; o VS Code não precisa de configuração adicional.
