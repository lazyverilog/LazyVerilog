#!/usr/bin/env python3
"""What is wrong with a lazyverilog.toml is said however the server comes to read it.

    tools/config_report_smoke.py --binary build/lazyverilog-lsp

A project found by opening a file, a toml broken and mended while the server
runs, and two projects at once: each toml carries its own diagnostic, and it goes
when the toml is right again.  Also that `:Lint` tells a problem once where slang
reports it once per macro expansion, as the published diagnostics do.
"""
from __future__ import annotations

import argparse
import atexit
import json
import pathlib
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # -I drops the script dir
from lsp_client import Client  # noqa: E402

GOOD = "[format]\nindent_size = 2\n"
BROKEN = '[format]\nindent_size = "two"\n'


class Session:
    def __init__(self, binary, root):
        self.client = Client([str(pathlib.Path(binary).resolve())], str(root), capture_stderr=True)
        atexit.register(self.client.proc.kill)  # a failed check exits at once
        self.client.request("initialize", {
            "processId": None, "rootUri": root.as_uri(), "capabilities": {}})
        self.client.notify("initialized", {})

    def open(self, path):
        self.client.notify("textDocument/didOpen", {"textDocument": {
            "uri": path.as_uri(), "languageId": "systemverilog", "version": 1,
            "text": path.read_text(encoding="utf-8")}})

    def write(self, path, text):
        path.write_text(text, encoding="utf-8")
        self.client.notify("workspace/didChangeWatchedFiles",
                           {"changes": [{"uri": path.as_uri(), "type": 2}]})

    def problems(self, path):
        """The messages last published for `path`; None when it never was."""
        with self.client.cv:
            last = [params for _, method, params in self.client.notifications
                    if method == "textDocument/publishDiagnostics"
                    and params["uri"] == path.as_uri()]
        return [d["message"] for d in last[-1]["diagnostics"]] if last else None

    def expect(self, what, paths, wanted, timeout=60.0):
        """Waits until each path has as many problems as `wanted` says."""
        deadline = time.monotonic() + timeout
        while (got := [len(self.problems(p) or []) for p in paths]) != wanted:
            if time.monotonic() > deadline:
                sys.exit(f"{what}: expected {wanted} problems, got {got}")
            time.sleep(0.05)

    def warnings(self):
        """How often the user was shown a message."""
        with self.client.cv:
            return sum(method == "window/showMessage"
                       for _, method, _ in self.client.notifications)


def project(root, toml):
    root.mkdir(parents=True)
    (root / "lazyverilog.toml").write_text(toml, encoding="utf-8")
    (root / "top.sv").write_text("module top;\nendmodule\n", encoding="utf-8")
    return root / "lazyverilog.toml", root / "top.sv"


def check_tomls(binary, root):
    first, first_sv = project(root / "first", BROKEN)
    second, second_sv = project(root / "second", BROKEN)
    session = Session(binary, root)

    session.open(first_sv)
    session.expect("found by opening a file", [first, second], [1, 0])
    session.open(second_sv)
    session.expect("a second project", [first, second], [1, 1])
    if (shown := session.warnings()) != 2:
        sys.exit(f"each toml is to be shown once, was shown {shown} times")

    session.write(first, GOOD)
    session.expect("one mended", [first, second], [0, 1])
    session.write(first, BROKEN)
    session.expect("broken while the server runs", [first, second], [1, 1])


def check_lint(binary, root):
    toml, source = project(root / "macro", "")
    source.write_text("`define TWICE(x) x x\nmodule top;\n  initial begin\n"
                      "    `TWICE(a = ;)\n  end\nendmodule\n", encoding="utf-8")
    session = Session(binary, root)
    session.open(source)
    session.expect("published", [source], [1])
    _, reply = session.client.request("workspace/executeCommand", {
        "command": "lazyverilog.lint", "arguments": [source.as_uri()]})
    if len(reply.get("result") or []) != 1:
        sys.exit(f":Lint is to tell the problem once: {json.dumps(reply)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True)
    binary = parser.parse_args().binary
    with tempfile.TemporaryDirectory(prefix="lv-config-report-",
                                     ignore_cleanup_errors=True) as tmp:
        root = pathlib.Path(tmp).resolve()
        check_tomls(binary, root)
        check_lint(binary, root)
    print("config report smoke passed")


if __name__ == "__main__":
    main()
