#!/usr/bin/env python3
"""Format every RTL file under some directories with each of some configs and
check what the formatter must never do: refuse (exit 2: its own output would
change the token stream), crash, or give output that a second pass changes.

    tools/format_corpus_sweep.py --fmt build/lazyverilog-fmt \\
        --config cfg/repo.toml --config cfg/empty.toml \\
        [--baseline old/lazyverilog-fmt] [--summary out.md] DIR...

--baseline also formats each file with another build and counts the files
whose output differs: drift to look over, not a failure.  The summary groups
the changed hunks by shape -- identifiers, numbers and strings blanked, SV
keywords and the whitespace kept -- so a change that moves one construct in
a thousand files reads as one group with its count and an example.  Exit
status 1 when any check fails.  Each config gets its own
scratch directory, since lazyverilog-fmt reads the lazyverilog.toml above the
file.  See docs/dev/formatter-contracts.md.
"""
import argparse
import concurrent.futures as cf
import difflib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def run(fmt: str, path: Path) -> subprocess.CompletedProcess:
    # A hang is a finding like a crash: report it, and go on with the rest.
    try:
        return subprocess.run([fmt, str(path)], capture_output=True, timeout=120)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess([fmt, str(path)], -1, b"", b"timed out after 120 s")


KEYWORDS = set("""
always always_comb always_ff always_latch and assert assign assume automatic begin bind bins binsof bit
break byte case casex casez class clocking const constraint context continue cover covergroup coverpoint
cross default defparam disable do else end endcase endclass endclocking endfunction endgenerate endgroup
endinterface endmodule endpackage endprimitive endprogram endproperty endsequence endspecify endtask enum
event export extends extern final for force foreach forever fork function generate genvar if iff import
inout input int integer interface join join_any join_none local localparam logic longint matches modport
module negedge new null or output package packed parameter posedge priority program property protected
pure rand randc real ref reg repeat return sequence shortint signed specify static string struct super
tagged task this time type typedef union unique unsigned var virtual void wait while wire with xor
""".split())

_TOKEN = re.compile(r"""(?P<ws>[ \t]+)|(?P<comment>//.*|/\*.*?\*/)|(?P<str>"(?:\\.|[^"\\])*")"""
                    r"""|(?P<num>\d*'[sS]?[bodhBODH]?[0-9a-fA-FxXzZ_?]+|\d[\d_]*(?:\.\d+)?)"""
                    r"""|(?P<id>[`$]?[A-Za-z_][A-Za-z0-9_$]*)|(?P<other>.)""")


def shape(line: str) -> str:
    """A changed line with its names blanked: `x` for an identifier, `0` for a
    number, `"s"` for a string, `//` for a comment, `[]` for whatever a
    dimension or select holds.  Keywords and punctuation stay; the indent
    keeps its width, and a gap between tokens is ` ` for one blank and `  `
    for more, so padding that grows with a name's length still groups."""
    out = []
    depth = 0
    for m in _TOKEN.finditer(line):
        kind, text = m.lastgroup, m.group(0)
        if text == "[":
            depth += 1
            if depth == 1:
                out.append("[]")
            continue
        if text == "]" and depth:
            depth -= 1
            continue
        if depth:
            continue
        kind, text = m.lastgroup, m.group(0)
        if kind == "ws":
            out.append(text.expandtabs(4) if m.start() == 0 else (" " if text == " " else "  "))
        elif kind == "comment":
            out.append("//")
        elif kind == "str":
            out.append('"s"')
        elif kind == "num":
            out.append("0")
        elif kind == "id":
            out.append(text if text in KEYWORDS else ("`m" if text[0] == "`" else "x"))
        else:
            out.append(text)
    return "".join(out)


def hunks(old: str, new: str) -> list[list[str]]:
    """The changed lines of each unified-diff hunk, `-`/`+` prefixed."""
    out: list[list[str]] = []
    # [2:]: the `---`/`+++` header; a changed line can start with those too.
    for line in list(difflib.unified_diff(old.splitlines(), new.splitlines(), lineterm="", n=0))[2:]:
        if line.startswith("@@"):
            out.append([])
        elif out:
            out[-1].append(line)
    return out


def one(fmt: str, baseline: str | None, path: Path) -> dict:
    r = run(fmt, path)
    res = {"file": path, "code": r.returncode, "err": r.stderr.decode("utf-8", "replace")[:300]}
    if r.returncode != 0:
        return res
    second = path.with_name(path.name + ".2" + path.suffix)
    second.write_bytes(r.stdout)
    r2 = run(fmt, second)
    res["idempotent"] = r2.returncode == 0 and r2.stdout == r.stdout
    if not res["idempotent"]:
        res["diff"] = "\n".join(list(difflib.unified_diff(
            r.stdout.decode("utf-8", "replace").splitlines(), r2.stdout.decode("utf-8", "replace").splitlines(),
            "pass 1", "pass 2", lineterm="", n=0))[:12])
    if baseline:
        b = run(baseline, path)
        if b.returncode == 0 and b.stdout != r.stdout:
            res["hunks"] = hunks(b.stdout.decode("utf-8", "replace"), r.stdout.decode("utf-8", "replace"))
            res["drift"] = "\n".join(line for h in res["hunks"][:2] for line in h[:6])
    return res


