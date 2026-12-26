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
Either way nothing may be written into the tree:
shards go to the user cache, which this script points at a temporary directory.

Nothing here waits for a time to pass: each step waits for what the server does
or logs next, so a slow machine only makes the run longer.

    tools/implicit_project_smoke.py --binary build/lazyverilog-lsp
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I drops the script dir
from lsp_client import Client, poll  # noqa: E402

TOP = ('`include "defs.svh"\n'
       'module top;\n'
       '  sub u_sub (/*AUTOINST*/);\n'
       '  sub #(.W(4)) u_p (.\n'
       '  );\n'
       '  wire [`WIDTH-1:0] w;\n'
       + "".join(f"  late{i} u_late{i} ();\n" for i in range(4)) +
       'endmodule\n')
LATE = 6  # the line of late0; the lateN are written once the server runs
SUB = ('module sub #(parameter int W = 8) (\n'
       '  input logic clk,\n'
       '  output logic dout\n'
       ');\nendmodule\n')
RESCANS = 5  # in a row, for each lateN


class Session:
    """A server on `ws` with top.sv open."""

    def __init__(self, binary: str, ws: Path, timeout: float, mode: str | None = None):
        self.ws, self.timeout = ws, timeout
        self.uri = (ws / "rtl" / "top.sv").as_uri()
        self.client = Client([str(Path(binary).resolve())], str(ws), capture_stderr=True)
        self.mode = mode

    def start(self):
        self.client.request("initialize", {
            "processId": os.getpid(),
            "rootUri": self.ws.as_uri(),
            "workspaceFolders": [{"uri": self.ws.as_uri(), "name": self.ws.name}],
            "initializationOptions":
                {"lazyverilog": {"implicitProject": self.mode}} if self.mode else None,
            "capabilities": {"textDocument": {"publishDiagnostics": {}},
                             "workspace": {"workspaceFolders": True}},
        })
        self.client.notify("initialized", {})
        self.client.notify("textDocument/didOpen", {"textDocument": {
            "uri": self.uri, "languageId": "systemverilog", "version": 1, "text": TOP}})

    def until(self, ask):
        return poll(ask, self.timeout)

    def at(self, line: int, character: int) -> dict:
        return {"textDocument": {"uri": self.uri},
                "position": {"line": line, "character": character}}

    def reaches(self, module: str, line: int) -> bool:
        """Whether definition on the module named at `line` finds its file."""
        _, msg = self.client.request("textDocument/definition", self.at(line, 3))
        result = msg.get("result") or []
        if isinstance(result, dict):
            result = [result]
        return any((r.get("uri") or r.get("targetUri") or "").endswith(f"/{module}.sv")
                   for r in result)

    def reaches_sub(self) -> bool:
        return self.reaches("sub", 2)

    def rescan(self):
        self.client.request("workspace/executeCommand",
                            {"command": "lazyverilog.rescan", "arguments": []})

    def rescan_finds(self, i: int, times: int = 1) -> bool:
        """`times` rescans in a row, most of them while one runs, until one that
        saw the new file late<i>.sv is in effect and sub.sv is there still.  The
        index is made anew for each, so both are away for a moment."""
        (self.ws / "rtl" / f"late{i}.sv").write_text(f"module late{i};\nendmodule\n")
        for _ in range(times):
            self.rescan()
        return bool(self.until(lambda: self.reaches(f"late{i}", LATE + i) and self.reaches_sub()))

    def logged(self, text: str, times: int) -> bool:
        """Until the server's log has `text` that often."""
        def found() -> bool:
            with self.client.cv:
                return self.client.stderr_tail.count(text.encode()) >= times
        return bool(self.until(found))

    def received(self, method: str) -> list[dict]:
        with self.client.cv:
            return [params for _, name, params in self.client.notifications
                    if name == method and params]

    def stop(self):
        # Everything the server sent before its answer to this is read then.
        self.client.request("shutdown", None)
        self.client.notify("exit", None)
        try:
            self.client.proc.wait(timeout=self.timeout)
        except Exception:
            self.client.proc.kill()
        self.client.stderr_thread.join(timeout=self.timeout)


