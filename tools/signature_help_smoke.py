#!/usr/bin/env python3
r"""Drive textDocument/signatureHelp over stdio at every marker of a fixture.

    tools/signature_help_smoke.py --binary build/lazyverilog-lsp \
        --fixture tests/fixtures/signature_help/tb.sv \
        --filelist tests/fixtures/signature_help/lib_pkg.sv

Against real UVM (scripts/fetch-corpora.sh uvm-core), from the repository root:

    tools/signature_help_smoke.py --binary build/lazyverilog-lsp \
        --fixture tests/fixtures/signature_help/uvm_tb.sv \
        --filelist +incdir+demo/uvm-core/src --filelist demo/uvm-core/src/uvm_pkg.sv

A fixture marks each cursor with `/*@<active>|<label>*/`, or `/*@none*/` for a
call that must show nothing; markers are removed before the text is sent.  Each
one is asked with the call as written and again with the rest of its statement
deleted, which is what the buffer holds while the call is being typed.

The fixture opens in a temporary project whose filelist holds --filelist's
lines, so the library it calls into is a closed file.
"""
from __future__ import annotations

import argparse
import pathlib
import re
import sys
import tempfile
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # -I drops the script dir
from lsp_client import Client  # noqa: E402

MARKER = re.compile(r"/\*@(?:none|(\d+)\|(.*?))\*/", re.S)


def parse_fixture(text):
    """(text without markers, [(offset, expected)]); expected is None or (active, label)."""
    out, probes, at = "", [], 0
    for m in MARKER.finditer(text):
        out += text[at:m.start()]
        probes.append((len(out), None if m.group(1) is None else (int(m.group(1)), m.group(2))))
        at = m.end()
    return out + text[at:], probes


def absolute(line):
    """A filelist line with its path made absolute: the list is written elsewhere."""
    prefix, path = ("+incdir+", line[8:]) if line.startswith("+incdir+") else ("", line)
    return prefix + pathlib.Path(path).resolve().as_posix()


def position(text, offset):
    line_start = text.rfind("\n", 0, offset) + 1
    column = len(text[line_start:offset].encode("utf-16-le")) // 2
    return {"line": text.count("\n", 0, offset), "character": column}


def ask(client, uri, text, offset):
    ms, reply = client.request("textDocument/signatureHelp", {
        "textDocument": {"uri": uri}, "position": position(text, offset)})
    if "error" in reply:
        raise RuntimeError(reply["error"])
    result = reply.get("result")
    if not result or not result.get("signatures"):
        return ms, None
    return ms, (result.get("activeParameter", 0), result["signatures"][0]["label"])


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--binary", required=True)
    ap.add_argument("--fixture", required=True, type=pathlib.Path)
    ap.add_argument("--filelist", action="append", default=[],
                    help="line for the project's filelist (repeatable)")
    ap.add_argument("--index-timeout", type=float, default=120.0)
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    text, probes = parse_fixture(args.fixture.read_text(encoding="utf-8"))
    if not probes:
        sys.exit(f"error: {args.fixture} has no /*@...*/ marker")
    with tempfile.TemporaryDirectory(prefix="lv-sighelp-", ignore_cleanup_errors=True) as tmp:
        root = pathlib.Path(tmp).resolve()
        (root / "lazyverilog.toml").write_text('[design]\nvcode = "project.f"\n', encoding="utf-8")
        (root / "project.f").write_text("\n".join(map(absolute, args.filelist)) + "\n", encoding="utf-8")
        source = root / args.fixture.name
        source.write_text(text, encoding="utf-8")
        uri = source.as_uri()

        client = Client([str(pathlib.Path(args.binary).resolve())], str(root), capture_stderr=True)
        client.request("initialize", {"processId": None, "rootUri": root.as_uri(),
                                      "capabilities": {}})
        client.notify("initialized", {})
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "languageId": "systemverilog", "version": 1, "text": text}})

        # The library is indexed in the background: ready once the first call
        # that must resolve does.
        first = next((p for p in probes if p[1]), None)
        deadline = time.monotonic() + args.index_timeout
        while first and time.monotonic() < deadline:
            if ask(client, uri, text, first[0])[1] == first[1]:
                break
            time.sleep(0.25)

        failures, times, version = [], [], 1
        for offset, expected in probes:
            for typed in ("written", "half-typed"):
                body = text
                if typed == "half-typed":
                    end = text.index(";", offset)
                    body = text[:offset] + text[end + 1:]
                version += 1
                client.notify("textDocument/didChange", {
                    "textDocument": {"uri": uri, "version": version},
                    "contentChanges": [{"text": body}]})
                ms, got = ask(client, uri, body, offset)
                times.append(ms)
                where = f"{args.fixture.name}:{position(text, offset)['line'] + 1} ({typed})"
                if got != expected:
                    failures.append(f"{where}\n    expected {expected}\n    got      {got}")
                elif args.verbose:
                    print(f"ok {where} {got}")
        client.request("shutdown", {})
        client.notify("exit", {})
        code = client.proc.wait(timeout=30)

    times.sort()
    print(f"{len(times)} requests, median {times[len(times) // 2]:.1f} ms, "
          f"max {times[-1]:.1f} ms (each includes the reparse after didChange)")
    if code != 0:
        failures.append(f"server exited with {code}")
    if failures:
        sys.exit(f"{len(failures)} failure(s):\n" + "\n".join(failures))
    print("all markers as expected")


if __name__ == "__main__":
    main()
