#!/usr/bin/env python3
"""End-to-end check that deeply nested code ends neither the server nor the lint CLI.

  modules nested in each other, and a header that includes itself behind an
      open `module`: opened, indexed and compiled, each by its own thread.  The
      server still answers afterwards.

On Linux it runs them with a stack limit of 512 KB, so that a thread with the
platform's stack is found there too.  macOS and Windows give a thread 512 KB and
1 MB whatever the limit is, and macOS refuses to lower it.

    tools/deep_tree_smoke.py --binary build/lazyverilog-lsp --lint build/lazyverilog-lint
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I drops the script dir
from lsp_client import Client  # noqa: E402

STACK = 512 * 1024


def nested_modules(depth: int) -> dict[str, str]:
    return {"t.sv": "module t;\n" * depth + "int nn;\n" + "endmodule\n" * depth}


CASES = {
    "nested modules": nested_modules(4000),
    "a header that includes itself": {
        "t.sv": '`include "h.svh"\nint nn;\n',
        "h.svh": 'module t; `include "h.svh"\n',
    },
}


def serve(binary: str, root: Path, timeout: float) -> str:
    """What went wrong, or nothing."""
    source = root / "t.sv"
    client = Client([str(Path(binary).resolve())], str(root))
    try:
        client.request("initialize", {"processId": os.getpid(), "rootUri": root.as_uri(),
                                      "capabilities": {}}, timeout=timeout)
        client.notify("initialized", {})
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": source.as_uri(), "languageId": "systemverilog", "version": 1,
            "text": source.read_text()}})
        # Diagnostics of the compilation come after the parse and the index.
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and client.proc.poll() is None:
            client.request("textDocument/documentSymbol",
                           {"textDocument": {"uri": source.as_uri()}}, timeout=timeout)
            if client.proc.poll() is None and (root / ".cache").exists():
                break
            time.sleep(0.1)
        time.sleep(1.5)  # the compilation's debounce, and the compilation
        _, answer = client.request("workspace/symbol", {"query": "nn"}, timeout=timeout)
        if not answer or "result" not in answer:
            return f"no answer: {answer}"
        client.request("shutdown", None, timeout=timeout)
        client.notify("exit", None)
        code = client.proc.wait(timeout=timeout)
        return f"exit code {code}" if code else ""
    except Exception as e:  # noqa: BLE001 - any of them is the finding
        return f"{e!r}, exit code {client.proc.poll()}"
    finally:
        client.proc.kill()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--binary", required=True)
    ap.add_argument("--lint", required=True)
    ap.add_argument("--timeout", type=float, default=60.0)
    args = ap.parse_args()

    if sys.platform == "linux":
        import resource
        _, hard = resource.getrlimit(resource.RLIMIT_STACK)
        resource.setrlimit(resource.RLIMIT_STACK, (STACK, hard))  # the children's

    failures = []
    tmp = Path(tempfile.mkdtemp(prefix="lazyverilog-deep-tree-smoke-")).resolve()
    try:
        for number, (name, files) in enumerate(CASES.items()):
            root = tmp / str(number)
            root.mkdir()
            for file, text in files.items():
                (root / file).write_text(text)
            (root / "files.f").write_text("+incdir+.\nt.sv\n")
            (root / "lazyverilog.toml").write_text(
                '[design]\nvcode = "files.f"\n[compilation]\nbackground_compilation = true\n')
            if wrong := serve(args.binary, root, args.timeout):
                failures.append(f"server, {name}: {wrong}")
            lint = subprocess.run([str(Path(args.lint).resolve()), "t.sv"], cwd=root,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                  timeout=args.timeout)
            if lint.returncode not in (0, 2):  # 2: it found errors
                failures.append(f"lint, {name}: exit code {lint.returncode}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    for failure in failures:
        print("FAIL:", failure)
    if not failures:
        print("deep tree smoke: ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