def display(path: Path, dirs: list[str]) -> str:
    """`cva6/core/cva6.sv`: the path from the parent of the directory given."""
    for d in dirs:
        base = Path(d).resolve()
        try:
            return path.resolve().relative_to(base.parent).as_posix()
        except ValueError:
            continue
    return path.as_posix()


def drift_by_shape(drift: list[dict], orig: dict, top: int = 20) -> list[str]:
    """Drift hunks grouped by shape, largest group first: how many hunks and
    files, the shape, and one example."""
    groups: dict[tuple, dict] = {}
    for r in drift:
        # A file whose lines are all the same moved only its line endings or
        # its final newline: one group of its own, so the groups add up.
        for h in r["hunks"] or [["(line endings or final newline only)"]]:
            # The first line out and the first line in: a hunk that re-lays
            # a whole block groups with the others that do, whatever its body.
            minus = next((l for l in h if l[0] == "-"), None)
            plus = next((l for l in h if l[0] == "+"), None)
            key = tuple(l[0] + shape(l[1:]) for l in (minus, plus) if l is not None) or tuple(h)
            g = groups.setdefault(key, {"hunks": 0, "files": set(), "example": (orig[r["file"]], h)})
            g["hunks"] += 1
            g["files"].add(orig[r["file"]])
    ordered = sorted(groups.items(), key=lambda kv: (-kv[1]["hunks"], kv[0]))
    out = [f"\n### Drift by shape: {len(groups)} shapes\n",
           "| # | hunks | files | example |", "|---|---|---|---|"]
    for n, (_, g) in enumerate(ordered[:top], 1):
        out.append(f"| {n} | {g['hunks']} | {len(g['files'])} | `{g['example'][0]}` |")
    for n, (key, g) in enumerate(ordered[:top], 1):
        example = "\n".join(g["example"][1][:8])
        out.append(f"\n**{n}.** shape\n```diff\n" + "\n".join(key) + f"\n```\nexample, `{g['example'][0]}`\n"
                   f"```diff\n{example}\n```")
    if len(ordered) > top:
        out.append(f"\n... {len(ordered) - top} more shapes")
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--fmt", required=True, help="lazyverilog-fmt to check")
    ap.add_argument("--config", action="append", required=True, help="a lazyverilog.toml to format with")
    ap.add_argument("--baseline", help="another lazyverilog-fmt to count drift against")
    ap.add_argument("--summary", help="write a Markdown summary here")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    ap.add_argument("dirs", nargs="+")
    args = ap.parse_args()
    args.fmt = str(Path(args.fmt).resolve())
    if args.baseline:
        args.baseline = str(Path(args.baseline).resolve())

    files = sorted(p for d in args.dirs for p in Path(d).rglob("*") if p.suffix in (".sv", ".svh", ".v") and p.is_file())
    lines = [f"# Format corpus sweep\n\n{len(files)} files, {len(args.config)} configs\n"]
    failed = False
    for cfg in args.config:
        with tempfile.TemporaryDirectory(prefix="fmtsweep-") as tmp:
            root = Path(tmp)
            shutil.copy(cfg, root / "lazyverilog.toml")
            copies = []
            for i, f in enumerate(files):
                c = root / f"{i:06d}_{f.name}"
                shutil.copy(f, c)
                copies.append((c, f))
            orig = {c: display(f, args.dirs) for c, f in copies}
            with cf.ThreadPoolExecutor(args.jobs) as ex:
                results = list(ex.map(lambda c: one(args.fmt, args.baseline, c[0]), copies))
        refused = [r for r in results if r["code"] != 0]
        unstable = [r for r in results if r.get("idempotent") is False]
        drift = [r for r in results if "drift" in r]
        failed = failed or bool(refused or unstable)
        lines.append(f"\n## {Path(cfg).name}\n\nrefused or crashed: {len(refused)}, "
                     f"not idempotent: {len(unstable)}"
                     + (f", differ from baseline: {len(drift)}" if args.baseline else "") + "\n")
        for r in refused[:20]:
            lines.append(f"- exit {r['code']}: `{orig[r['file']]}` {r['err'].strip()}")
        for r in unstable[:20]:
            lines.append(f"- not idempotent: `{orig[r['file']]}`\n```diff\n{r['diff']}\n```")
        if drift:
            lines.extend(drift_by_shape(drift, orig))
    text = "\n".join(lines) + "\n"
    print(text)
    if args.summary:
        Path(args.summary).parent.mkdir(parents=True, exist_ok=True)
        Path(args.summary).write_text(text, encoding="utf-8")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
