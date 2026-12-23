#!/usr/bin/env python3
"""End-to-end check of `lazyverilog.diagram` through the server: the picture
follows unsaved edits, modules come from the project's index, a broken buffer
still draws, a file without modules says so, and no answer is of older text.

    tools/diagram_smoke.py --binary build/lazyverilog-lsp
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

TOP = ("module top (input clk, input [7:0] a, output [7:0] y);\n"
       "  wire [7:0] n;\n"
       "  sub u_one (.ck(clk), .d(a), .q(n));\n"
       "  sub u_two (.ck(clk), .d(n), .q(y));\n"
       "endmodule\n")
SUB = ("module sub (input ck, input [7:0] d, output reg [7:0] q);\n"
       "  always @(posedge ck) q <= d;\nendmodule\n")


def diagram(client: Client, uri: str, width: int = 120, full: int = 0, timeout: float = 30) -> dict:
    """The picture, asking again while the server says the text is being parsed."""
    end = time.monotonic() + timeout
    while True:
        _, msg = client.request("workspace/executeCommand", {
            "command": "lazyverilog.diagram", "arguments": [uri, width, full]}, timeout=timeout)
        result = msg.get("result") or {}
        if not result.get("pending") or time.monotonic() > end:
            return result
        time.sleep(0.05)


def check(binary: str, root: Path, timeout: float) -> list[str]:
    (root / "lazyverilog.toml").write_text('[design]\nvcode = "files.f"\n')
    (root / "files.f").write_text("top.sv\nsub.sv\n")
    (root / "top.sv").write_text(TOP)
    (root / "sub.sv").write_text(SUB)
    uri = (root / "top.sv").as_uri()
    failures: list[str] = []

    def expect(what: str, picture: dict, *texts: str, absent: tuple[str, ...] = ()) -> None:
        text = "\n".join(picture.get("lines", []))
        missing = [t for t in texts if t not in text] + [f"no {t}" for t in absent if t in text]
        if missing:
            failures.append(f"{what}: expected {missing} in\n{text or picture}")

    client = Client([str(Path(binary).resolve())], str(root), capture_stderr=True)
    try:
        _, msg = client.request("initialize", {
            "processId": os.getpid(), "rootUri": root.as_uri(), "capabilities": {}})
        if "lazyverilog.diagram" not in msg["result"]["capabilities"]["executeCommandProvider"]["commands"]:
            failures.append("lazyverilog.diagram is not advertised")
        client.notify("initialized", {})

        def change(text: str, version: int) -> None:
            client.notify("textDocument/didChange", {
                "textDocument": {"uri": uri, "version": version}, "contentChanges": [{"text": text}]})

        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "systemverilog", "version": 1, "text": TOP}})
        end = time.monotonic() + timeout
        while True:  # until sub.sv is indexed
            picture = diagram(client, uri)
            if "module not found" not in "\n".join(picture.get("lines", [])) or time.monotonic() > end:
                break
            time.sleep(0.1)
        expect("the project", picture, "module top", "u_one : sub", "clock, rising edge -> u_one, u_two",
               "=== n[7:0] ==", "<== n[7:0] ==", "===> y[7:0]")
        blocks = {b["name"]: b for b in picture.get("blocks", [])}
        if blocks.get("u_two", {}).get("line") != 4 or not blocks["u_two"].get("defUri", "").endswith("sub.sv"):
            failures.append(f"wrong places: {blocks.get('u_two')}")
        if picture != diagram(client, uri):
            failures.append("asked twice, two pictures")

        # Every edit is asked about at once: an answer shows that edit or none.
        for i in range(20):
            change(TOP.replace("u_two", f"u_new{i}"), 2 + i)
            expect(f"edit {i}", diagram(client, uri), f"u_new{i} : sub", absent=("u_two",))

        change(TOP.replace(".d(n), .q(y));", ".d(n), .q("), 30)
        expect("broken code", diagram(client, uri), "u_one : sub", "syntax error at line")
        change("// nothing yet\n", 31)
        expect("no module", diagram(client, uri), "No module, interface or program")
        change("", 32)
        expect("empty", diagram(client, uri), "No module, interface or program")

        _, msg = client.request("workspace/executeCommand", {
            "command": "lazyverilog.diagram", "arguments": [(root / "other.sv").as_uri(), 120, 0]})
        if msg.get("result") is not None or "error" in msg:
            failures.append(f"a file that is not open: {msg}")
        _, msg = client.request("workspace/executeCommand", {"command": "lazyverilog.diagram"})
        if msg.get("result") is not None or "error" in msg:
            failures.append(f"no arguments: {msg}")

        # A large module: the server goes on answering, and quickly shows it.
        many = "".join(f"  wire [7:0] n{i};\n  sub u{i} (clk, n{max(i - 1, 0)}, n{i});\n" for i in range(3000))
        change(f"module top (input clk);\n{many}endmodule\n", 33)
        expect("large", diagram(client, uri, timeout=60), "more blocks are not drawn")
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
    with tempfile.TemporaryDirectory(prefix="lazyverilog-diagram-") as tmp:
        failures = check(args.binary, Path(tmp).resolve(), args.timeout)
    for failure in failures:
        print(f"FAIL {failure}", file=sys.stderr)
    print("diagram smoke:", "FAILED" if failures else "ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
