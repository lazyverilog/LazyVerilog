#!/usr/bin/env python3
"""End-to-end check of implicit projects: a workspace folder with no
lazyverilog.toml is indexed anyway.

Drives a real `lazyverilog-lsp` over stdio against a throwaway tree:

    ws/rtl/top.sv     `include "defs.svh"; instantiates `sub` twice
    ws/rtl/sub.sv     declares `sub` with a parameter and ports (never opened)
    ws/inc/defs.svh   the header, in a directory no config names

With the folder sent as a workspace folder, the features that read the unopened
sub.sv must answer on the instances in top.sv: go-to-definition, hover,
AutoInst, named-port completion and parameter signature help, and the include
must resolve.  `lazyverilog.rescan`, sent many times, must keep at most one scan
worker per root.  With `implicitProject = "off"` none of it happens, as before
implicit projects existed.  A tree past the scan's file limit asks once, with
window/showMessageRequest, whether to index it anyway: "Index anyway" indexes it
(and a rescan does not ask again), a dismissed question indexes nothing.
A rename reaches files that appeared after the server started, whether or not
the client reports them (Neovim on Linux watches no files), and a batch of
events lists the folder again once, not once per file.
Either way nothing may be written into the tree:
shards go to the user cache, which this script points at a temporary directory.

    tools/implicit_project_smoke.py --binary build/lazyverilog-lsp
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I drops the script dir
from lsp_client import Client  # noqa: E402

TOP = ('`include "defs.svh"\n'
       'module top;\n'
       '  sub u_sub (/*AUTOINST*/);\n'
       '  sub #(.W(4)) u_p (.\n'
       '  );\n'
       '  wire [`WIDTH-1:0] w;\n'
       'endmodule\n')
SUB = ('module sub #(parameter int W = 8) (\n'
       '  input logic clk,\n'
       '  output logic dout\n'
       ');\nendmodule\n')
RESCANS = 20


def run(binary: str, ws: Path, mode: str | None, timeout: float) -> dict:
    """Open top.sv and ask each cross-file feature about `sub`."""
    top = ws / "rtl" / "top.sv"
    uri = top.as_uri()
    client = Client([str(Path(binary).resolve())], str(ws), capture_stderr=True)
    options = {"lazyverilog": {"implicitProject": mode}} if mode else None
    client.request("initialize", {
        "processId": os.getpid(),
        "rootUri": ws.as_uri(),
        "workspaceFolders": [{"uri": ws.as_uri(), "name": ws.name}],
        "initializationOptions": options,
        "capabilities": {"textDocument": {"publishDiagnostics": {}},
                         "workspace": {"workspaceFolders": True}},
    })
    client.notify("initialized", {})
    client.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "systemverilog", "version": 1, "text": TOP}})

    def at(line: int, character: int) -> dict:
        return {"textDocument": {"uri": uri}, "position": {"line": line, "character": character}}

    def reaches_sub() -> bool:
        _, msg = client.request("textDocument/definition", at(2, 3))
        result = msg.get("result") or []
        if isinstance(result, dict):
            result = [result]
        return any((r.get("uri") or r.get("targetUri") or "").endswith("/sub.sv") for r in result)

    # The folder is scanned on a background thread; poll until definition
    # answers or the deadline passes (the "off" run always waits it out).
    out = {"definition": False}
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if reaches_sub():
            out["definition"] = True
            break
        time.sleep(0.25)
    client.wait_quiet(1.0, cap=10.0)

    _, msg = client.request("textDocument/hover", at(2, 3))
    out["hover"] = str(((msg.get("result") or {}).get("contents") or {}).get("value", ""))
    _, msg = client.request("textDocument/codeAction", {
        "textDocument": {"uri": uri},
        "range": {"start": {"line": 2, "character": 4}, "end": {"line": 2, "character": 4}},
        "context": {"diagnostics": []}})
    out["autoinst"] = "".join(
        edit.get("newText", "")
        for action in msg.get("result") or [] if action.get("title", "").startswith("AutoInst")
        for edits in ((action.get("edit") or {}).get("changes") or {}).values()
        for edit in edits)
    _, msg = client.request("textDocument/completion", at(3, 21))
    result = msg.get("result") or {}
    items = result.get("items", []) if isinstance(result, dict) else result
    out["ports"] = sorted(item.get("label", "") for item in items if item.get("label", "").startswith("."))
    _, msg = client.request("textDocument/signatureHelp", at(3, 8))
    out["signature"] = " ".join(s.get("label", "") for s in (msg.get("result") or {}).get("signatures", []))

    if mode != "off":
        # Back to back, so most arrive while a scan is still running.
        for i in range(RESCANS):
            client.request("workspace/executeCommand",
                           {"command": "lazyverilog.rescan", "arguments": []})
            if i % 5 == 4:
                client.wait_quiet(0.5, cap=10.0)
        client.wait_quiet(1.0, cap=10.0)
        out["after_rescan"] = reaches_sub()

    with client.cv:
        published = [params for _, method, params in client.notifications
                     if method == "textDocument/publishDiagnostics" and params
                     and params.get("uri") == uri]
    # Only the latest publish for the file counts.
    out["messages"] = ([d.get("message", "") for d in published[-1].get("diagnostics", [])]
                       if published else [])

    client.request("shutdown", None, timeout=10)
    client.notify("exit", None)
    try:
        client.proc.wait(timeout=10)
    except Exception:
        client.proc.kill()
    client.stderr_thread.join(timeout=10)
    joined = re.findall(rb"joining (\d+) implicit scan workers", client.stderr_tail)
    out["workers"] = int(joined[-1]) if joined else None
    return out


PKG = ('package p;\n'
       '  class cfg_c;\n'
       '    int depth;\n'
       '  endclass\n'
       'endpackage\n')
BATCH = 300


def use(name: str) -> str:
    """A module that uses p::cfg_c::depth."""
    return f"module {name};\n  p::cfg_c c = new;\n  initial c.depth = 1;\nendmodule\n"


def run_new_files(binary: str, ws: Path) -> list[str]:
    """Rename `depth` after files came and went, reported by the client or not."""
    failures = []
    pkg = ws / "pkg.sv"
    pkg.write_text(PKG)
    (ws / "top.sv").write_text(use("top"))
    (ws / "user.sv").write_text('`include "late.svh"\n')
    (ws / "tmp").mkdir()
    (ws / "tmp" / "scratch.sv").write_text(use("scratch"))
    client = Client([str(Path(binary).resolve())], str(ws), capture_stderr=True)
    client.request("initialize", {
        "processId": os.getpid(), "rootUri": ws.as_uri(),
        "workspaceFolders": [{"uri": ws.as_uri(), "name": ws.name}], "capabilities": {}})
    client.notify("initialized", {})
    client.notify("textDocument/didOpen", {"textDocument": {
        "uri": pkg.as_uri(), "languageId": "systemverilog", "version": 1, "text": PKG}})

    def lists() -> int:
        with client.cv:
            return client.stderr_tail.count(b"] implicit project ")

    def events(paths, kind: int):
        client.notify("workspace/didChangeWatchedFiles",
                      {"changes": [{"uri": p.as_uri(), "type": kind} for p in paths]})

    def check(what: str, want: set[str]):
        _, msg = client.request("textDocument/rename", {
            "textDocument": {"uri": pkg.as_uri()}, "position": {"line": 2, "character": 9},
            "newName": "deep"})
        got = {uri.rsplit("/", 1)[1] for uri in ((msg.get("result") or {}).get("changes") or {})}
        if got != want:
            failures.append(f"rename, {what}: missed {sorted(want - got)[:5]}, "
                            f"extra {sorted(got - want)[:5]}, error {msg.get('error')}")

    # Right behind didOpen, so while the folder is listed for the first time.
    want = {"pkg.sv", "top.sv", "scratch.sv"}
    check("while the folder is listed", want)

    (ws / "quiet.sv").write_text(use("quiet"))
    want.add("quiet.sv")
    check("a new file no event reported", want)

    (ws / "late.svh").write_text(use("late"))
    want.add("late.svh")
    check("a header written after the file that includes it", want)

    (ws / "sub").mkdir()
    batch = [ws / "sub" / f"m{i}.sv" for i in range(BATCH)]
    for i, path in enumerate(batch):
        path.write_text(use(f"m{i}"))
    client.wait_quiet(0.5, cap=10.0)
    before = lists()
    events(batch, 1)
    deadline = time.monotonic() + 20
    while lists() == before and time.monotonic() < deadline:
        time.sleep(0.05)
    client.wait_quiet(0.5, cap=10.0)
    if lists() != before + 1:
        failures.append(f"{BATCH} created files: the project was set up {lists() - before} times "
                        "(want once)")
    want |= {path.name for path in batch}
    check(f"{BATCH} created files", want)

    # Tool output is no part of the project, however it is reported.
    (ws / "build").mkdir()
    (ws / "build" / "copy.sv").write_text(use("copy"))
    before = lists()
    events([ws / "build" / "copy.sv"], 1)
    check("a file in a skipped directory", want)
    if lists() != before:
        failures.append("a file created in a skipped directory set the project up again")

    # Whole directories come and go without an event for each file.
    shutil.rmtree(ws / "tmp")
    (ws / "top.sv").unlink()
    events([ws / "top.sv"], 3)
    want -= {"scratch.sv", "top.sv"}
    check("deleted files", want)

    client.request("shutdown", None, timeout=10)
    client.notify("exit", None)
    try:
        client.proc.wait(timeout=10)
    except Exception:
        client.proc.kill()
        failures.append("rename, new files: the server did not exit")
    return failures


LIMIT = 5000  # ImplicitScanLimits::max_source_files


def run_past_limit(binary: str, ws: Path, answer, timeout: float) -> dict:
    """Open top.sv in a tree past the file limit and answer the question with the title `answer`, or
    with `answer` itself when it is no string."""
    top = ws / "rtl" / "top.sv"
    uri = top.as_uri()
    client = Client([str(Path(binary).resolve())], str(ws), capture_stderr=True)
    asked = []

    def reply(params):
        asked.append(params)
        return {"title": answer} if isinstance(answer, str) else answer

    client.request_answers["window/showMessageRequest"] = reply
    client.request("initialize", {
        "processId": os.getpid(),
        "rootUri": ws.as_uri(),
        "workspaceFolders": [{"uri": ws.as_uri(), "name": ws.name}],
        "capabilities": {"workspace": {"workspaceFolders": True}},
    })
    client.notify("initialized", {})
    client.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "systemverilog", "version": 1, "text": TOP}})

    def reaches_sub() -> bool:
        _, msg = client.request("textDocument/definition", {
            "textDocument": {"uri": uri}, "position": {"line": 2, "character": 3}})
        result = msg.get("result") or []
        if isinstance(result, dict):
            result = [result]
        return any((r.get("uri") or r.get("targetUri") or "").endswith("/sub.sv") for r in result)

    out = {"definition": False}
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if reaches_sub():
            out["definition"] = True
            break
        # A "no" is settled once the question was answered and the scan done.
        if asked and not isinstance(answer, str):
            client.wait_quiet(1.0, cap=10.0)
            out["definition"] = reaches_sub()
            break
        time.sleep(0.25)
    client.request("workspace/executeCommand", {"command": "lazyverilog.rescan", "arguments": []})
    client.wait_quiet(1.0, cap=30.0)
    out["after_rescan"] = reaches_sub()
    out["asked"] = asked
    with client.cv:
        out["warnings"] = [params.get("message", "") for _, method, params in client.notifications
                           if method == "window/showMessage" and params]
    client.request("shutdown", None, timeout=10)
    client.notify("exit", None)
    try:
        client.proc.wait(timeout=10)
    except Exception:
        client.proc.kill()
    return out


def rename_before_answer(binary: str, ws: Path, timeout: float) -> list[str]:
    """Rename in a folder past the limit while the question about it is open."""
    top = ws / "rtl" / "top.sv"
    client = Client([str(Path(binary).resolve())], str(ws), capture_stderr=True)
    held = []  # the answer, not sent
    send = client.send
    client.send = lambda obj: held.append(obj) if obj.get("result") == "hold" else send(obj)
    client.request_answers["window/showMessageRequest"] = lambda _: "hold"
    client.request("initialize", {
        "processId": os.getpid(), "rootUri": ws.as_uri(),
        "workspaceFolders": [{"uri": ws.as_uri(), "name": ws.name}], "capabilities": {}})
    client.notify("initialized", {})
    client.notify("textDocument/didOpen", {"textDocument": {
        "uri": top.as_uri(), "languageId": "systemverilog", "version": 1, "text": TOP}})

    def rename() -> dict:
        return client.request("textDocument/rename", {
            "textDocument": {"uri": top.as_uri()}, "position": {"line": 5, "character": 20},
            "newName": "wide"}, timeout=timeout)[1]

    failures = []
    refused = rename().get("error") or {}
    if "still to be answered" not in refused.get("message", ""):
        failures.append(f"rename before the question is answered: {refused or 'not refused'}")
    if not held:
        failures.append("rename before the question is answered: nothing was asked")
    else:
        send({**held[0], "result": {"title": "Index anyway"}})
        # The scan worker looks for the answer a few times a second.
        deadline = time.monotonic() + timeout
        while "result" not in (after := rename()) and time.monotonic() < deadline:
            time.sleep(0.1)
        if "result" not in after:
            failures.append(f"rename after the question is answered: {after}")
    client.request("shutdown", None, timeout=10)
    client.notify("exit", None)
    try:
        client.proc.wait(timeout=10)
    except Exception:
        client.proc.kill()
    return failures


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--binary", required=True)
    ap.add_argument("--timeout", type=float, default=30.0)
    args = ap.parse_args()

    tmp = Path(tempfile.mkdtemp(prefix="lazyverilog-implicit-smoke-")).resolve()
    try:
        ws = tmp / "ws"
        (ws / "rtl").mkdir(parents=True)
        (ws / "inc").mkdir()
        (ws / "rtl" / "top.sv").write_text(TOP)
        (ws / "rtl" / "sub.sv").write_text(SUB)
        (ws / "inc" / "defs.svh").write_text("`define WIDTH 8\n")
        cache = tmp / "cache"
        cache.mkdir()
        # Keep the shards out of the real user cache on every platform.
        os.environ["LOCALAPPDATA"] = str(cache)
        os.environ["XDG_CACHE_HOME"] = str(cache)
        if sys.platform == "darwin":
            os.environ["HOME"] = str(cache)  # user cache: $HOME/Library/Caches

        failures = []
        auto = run(args.binary, ws, None, args.timeout)
        if not auto["definition"]:
            failures.append("auto: definition of `sub` did not reach the unopened sub.sv")
        if "dout" not in auto["hover"]:
            failures.append(f"auto: hover on `sub` does not list its ports: {auto['hover']!r}")
        if ".dout(dout)" not in auto["autoinst"]:
            failures.append(f"auto: AutoInst did not expand `sub`'s ports: {auto['autoinst']!r}")
        if auto["ports"] != [".clk", ".dout"]:
            failures.append(f"auto: named-port completion gave {auto['ports']}")
        if "parameter int W" not in auto["signature"]:
            failures.append(f"auto: parameter signature help gave {auto['signature']!r}")
        if any("defs.svh" in m for m in auto["messages"]):
            failures.append(f"auto: the include did not resolve: {auto['messages']}")
        if not auto["after_rescan"]:
            failures.append("auto: definition stopped reaching sub.sv after rescans")
        if auto["workers"] is None or auto["workers"] > 1:
            failures.append(f"auto: {RESCANS} rescans of one root left {auto['workers']} "
                            "scan workers at shutdown (want at most 1)")

        off = run(args.binary, ws, "off", 3.0)
        if off["definition"]:
            failures.append("off: definition reached sub.sv with implicit projects off")
        if off["hover"] or off["autoinst"] or off["ports"]:
            failures.append(f"off: sub.sv answered with implicit projects off: {off}")
        if not any("defs.svh" in m for m in off["messages"]):
            failures.append(f"off: expected an unresolved-include diagnostic, got {off['messages']}")

        grown = tmp / "grown"
        grown.mkdir()
        failures += run_new_files(args.binary, grown)

        big = tmp / "big"
        (big / "rtl").mkdir(parents=True)
        (big / "gen").mkdir()
        (big / "rtl" / "top.sv").write_text(TOP)
        (big / "rtl" / "sub.sv").write_text(SUB)
        for i in range(LIMIT):
            (big / "gen" / f"g{i}.sv").write_text("")
        failures += rename_before_answer(args.binary, big, args.timeout)
        yes = run_past_limit(args.binary, big, "Index anyway", args.timeout)
        if len(yes["asked"]) != 1:
            failures.append(f"past the limit: asked {len(yes['asked'])} times (want once, "
                            "and not again on rescan)")
        elif [a.get("title") for a in yes["asked"][0].get("actions", [])] != ["Index anyway", "Skip"]:
            failures.append(f"past the limit: unexpected question {yes['asked'][0]}")
        if not yes["definition"] or not yes["after_rescan"]:
            failures.append(f"past the limit, answered Index anyway: definition did not reach sub.sv "
                            f"({yes['definition']}, after rescan {yes['after_rescan']})")
        dismissed = run_past_limit(args.binary, big, None, args.timeout)
        if len(dismissed["asked"]) != 1:
            failures.append(f"past the limit, dismissed: asked {len(dismissed['asked'])} times "
                            "(want once, and not again on rescan)")
        if dismissed["definition"] or dismissed["after_rescan"]:
            failures.append("past the limit, dismissed: the tree was indexed anyway")
        if dismissed["warnings"]:
            failures.append(f"past the limit, dismissed: warned after the question: {dismissed['warnings']}")

        # A reply that cannot be read counts as a client that cannot ask.
        for answer in ({"title": {"not": "a string"}}, 5):
            unread = run_past_limit(args.binary, big, answer, args.timeout)
            if unread["definition"] or unread["after_rescan"]:
                failures.append(f"past the limit, reply {answer}: the tree was indexed anyway")
            if not any("too large to index" in w for w in unread["warnings"]):
                failures.append(f"past the limit, reply {answer}: no warning; the server still waits "
                                f"for the answer: {unread['warnings']}")

        written = [str(p) for p in ws.rglob(".cache")]
        if written:
            failures.append(f"the server wrote into the tree: {written}")
        if not any(cache.rglob("root.txt")):
            failures.append("auto: no implicit shard directory in the user cache")

        for failure in failures:
            print("FAIL:", failure)
        if not failures:
            print("implicit project smoke: ok")
        return 1 if failures else 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
