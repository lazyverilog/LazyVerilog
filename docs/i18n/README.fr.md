> 🤖 Traduction automatique générée par Claude ; la version anglaise d'origine fait foi : [README.md](../../README.md)

<p align="center">
  <img src="../../docs/public/logo.webp" alt="LazyVerilog logo" width="260">
</p>

<h1 align="center">⚡ LazyVerilog</h1>

<p align="center">
  <b>Un LSP SystemVerilog rapide et pragmatique pour le codage RTL.</b>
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
  <a href="#demo">Démo</a>
  ·
  <a href="#comparison">Comparaison</a>
  ·
  <a href="#features">Fonctionnalités</a>
  ·
  <a href="#getting-started">Premiers pas</a>
</p>


<p align="center">
  LazyVerilog est un LSP SystemVerilog écrit en C++, avec prise en charge de neovim et vscode.
  Il offre le formatage, le linting, la navigation, le survol, la complétion, les inlay hints et des actions de code RTL pour de véritables projets SystemVerilog.
</p>

<p align="center">
  <img src="../../assets/videos/AutoInst.gif" alt="Auto-instantiation: generate a module instance with its ports connected" width="720">
</p>

<p align="center">
  <sub>Si LazyVerilog vous fait gagner du temps, une ⭐ aide d'autres ingénieurs RTL à le découvrir.</sub>
</p>

&nbsp;

<a name="demo"></a>

## 🎬 Démo

<details>
<summary><b>🎨 Formatage</b></summary>

![Formatting](../../assets/videos/Format.gif)

</details>

<details>
<summary><b>🚨 Diagnostics du linter</b></summary>

![Lint diagnostics](../../assets/videos/lint_diagnostics.png)

</details>

<details>
<summary><b>⚡ Auto-complétion</b></summary>

![Auto-complete](../../assets/videos/AutoComplete.gif)

</details>

<details>
<summary><b>🌳 Arborescence RTL</b></summary>

![RTL tree](../../assets/videos/RtlTree.gif)

</details>

<details>
<summary><b>📂 Pliage de code</b></summary>

![Folding](../../assets/videos/Folding.gif)

</details>

<details>
<summary><b>🧭 Aller à la définition</b></summary>

![Go to definition](../../assets/videos/GoToDef.gif)

</details>

<details>
<summary><b>🔗 Connexion d'interface</b></summary>

![Interface connect](../../assets/videos/InterfaceConnect.gif)

</details>

<details>
<summary><b>🧩 Auto-instanciation</b></summary>

![Auto-instantiation](../../assets/videos/AutoInst.gif)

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
<summary><b>💡 Survol</b></summary>

![Hover](../../assets/videos/hover.gif)

</details>

<details>
<summary><b>💬 Inlay hints</b></summary>

![Inlay hints](../../assets/videos/inlay_hint.png)

</details>

<details>
<summary><b>🔍 Rechercher les références</b></summary>

![Find references](../../assets/videos/get_reference.gif)

</details>

<details>
<summary><b>✏️ Renommage</b></summary>

![Rename](../../assets/videos/rename.gif)

</details>

<details>
<summary><b>🔭 Symboles de l'espace de travail</b></summary>

![Workspace symbols](../../assets/videos/workspace_symbols.gif)

</details>

<details>
<summary><b>📝 Aide à la signature</b></summary>

![Signature help](../../assets/videos/sig_help.gif)

</details>

&nbsp;

<a name="comparison"></a>

## ⚖️ Comparaison

Comparaison entre LazyVerilog et les deux LSP SystemVerilog open-source les plus utilisés :
[`verible`](https://github.com/chipsalliance/verible/blob/master/verible/verilog/tools/ls/README.md)
 et [`svlangserver`](https://github.com/imc-trading/svlangserver).

| | ⚡ LazyVerilog | Verible LS | svlangserver |
|---|---|---|---|
| UVM, classes, packages | ✅ | ⚠️ | ❌ |
| Environnement d'exécution | C++ | C++ | Node.js |
| Parser | slang | Verible | indexeur maison |
| Diagnostics | parsing, lint, sémantique | parsing, lint | Verilator |
| Formatage | ✅ | ✅ | via Verible |
| Aller à la définition | ✅ | ✅ | ✅ |
| Rechercher les références | ✅ | ✅ | ❌ |
| Renommage | ✅ | ❌ | ❌ |
| Survol | ✅ | ⚠️ | ✅ |
| Complétion | ✅ | ❌ | ✅ |
| Aide à la signature | ✅ | ❌ | ✅ |
| Inlay hints | ✅ | ❌ | ❌ |
| Symboles | ✅ | ✅ | ✅ |
| Correction automatique du linter | ✅ (`--fix`) | ✅ | ❌ |
| Génération de code RTL | ✅ | ❌ | ❌ |
| Vue de la hiérarchie RTL | ✅ | ❌ | ✅ |
| Interface et connexion | ✅ | ❌ | ❌ |

⚠️ signifie partiel ou expérimental.

&nbsp;

<a name="features"></a>

## 📊 Fonctionnalités

Ce que LazyVerilog prend actuellement en charge :

| Fonctionnalité | État | Notes |
|---------|--------|-------|
| Formatage | ✅ | Configurable via `lazyverilog.toml` |
| Diagnostics du linter | ✅ | Diagnostics de parsing, diagnostics sémantiques optionnels et règles de lint/style configurables |
| Correctifs rapides du linter | ⚠️ | Ajout d'un `default` manquant, ajout d'une durée de vie `automatic` |
| Aller à la définition | ✅ | Modules, instances, ports, arguments nommés, symboles et macros |
| Rechercher les références | ✅ | Symboles et macros dans les fichiers ouverts et les fichiers du projet configurés |
| Renommer un symbole | ✅ | Au mieux, à l'échelle des fichiers du projet |
| Survol | ✅ | Détails des symboles pour les modules, ports, signaux, paramètres, typedefs, sous-programmes et macros |
| Complétion | ✅ | Auto-complétion contextuelle |
| Aide à la signature | ✅ | Fonctions, tasks, méthodes et constructeurs |
| Inlay hints | ✅ | Direction des ports lors de l'instanciation |
| Symboles du document | ✅ | Plan du fichier courant |
| Symboles de l'espace de travail | ✅ | Modules, interfaces, packages, classes et méthodes ; fonctions, tasks et typedefs ; requêtes `pkg::name` |
| Arborescence RTL | ✅ | Hiérarchie d'instanciation des modules |
| Diagramme | ✅ | Les modules, blocs et fils du buffer courant en ASCII art |
| Auto-instanciation / Auto-wire / Auto-arg / Auto-function / Auto-FF | ✅ | Diverses Code Actions pour la génération de RTL |
| Configuration locale au projet | ✅ | Personnalisation complète via `lazyverilog.toml` à la racine du projet |

&nbsp;

<a name="getting-started"></a>

## 🚀 Premiers pas

Installation, utilisation et configuration pour Neovim et VS Code : **https://lazyverilog.github.io**

Prérequis : **Neovim 0.11 ou plus récent** pour le plugin Neovim ; VS Code ne nécessite aucune configuration supplémentaire.
