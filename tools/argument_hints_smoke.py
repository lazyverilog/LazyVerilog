#!/usr/bin/env python3
"""Drive textDocument/inlayHint over stdio on class code.

    tools/argument_hints_smoke.py --binary build/lazyverilog-lsp

Opens tests/fixtures/argument_hints/tb.sv, whose hints are written in place as
`«name:»`, against the closed library of the signature help fixture.  Checks
the hints as opened, while a call is being typed, after it is finished, and with
each `[inlay_hint]` key off.
"""
from __future__ import annotations

import argparse
import atexit
import pathlib
import re
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # -I drops the script dir
from lsp_client import Client  # noqa: E402

FIXTURES = pathlib.Path(__file__).resolve().parent.parent / "tests" / "fixtures"
HINT = re.compile("«.*?»")


def drawn(text, hints):
    """`text` with each hint written where the editor shows it."""
    lines = text.split("\n")
    for hint in sorted(hints, key=lambda h: h["position"]["character"], reverse=True):
        at, line = hint["position"], lines[hint["position"]["line"]].encode("utf-16-le")
        cut = at["character"] * 2
        lines[at["line"]] = (line[:cut] + f"«{hint['label']}»".encode("utf-16-le") + line[cut:]
                             ).decode("utf-16-le")
    return "\n".join(lines)


class Session:
    def __init__(self, binary, options):
        self.tmp = tempfile.TemporaryDirectory(prefix="lv-arghints-", ignore_cleanup_errors=True)
        root = pathlib.Path(self.tmp.name).resolve()
        (root / "lazyverilog.toml").write_text(
            '[design]\nvcode = "project.f"\n[inlay_hint]\n' + options, encoding="utf-8")
        library = (FIXTURES / "signature_help" / "lib_pkg.sv").as_posix()
        (root / "project.f").write_text(library + "\n", encoding="utf-8")
        self.uri, self.version = (root / "tb.sv").as_uri(), 0
        self.client = Client([str(pathlib.Path(binary).resolve())], str(root), capture_stderr=True)
        atexit.register(self.client.proc.kill)  # a failed check exits at once
        self.client.request("initialize", {
            "processId": None, "rootUri": root.as_uri(), "capabilities": {}})
        self.client.notify("initialized", {})

    def show(self, text):
        """Sends `text` and returns it with the hints drawn in."""
        self.version += 1
        if self.version == 1:
            self.client.notify("textDocument/didOpen", {"textDocument": {
                "uri": self.uri, "languageId": "systemverilog", "version": 1, "text": text}})
        else:
            self.client.notify("textDocument/didChange", {
                "textDocument": {"uri": self.uri, "version": self.version},
                "contentChanges": [{"text": text}]})
        _, reply = self.client.request("textDocument/inlayHint", {
            "textDocument": {"uri": self.uri},
            "range": {"start": {"line": 0, "character": 0},
                      "end": {"line": text.count("\n"), "character": 0}}})
        if "error" in reply:
            raise RuntimeError(reply["error"])
        return drawn(text, reply.get("result") or [])

    def expect(self, expected, what, timeout=60.0):
        """The library is indexed in the background, so an answer may come late."""
        text, deadline = HINT.sub("", expected), time.monotonic() + timeout
        while (got := self.show(text)) != expected:
            if time.monotonic() > deadline:
                sys.exit(f"{what}: expected\n{expected}\ngot\n{got}")
            time.sleep(0.25)
        print("ok", what)

    def close(self):
        self.client.request("shutdown", {})
        self.client.notify("exit", {})
        if self.client.proc.wait(timeout=30) != 0:
            sys.exit("server did not exit cleanly")
        self.tmp.cleanup()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--binary", required=True)
    args = ap.parse_args()
    expected = (FIXTURES / "argument_hints" / "tb.sv").read_text(encoding="utf-8")
    plain = HINT.sub("", expected)
    call = "req = new(«id:»1, «kind:»2);"

    session = Session(args.binary, "")
    session.expect(expected, "as opened")
    session.expect(expected.replace("\n", "\r\n"), "CRLF")
    for typed in ("req = new(", "req = new(1", "req = new(1, "):
        session.expect(expected.replace(call, typed), f"typing `{typed}`")
    session.expect(expected.replace(call, "req = new(«id:»7, «kind:»8);"), "typed")
    session.close()

    for options in ("argument_names = false\n", "enable = false\n"):
        session = Session(args.binary, options)
        for _ in range(8):  # long enough for the library to be there
            if session.show(plain) != plain:
                sys.exit(f"hints shown with {options.strip()}")
            time.sleep(0.25)
        print("ok", options.strip())
        session.close()


if __name__ == "__main__":
    main()
