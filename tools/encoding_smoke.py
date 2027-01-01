#!/usr/bin/env python3
"""What the server writes is UTF-8, whatever the encoding of the source it quotes.

    tools/encoding_smoke.py --binary build/lazyverilog-lsp

A package in EUC-KR is a closed file of the project; hover, signature help and the
diagnostics of the buffer that uses it quote its bytes.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # -I drops the script dir
from lsp_client import Client  # noqa: E402

WORD = "\ud55c\uae00".encode("euc-kr")
PACKAGE = (b"package p;\n"
           b"  /* " + WORD + b"*/\n"
           b'  parameter string S = "' + WORD + b'"; // ' + WORD + b"\n"
           b'  function automatic int f(string a = "' + WORD + b'"); return 0; endfunction\n'
           b'  `define M "' + WORD + b'"\n'
           b"endpackage\n")
TOP = "module m;\n  import p::*;\n  string x = S;\n  int y = f();\n  string z = `M;\nendmodule\n"
# method, line, character, what the answer has
PROBES = [("textDocument/hover", 2, 13, 'string = "'),
          ("textDocument/hover", 3, 10, "function int f(string a"),
          ("textDocument/hover", 4, 15, "**M**"),
          ("textDocument/signatureHelp", 3, 12, "function int f(string a")]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp).resolve()
        (root / "p.sv").write_bytes(PACKAGE)
        (root / "top.sv").write_text(TOP, encoding="utf-8")
        (root / "files.f").write_text("p.sv\ntop.sv\n", encoding="utf-8")
        (root / "lazyverilog.toml").write_text('[design]\nvcode = "files.f"\n', encoding="utf-8")

        client = Client([str(pathlib.Path(args.binary).resolve())], str(root), capture_stderr=True)
        client.request("initialize", {"processId": None, "rootUri": root.as_uri(),
                                      "capabilities": {}})
        client.notify("initialized", {})
        uri = (root / "top.sv").as_uri()
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "systemverilog", "version": 1, "text": TOP}})
        failures = []
        for method, line, character, wanted in PROBES:
            # The package is indexed in the background.  A message that is not UTF-8 ends
            # the client's reader, and with it the wait.
            deadline = time.monotonic() + 30
            while True:
                _, reply = client.request(method, {
                    "textDocument": {"uri": uri},
                    "position": {"line": line, "character": character}}, timeout=10)
                answer = json.dumps(reply.get("result"), ensure_ascii=False).replace('\\"', '"')
                if wanted in answer or time.monotonic() > deadline:
                    break
                time.sleep(0.1)
            if wanted not in answer:
                failures.append(f"{method} at {line}:{character}: {answer}")
            if "return 0" in answer:
                failures.append(f"{method} at {line}:{character} goes past the string: {answer}")
        client.request("shutdown", {})
        client.notify("exit", {})
        client.proc.wait(timeout=30)
    if failures:
        sys.exit("\n".join(failures))
    print(f"{len(PROBES)} answers as expected")


if __name__ == "__main__":
    main()
