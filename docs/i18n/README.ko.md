> 이 문서는 Claude가 생성한 자동 번역본이며, 정확한 내용은 영문 원본 [README.md](../../README.md)를 기준으로 합니다.

<p align="center">
  <img src="../../docs/public/logo.webp" alt="LazyVerilog logo" width="260">
</p>

<h1 align="center">⚡ LazyVerilog</h1>

<p align="center">
  <b>RTL 코딩을 위한 빠르고 실용적인 SystemVerilog LSP.</b>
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
  <a href="https://github.com/lazyverilog/LazyVerilog/blob/main/README.md">English</a>
  ·
  <b>한국어</b>
</p>

<p align="center">
  <a href="#demo">데모</a>
  ·
  <a href="#comparison">비교</a>
  ·
  <a href="#features">기능</a>
  ·
  <a href="#getting-started">시작하기</a>
</p>


<p align="center">
  LazyVerilog는 C++로 작성된 SystemVerilog LSP로, neovim과 vscode를 지원합니다.
  실제 SystemVerilog 프로젝트를 위한 포매팅, 린팅, 코드 탐색, hover, 자동 완성, inlay hint, RTL 코드 액션을 제공합니다.
</p>

<p align="center">
  <img src="../../assets/videos/AutoInst.gif" alt="Auto-instantiation: generate a module instance with its ports connected" width="720">
</p>

<p align="center">
  <sub>LazyVerilog가 시간을 아껴주었다면, ⭐ 하나가 다른 RTL 엔지니어들이 이 프로젝트를 발견하는 데 도움이 됩니다.</sub>
</p>

&nbsp;

<a name="demo"></a>

## 🎬 데모

<details>
<summary><b>🎨 포매팅</b></summary>

![Formatting](../../assets/videos/Format.gif)

</details>

<details>
<summary><b>🚨 Lint 진단</b></summary>

![Lint diagnostics](../../assets/videos/lint_diagnostics.png)

</details>

<details>
<summary><b>⚡ 자동 완성</b></summary>

![Auto-complete](../../assets/videos/AutoComplete.gif)

</details>

<details>
<summary><b>🌳 RTL 트리</b></summary>

![RTL tree](../../assets/videos/RtlTree.gif)

</details>

<details>
<summary><b>📂 코드 접기</b></summary>

![Folding](../../assets/videos/Folding.gif)

</details>

<details>
<summary><b>🧭 정의로 이동</b></summary>

![Go to definition](../../assets/videos/GoToDef.gif)

</details>

<details>
<summary><b>🔗 인터페이스 연결</b></summary>

![Interface connect](../../assets/videos/InterfaceConnect.gif)

</details>

<details>
<summary><b>🧩 자동 인스턴스화</b></summary>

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
<summary><b>💡 Hover</b></summary>

![Hover](../../assets/videos/hover.gif)

</details>

<details>
<summary><b>💬 Inlay hint</b></summary>

![Inlay hints](../../assets/videos/inlay_hint.png)

</details>

<details>
<summary><b>🔍 참조 찾기</b></summary>

![Find references](../../assets/videos/get_reference.gif)

</details>

<details>
<summary><b>✏️ 이름 바꾸기</b></summary>

![Rename](../../assets/videos/rename.gif)

</details>

<details>
<summary><b>🔭 워크스페이스 심볼</b></summary>

![Workspace symbols](../../assets/videos/workspace_symbols.gif)

</details>

<details>
<summary><b>📝 시그니처 도움말</b></summary>

![Signature help](../../assets/videos/sig_help.gif)

</details>

&nbsp;

<a name="comparison"></a>

## ⚖️ 비교

LazyVerilog와 가장 널리 쓰이는 두 오픈소스 SystemVerilog LSP인
[`verible`](https://github.com/chipsalliance/verible/blob/master/verible/verilog/tools/ls/README.md),
[`svlangserver`](https://github.com/imc-trading/svlangserver)의 비교입니다.

| | ⚡ LazyVerilog | Verible LS | svlangserver |
|---|---|---|---|
| UVM, 클래스, 패키지 | ✅ | ⚠️ | ❌ |
| 런타임 | C++ | C++ | Node.js |
| 파서 | slang | Verible | 자체 인덱서 |
| 진단 | parse, lint, semantic | parse, lint | Verilator |
| 포매팅 | ✅ | ✅ | Verible 경유 |
| 정의로 이동 | ✅ | ✅ | ✅ |
| 참조 찾기 | ✅ | ✅ | ❌ |
| 이름 바꾸기 | ✅ | ❌ | ❌ |
| Hover | ✅ | ⚠️ | ✅ |
| 자동 완성 | ✅ | ❌ | ✅ |
| 시그니처 도움말 | ✅ | ❌ | ✅ |
| Inlay hint | ✅ | ❌ | ❌ |
| 심볼 | ✅ | ✅ | ✅ |
| Lint 자동 수정 | ✅ (`--fix`) | ✅ | ❌ |
| RTL 코드 생성 | ✅ | ❌ | ❌ |
| RTL 계층 뷰 | ✅ | ❌ | ✅ |
| 인터페이스 및 연결 | ✅ | ❌ | ❌ |

⚠️ 는 부분 지원 또는 실험적 지원을 의미합니다.

&nbsp;

<a name="features"></a>

## 📊 기능

LazyVerilog가 현재 지원하는 기능:

| 기능 | 상태 | 비고 |
|---------|--------|-------|
| 포매팅 | ✅ | `lazyverilog.toml`로 설정 가능 |
| Lint 진단 | ✅ | 파스 진단, 선택적 시맨틱 진단, 설정 가능한 lint/스타일 규칙 |
| Lint 빠른 수정 | ⚠️ | 누락된 `default` 추가, `automatic` 수명 지정자 추가 |
| 정의로 이동 | ✅ | 모듈, 인스턴스, 포트, 명명된 인자, 심볼, 매크로 |
| 참조 찾기 | ✅ | 열려 있는 파일과 설정된 프로젝트 파일 전반의 심볼 및 매크로 |
| 심볼 이름 바꾸기 | ✅ | 프로젝트 파일 전반에 걸친 best-effort 방식 |
| Hover | ✅ | 모듈, 포트, 신호, 파라미터, typedef, 서브루틴, 매크로의 상세 정보 |
| 자동 완성 | ✅ | 문맥을 인식하는 자동 완성 |
| 시그니처 도움말 | ✅ | 함수, 태스크, 메서드, 생성자 |
| Inlay hint | ✅ | 인스턴스화 시 포트 방향 표시 |
| 문서 심볼 | ✅ | 현재 파일의 아웃라인 |
| 워크스페이스 심볼 | ✅ | 모듈, 인터페이스, 패키지, 클래스 및 메서드, 함수, 태스크, typedef, `pkg::name` 형식 질의 |
| RTL 트리 | ✅ | 모듈 인스턴스화 계층 구조 |
| 다이어그램 | ✅ | 현재 버퍼의 모듈, 블록, 와이어를 ASCII 아트로 표현 |
| Auto-instantiation / Auto-wire / Auto-arg / Auto-function / Auto-FF | ✅ | RTL 생성을 위한 다양한 Code Action |
| 프로젝트 로컬 설정 | ✅ | 프로젝트 루트의 `lazyverilog.toml`로 전체 커스터마이징 가능 |

&nbsp;

<a name="getting-started"></a>

## 🚀 시작하기

Neovim과 VS Code용 설치, 사용법, 설정 방법: **https://lazyverilog.github.io**

요구 사항: Neovim 플러그인은 **Neovim 0.11 이상**이 필요하며, VS Code는 추가 설정이 필요하지 않습니다.
