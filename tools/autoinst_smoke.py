#!/usr/bin/env python3
"""End-to-end check of AutoInst through the server: `[autoinst]` read from the
project's lazyverilog.toml, the code action, and the command that says why a
positional list was refused.

    tools/autoinst_smoke.py --binary build/lazyverilog-lsp
"""
from __future__ import annotations

import argparse
import os
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I drops the script dir
from lsp_client import Client  # noqa: E402

TOP = ("module top;\n"
       "  sub u_sub (.b(x));\n"
       "  cond u_cond ();\n"
       "endmodule\n")
SUB = "module sub (b, a);\n  input a;\n  input b;\nendmodule\n"
COND = "module cond (input a\n`ifdef DFT\n  , input scan\n`endif\n);\nendmodule\n"
# By name, in the order the body declares them.
NAMED = "  sub u_sub(\n    .a(a),\n    .b(x)\n  );\n"
POSITIONAL = "sub u_sub(\n    x,\n    a\n  );"


def autoinst(client: Client, top: Path, line: int) -> dict | None:
    _, msg = client.request("textDocument/codeAction", {
        "textDocument": {"uri": top.as_uri()},
        "range": {"start": {"line": line, "character": 6}, "end": {"line": line, "character": 6}},
        "context": {"diagnostics": []}}, timeout=10)
    found = [a for a in msg.get("result") or [] if a["title"].startswith("AutoInst")]
    return found[0] if found else None


def new_text(action: dict | None) -> str | None:
    changes = ((action or {}).get("edit") or {}).get("changes") or {}
    return next((edits[0]["newText"] for edits in changes.values()), None)


def check(binary: str, root: Path, toml: str, positional: bool, timeout: float) -> list[str]:
    root.mkdir(parents=True)
    (root / "lazyverilog.toml").write_text(f'[design]\nvcode = "files.f"\n{toml}')
    (root / "files.f").write_text("top.sv\nsub.sv\ncond.sv\n")
    for name, text in (("top.sv", TOP), ("sub.sv", SUB), ("cond.sv", COND)):
        (root / name).write_text(text)
    top = root / "top.sv"
    failures = []
    client = Client([str(Path(binary).resolve())], str(root), capture_stderr=True)
    try:
        _, msg = client.request("initialize", {
            "processId": os.getpid(), "rootUri": root.as_uri(), "capabilities": {}})
        commands = msg["result"]["capabilities"]["executeCommandProvider"]["commands"]
        if "lazyverilog.autoinstRefused" not in commands:
            failures.append("lazyverilog.autoinstRefused is not advertised")
        client.notify("initialized", {})
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": top.as_uri(), "languageId": "systemverilog", "version": 1, "text": TOP}})

        deadline = time.monotonic() + timeout  # until sub.sv and cond.sv are indexed
        while True:
            sub, cond = autoinst(client, top, 1), autoinst(client, top, 2)
            if (sub and cond) or time.monotonic() > deadline:
                break
            time.sleep(0.2)
        want = POSITIONAL if positional else NAMED
        if new_text(sub) != want:
            failures.append(f"{root.name}: sub expanded to {new_text(sub)!r}, want {want!r}")
        if not positional:
            if not new_text(cond):
                failures.append(f"{root.name}: cond not expanded by name: {cond}")
            return failures

        command = (cond or {}).get("command")
        if (cond or {}).get("edit") or not command or "`ifdef (cond.sv)" not in cond["title"]:
            return failures + [f"{root.name}: cond not refused with its reason: {cond}"]
        client.request("workspace/executeCommand", {
            "command": command["command"], "arguments": command["arguments"]}, timeout=10)
        # Without its argument there is nothing to show, and it must still answer.
        client.request("workspace/executeCommand", {"command": command["command"]}, timeout=10)
        shown = [p["message"] for _, method, p in client.notifications
                 if method == "window/showMessage" and "AutoInst" in p["message"]]
        if len(shown) != 1 or cond["title"] not in shown[0]:
            failures.append(f"{root.name}: the reason was not shown once: {shown}")
    finally:
        try:
            client.request("shutdown", None, timeout=10)
            client.notify("exit", None)
            client.proc.wait(timeout=10)
        except Exception:
            client.proc.kill()
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True)
    parser.add_argument("--timeout", type=float, default=30)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="lazyverilog-autoinst-") as tmp:
        base = Path(tmp).resolve()
        failures = check(args.binary, base / "default", "", False, args.timeout)
        failures += check(args.binary, base / "positional",
                          "[autoinst]\nuse_named_arguments = false\n", True, args.timeout)
    for failure in failures:
        print("FAIL:", failure, file=sys.stderr)
    if not failures:
        print("autoinst-smoke: ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