def run(binary: str, ws: Path, mode: str | None, timeout: float) -> dict:
    """Open top.sv and ask each cross-file feature about `sub`."""
    session = Session(binary, ws, timeout, mode)
    session.start()
    client, uri, at = session.client, session.uri, session.at

    def messages() -> list[str] | None:
        """Of the latest diagnostics of top.sv; None before the first."""
        published = [p for p in session.received("textDocument/publishDiagnostics")
                     if p.get("uri") == uri]
        return ([d.get("message", "") for d in published[-1].get("diagnostics", [])]
                if published else None)

    def include_is(missing: bool) -> bool:
        now = messages()
        return now is not None and any("defs.svh" in m for m in now) == missing

    out = {}
    if mode == "off":
        # No scan starts at all (`workers`), so there is nothing to wait for but
        # the parse of top.sv, which has to miss the include.
        session.until(lambda: include_is(missing=True))
        out["definition"] = session.reaches_sub()
    else:
        out["definition"] = bool(session.until(session.reaches_sub))
        # The scan has top.sv parsed again.
        session.until(lambda: include_is(missing=False))
    out["messages"] = messages() or []

    def hover() -> str:
        _, msg = client.request("textDocument/hover", at(2, 3))
        return str(((msg.get("result") or {}).get("contents") or {}).get("value", ""))

    def autoinst() -> str:
        _, msg = client.request("textDocument/codeAction", {
            "textDocument": {"uri": uri},
            "range": {"start": {"line": 2, "character": 4}, "end": {"line": 2, "character": 4}},
            "context": {"diagnostics": []}})
        return "".join(
            edit.get("newText", "")
            for action in msg.get("result") or [] if action.get("title", "").startswith("AutoInst")
            for edits in ((action.get("edit") or {}).get("changes") or {}).values()
            for edit in edits)

    def ports() -> list[str]:
        _, msg = client.request("textDocument/completion", at(3, 21))
        result = msg.get("result") or {}
        items = result.get("items", []) if isinstance(result, dict) else result
        return sorted(item.get("label", "") for item in items
                      if item.get("label", "").startswith("."))

    def signature() -> str:
        _, msg = client.request("textDocument/signatureHelp", at(3, 8))
        return " ".join(s.get("label", "")
                        for s in (msg.get("result") or {}).get("signatures", []))

    # Some of them read the index a moment later than definition does.
    for ask in (hover, autoinst, ports, signature):
        out[ask.__name__] = ask() if mode == "off" else session.until(ask)

    if mode != "off":
        out["after_rescan"] = all(session.rescan_finds(i, RESCANS) for i in range(4))

    session.stop()
    joined = re.findall(rb"joining (\d+) implicit scan workers", client.stderr_tail)
    out["workers"] = int(joined[-1]) if joined else None
    return out


LIMIT = 5000  # ImplicitScanLimits::max_source_files


def run_past_limit(binary: str, ws: Path, answer, timeout: float) -> dict:
    """Open top.sv in a tree past the file limit and answer the question with the title `answer`, or
    with `answer` itself when it is no string."""
    session = Session(binary, ws, timeout)
    asked = []

    def reply(params):
        asked.append(params)
        return {"title": answer} if isinstance(answer, str) else answer

    session.client.request_answers["window/showMessageRequest"] = reply
    session.start()
    if isinstance(answer, str):
        out = {"definition": bool(session.until(session.reaches_sub)),
               "after_rescan": session.rescan_finds(0)}
    else:
        # The server says so in its log once a scan came to nothing.
        refused = f"not indexing {ws} as an implicit project"
        out = {"refusals": session.logged(refused, 1), "definition": session.reaches_sub()}
        session.rescan()
        out["refusals"] &= session.logged(refused, 2)
        out["after_rescan"] = session.reaches_sub()
    session.stop()
    out["asked"] = asked
    out["warnings"] = [p.get("message", "") for p in session.received("window/showMessage")]
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--binary", required=True)
    ap.add_argument("--timeout", type=float, default=100.0,
                    help="seconds for one step; a slow machine may take most of it")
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
            failures.append(f"auto: {4 * RESCANS} rescans of one root left {auto['workers']} "
                            "scan workers at shutdown (want at most 1)")

        for late in (ws / "rtl").glob("late*.sv"):
            late.unlink()
        off = run(args.binary, ws, "off", args.timeout)
        if off["workers"] != 0:
            failures.append(f"off: {off['workers']} scan workers with implicit projects off")
        if off["definition"]:
            failures.append("off: definition reached sub.sv with implicit projects off")
        if off["hover"] or off["autoinst"] or off["ports"]:
            failures.append(f"off: sub.sv answered with implicit projects off: {off}")
        if not any("defs.svh" in m for m in off["messages"]):
            failures.append(f"off: expected an unresolved-include diagnostic, got {off['messages']}")

        big = tmp / "big"
        (big / "rtl").mkdir(parents=True)
        (big / "gen").mkdir()
        (big / "rtl" / "top.sv").write_text(TOP)
        (big / "rtl" / "sub.sv").write_text(SUB)
        for i in range(LIMIT):
            (big / "gen" / f"g{i}.sv").write_text("")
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
        if not dismissed["refusals"]:
            failures.append("past the limit, dismissed: the log does not say that it is not indexed")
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
