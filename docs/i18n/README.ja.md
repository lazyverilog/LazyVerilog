> この文書は Claude による自動翻訳です。原文である英語版 [README.md](../../README.md) が正本となります。

<p align="center">
  <img src="../../docs/public/logo.webp" alt="LazyVerilog logo" width="260">
</p>

<h1 align="center">⚡ LazyVerilog</h1>

<p align="center">
  <b>RTL コーディングのための、高速で実用的な SystemVerilog LSP。</b>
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
  <a href="#demo">デモ</a>
  ·
  <a href="#comparison">比較</a>
  ·
  <a href="#features">機能</a>
  ·
  <a href="#getting-started">はじめに</a>
</p>


<p align="center">
  LazyVerilog は C++ で書かれた SystemVerilog LSP で、neovim と vscode をサポートしています。
  実際の SystemVerilog プロジェクトに対して、フォーマット、lint、コードナビゲーション、ホバー、補完、インレイヒント、RTL コードアクションを提供します。
</p>

<p align="center">
  <img src="../../assets/videos/AutoInst.gif" alt="Auto-instantiation: generate a module instance with its ports connected" width="720">
</p>

<p align="center">
  <sub>LazyVerilog が作業時間の短縮に役立ったなら、⭐ を付けていただけると他の RTL エンジニアにも見つけてもらいやすくなります。</sub>
</p>

&nbsp;

<a name="demo"></a>

## 🎬 デモ

<details>
<summary><b>🎨 フォーマット</b></summary>

![Formatting](../../assets/videos/Format.gif)

</details>

<details>
<summary><b>🚨 Lint 診断</b></summary>

![Lint diagnostics](../../assets/videos/lint_diagnostics.png)

</details>

<details>
<summary><b>⚡ 自動補完</b></summary>

![Auto-complete](../../assets/videos/AutoComplete.gif)

</details>

<details>
<summary><b>🌳 RTL ツリー</b></summary>

![RTL tree](../../assets/videos/RtlTree.gif)

</details>

<details>
<summary><b>📂 折りたたみ</b></summary>

![Folding](../../assets/videos/Folding.gif)

</details>

<details>
<summary><b>🧭 定義へ移動</b></summary>

![Go to definition](../../assets/videos/GoToDef.gif)

</details>

<details>
<summary><b>🔗 インターフェース接続</b></summary>

![Interface connect](../../assets/videos/InterfaceConnect.gif)

</details>

<details>
<summary><b>🧩 自動インスタンス化</b></summary>

![Auto-instantiation](../../assets/videos/AutoInst.gif)

</details>

<details>
<summary><b>🔌 自動ワイヤ生成</b></summary>

![Auto-wire](../../assets/videos/AutoWire.gif)

</details>

<details>
<summary><b>🛠️ 自動ポート宣言</b></summary>

![Auto-arg](../../assets/videos/AutoArg.gif)

</details>

<details>
<summary><b>💡 ホバー</b></summary>

![Hover](../../assets/videos/hover.gif)

</details>

<details>
<summary><b>💬 インレイヒント</b></summary>

![Inlay hints](../../assets/videos/inlay_hint.png)

</details>

<details>
<summary><b>🔍 参照の検索</b></summary>

![Find references](../../assets/videos/get_reference.gif)

</details>

<details>
<summary><b>✏️ リネーム</b></summary>

![Rename](../../assets/videos/rename.gif)

</details>

<details>
<summary><b>🔭 ワークスペースシンボル</b></summary>

![Workspace symbols](../../assets/videos/workspace_symbols.gif)

</details>

<details>
<summary><b>📝 シグネチャヘルプ</b></summary>

![Signature help](../../assets/videos/sig_help.gif)

</details>

&nbsp;

<a name="comparison"></a>

## ⚖️ 比較

LazyVerilog と、最も広く使われているオープンソースの SystemVerilog LSP である
[`verible`](https://github.com/chipsalliance/verible/blob/master/verible/verilog/tools/ls/README.md)
および [`svlangserver`](https://github.com/imc-trading/svlangserver) との比較です。

| | ⚡ LazyVerilog | Verible LS | svlangserver |
|---|---|---|---|
| UVM、クラス、パッケージ | ✅ | ⚠️ | ❌ |
| ランタイム | C++ | C++ | Node.js |
| パーサー | slang | Verible | 独自インデクサ |
| 診断 | パース、lint、セマンティック | パース、lint | Verilator |
| フォーマット | ✅ | ✅ | Verible 経由 |
| 定義へ移動 | ✅ | ✅ | ✅ |
| 参照の検索 | ✅ | ✅ | ❌ |
| リネーム | ✅ | ❌ | ❌ |
| ホバー | ✅ | ⚠️ | ✅ |
| 補完 | ✅ | ❌ | ✅ |
| シグネチャヘルプ | ✅ | ❌ | ✅ |
| インレイヒント | ✅ | ❌ | ❌ |
| シンボル | ✅ | ✅ | ✅ |
| Lint の自動修正 | ✅ (`--fix`) | ✅ | ❌ |
| RTL コード生成 | ✅ | ❌ | ❌ |
| RTL 階層ビュー | ✅ | ❌ | ✅ |
| インターフェースと接続 | ✅ | ❌ | ❌ |

⚠️ は部分的または実験的なサポートを意味します。

&nbsp;

<a name="features"></a>

## 📊 機能

LazyVerilog が現在サポートしている機能は次のとおりです。

| 機能 | ステータス | 備考 |
|---------|--------|-------|
| フォーマット | ✅ | `lazyverilog.toml` で設定可能 |
| Lint 診断 | ✅ | パース診断、オプションのセマンティック診断、設定可能な lint／スタイルルール |
| Lint クイックフィックス | ⚠️ | 不足している `default` の追加、`automatic` ライフタイムの追加 |
| 定義へ移動 | ✅ | モジュール、インスタンス、ポート、名前付き引数、シンボル、マクロ |
| 参照の検索 | ✅ | 開いているファイルおよび設定済みプロジェクトファイル全体のシンボルとマクロ |
| シンボルのリネーム | ✅ | プロジェクトファイル全体にベストエフォートで適用 |
| ホバー | ✅ | モジュール、ポート、信号、パラメータ、typedef、サブルーチン、マクロのシンボル詳細 |
| 補完 | ✅ | コンテキストを考慮した自動補完 |
| シグネチャヘルプ | ✅ | 関数、タスク、メソッド、コンストラクタ |
| インレイヒント | ✅ | インスタンス化時のポート方向 |
| ドキュメントシンボル | ✅ | 現在のファイルのアウトライン |
| ワークスペースシンボル | ✅ | モジュール、インターフェース、パッケージ、クラス、メソッド、関数、タスク、typedef、`pkg::name` 形式のクエリ |
| RTL ツリー | ✅ | モジュールのインスタンス化階層 |
| ダイアグラム | ✅ | 現在のバッファのモジュール、ブロック、ワイヤを ASCII アートで表示 |
| 自動インスタンス化／自動ワイヤ生成／自動ポート宣言／自動関数生成／自動 FF 生成 | ✅ | RTL 生成のための各種コードアクション |
| プロジェクトローカル設定 | ✅ | プロジェクトルートの `lazyverilog.toml` で完全にカスタマイズ可能 |

&nbsp;

<a name="getting-started"></a>

## 🚀 はじめに

Neovim および VS Code 向けのインストール、使い方、設定については **https://lazyverilog.github.io** を参照してください。

必要環境: Neovim プラグインには **Neovim 0.11 以降** が必要です。VS Code の場合は追加のセットアップは不要です。
