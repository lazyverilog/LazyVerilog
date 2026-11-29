#!/usr/bin/env python3
"""End-to-end check of `include completion's directory listings through the
server's own wiring (#214); the in-process tests call the cache directly.

  a file created on disk is not listed until the client says so -- a
      didChangeWatchedFiles create, a didSave, or a config reload -- and a
      watcher delete drops it again.  initialize advertises didSave for this.

    tools/include_completion_smoke.py --binary build/lazyverilog-lsp
"""
from __future__ import annotations

import argparse
import os
import shutil
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I drops the script dir
from lsp_client import Client  # noqa: E402

TOP = '`include "\nmodule top;\nendmodule\n'
CREATED, CHANGED, DELETED = 1, 2, 3


def run(binary: str, root: Path) -> list[str]:
    rtl = root / "rtl"
    top = rtl / "top.sv"
    client = Client([str(Path(binary).resolve())], str(root), capture_stderr=True)
    errors = []

    def labels() -> set[str]:
        _, reply = client.request("textDocument/completion", {
            "textDocument": {"uri": top.as_uri()},
            "position": {"line": 0, "character": len('`include "')}})
        result = reply.get("result") or {}
        items = result.get("items", []) if isinstance(result, dict) else result
        return {item.get("label") for item in items}

    def expect(name: str, present: bool, what: str) -> None:
        # Notifications and requests are handled apart: give the event a moment.
        deadline = time.monotonic() + 10
        while (name in labels()) != present and time.monotonic() < deadline:
            time.sleep(0.1)
        if (name in labels()) != present:
            errors.append(f"{what}: {name} {'missing' if present else 'still offered'}")

    def watched(path: Path, kind: int) -> None:
        client.notify("workspace/didChangeWatchedFiles",
                      {"changes": [{"uri": path.as_uri(), "type": kind}]})

    try:
        _, init = client.request("initialize", {"processId": os.getpid(),
                                                "rootUri": root.as_uri(),
                                                "capabilities": {}})
        sync = init.get("result", {}).get("capabilities", {}).get("textDocumentSync", {})
        if not isinstance(sync, dict) or "save" not in sync:
            errors.append(f"initialize does not advertise didSave: {sync}")
        client.notify("initialized", {})
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": top.as_uri(), "languageId": "systemverilog", "version": 1, "text": TOP}})
        expect("old.svh", True, "first listing")

        (rtl / "new.svh").write_text("")
        if "new.svh" in labels():
            errors.append("the listing is not cached: new.svh seen with no event")
        watched(rtl / "new.svh", CREATED)
        expect("new.svh", True, "watcher create")

        (rtl / "old.svh").unlink()
        watched(rtl / "old.svh", DELETED)
        expect("old.svh", False, "watcher delete")

        (rtl / "saved.svh").write_text("")
        client.notify("textDocument/didSave", {"textDocument": {"uri": (rtl / "saved.svh").as_uri()}})
        expect("saved.svh", True, "didSave of a file the listing lacks")

        (rtl / "later.svh").write_text("")
        watched(root / "lazyverilog.toml", CHANGED)
        expect("later.svh", True, "config reload")
    finally:
        try:
            client.request("shutdown", None, timeout=10)
            client.notify("exit", None)
            client.proc.wait(timeout=10)
        except Exception:
            client.proc.kill()
    return errors


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--binary", required=True)
    args = ap.parse_args()
    root = Path(tempfile.mkdtemp(prefix="lazyverilog-include-smoke-")).resolve()
    try:
        (root / "rtl").mkdir()
        (root / "rtl" / "top.sv").write_text(TOP)
        (root / "rtl" / "old.svh").write_text("")
        (root / "lazyverilog.toml").write_text("[design]\n")
        errors = run(args.binary, root)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    for error in errors:
        print("FAIL:", error)
    print("include-completion-smoke:", "FAIL" if errors else "ok")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
