#!/usr/bin/env python3
"""Format every RTL file under some directories with each of some configs and
check what the formatter must never do: refuse (exit 2: its own output would
change the token stream), crash, or give output that a second pass changes.

    tools/format_corpus_sweep.py --fmt build/lazyverilog-fmt \\
        --config cfg/repo.toml --config cfg/empty.toml \\
        [--baseline old/lazyverilog-fmt] [--summary out.md] DIR...

--baseline also formats each file with another build and counts the files
whose output differs, with a few changed lines each: drift to look over, not
a failure.  Exit status 1 when any check fails.  Each config gets its own
scratch directory, since lazyverilog-fmt reads the lazyverilog.toml above the
file.  See docs/dev/formatter-contracts.md.
"""
import argparse
import concurrent.futures as cf
import difflib
import os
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
            res["drift"] = "\n".join(list(difflib.unified_diff(
                b.stdout.decode("utf-8", "replace").splitlines(), r.stdout.decode("utf-8", "replace").splitlines(),
                "baseline", "new", lineterm="", n=0))[2:8])
    return res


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
            orig = dict(copies)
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
        for r in drift[:30]:
            lines.append(f"- drift: `{orig[r['file']]}`\n```diff\n{r['drift']}\n```")
    text = "\n".join(lines) + "\n"
    print(text)
    if args.summary:
        Path(args.summary).parent.mkdir(parents=True, exist_ok=True)
        Path(args.summary).write_text(text, encoding="utf-8")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
