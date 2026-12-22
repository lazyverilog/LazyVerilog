#!/usr/bin/env python3
"""Mutation testing for the formatter's classifiers: break one predicate on
purpose, rebuild the tests, and see whether any `[formatter]` test fails.  A
mutant no test kills marks a decision the tests do not pin down.

    tools/mutate_formatter.py [--build build] [--jobs 6] [--only NAME...]
                              [--summary out.md]

Each mutant replaces one exact snippet of src/features/formatter_passes.hpp
(it must occur once).  The file is restored after every mutant, also on error
or Ctrl-C; a copy is kept beside it while a mutant is in, so a run killed
outright leaves formatter_passes.hpp.unmutated to restore from (the next run
refuses to start until it is gone).  The test binary is left built from the
last mutant: rebuild before using it.  Killed: the tests failed.  Survived: they passed.  Invalid: it did
not build.  Exit status 1 when a mutant survives or does not build.  Slow: one rebuild of the
test binary per mutant.  See docs/dev/formatter-contracts.md.
"""
import argparse
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / "src/features/formatter_passes.hpp"

# (name, what it breaks, old, new).  Left out as equivalent -- no output can
# tell them from the original: dropping is_var_decl_line's port-direction
# check, since `input` is no type keyword and no identifier, so the
# plausible-start test turns the line away anyway.
MUTANTS = [
    ("var-decl-genvar",
     "is_var_decl_line drops `genvar g;`",
     "lead == TK::GenVarKeyword || lead == TK::LocalKeyword ||",
     "lead == TK::LocalKeyword ||"),
    ("var-decl-virtual-class",
     "is_var_decl_line takes `virtual class c;` as a handle",
     "plausible_start = nx != npos && !kind_is(tokens[nx], TK::ClassKeyword);",
     "plausible_start = nx != npos;"),
    ("var-decl-struct-member-in-parens",
     "starts_variable_declaration turns away a struct member inside parentheses",
     "    if (tokens[first].immutable.syntax.paren_depth > 0 &&\n"
     "        !(open != npos && tokens[open].immutable.syntax.bracket == BracketKind::StructBody))",
     "    (void)open;\n    if (tokens[first].immutable.syntax.paren_depth > 0)"),
    ("decl-name-dimension",
     "previous_decl_name stops skipping a dimension",
     "            if (open != npos && open > begin && open < k)\n                n = open + 1;\n",
     "            (void)open;\n"),
    ("delim-in-parens",
     "first_top_level_delim takes a `,` inside a net delay as a declarator's",
     "else if (bd == 0 && pd == 0 && brd == 0 && kind_is(tokens[k], TK::Comma))",
     "else if (bd == 0 && brd == 0 && kind_is(tokens[k], TK::Comma))"),
    ("decl-first-equals",
     "var_decl_semicolon keeps the last top-level `=`, not the first",
     "if (eq_out == npos && kind_is(tokens[k], TK::Equals))",
     "if (kind_is(tokens[k], TK::Equals))"),
    ("pattern-key-conditional",
     "a conditional's `:` inside a pattern reads as a key's",
     "if (opens.back().questions > 0) --opens.back().questions;",
     "if (false) --opens.back().questions;"),
    ("enclosing-open-after-close",
     "enclosing_open forgets the bracket around a closed group",
     "enclosing = open == npos || open >= i - 1 ? npos : tokens[open].immutable.syntax.enclosing_open;",
     "enclosing = npos;"),
    ("struct-body-union",
     "StructBody misses a union body",
     "else if (kind_is(t, TK::StructKeyword) || kind_is(t, TK::UnionKeyword))",
     "else if (kind_is(t, TK::StructKeyword))"),
    ("struct-body-macro-args",
     "a `struct` in a macro call's arguments leaks past the call",
     "                keyword = calls.back().second;\n",
     ""),
    ("nested-call-in-struct-body",
     "a call in a struct member's initializer counts as nested in the list around the body",
     "nested = tokens[o].immutable.syntax.bracket != BracketKind::StructBody;",
     "nested = true;"),
    ("formals-with-struct-body",
     "a function's formals holding a struct body no longer break",
     "} else if (comment_between || approx > opts_.line_limit() || has_body) {",
     "} else if (comment_between || approx > opts_.line_limit()) {"),
    ("struct-close-empty-body",
     "an empty struct body's `}` is broken onto its own line",
     "                !is_empty_brace_pair(tokens, t.immutable.syntax.matching_token))\n",
     "                true)\n"),
]


BACKUP = SOURCE.with_name(SOURCE.name + ".unmutated")


def run(cmd: list[str], timeout: int) -> tuple[int, str]:
    try:
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace",
                           timeout=timeout)
        return r.returncode, (r.stdout + r.stderr)[-2000:]
    except subprocess.TimeoutExpired:
        return -1, f"timed out after {timeout} s"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build", default="build", help="the configured build directory")
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--only", nargs="+", help="run only these mutants")
    ap.add_argument("--tests", default="[formatter]~[scaling]",
                    help="Catch2 filter; timing tests are left out, a mutant can make them flaky")
    ap.add_argument("--summary", help="write a Markdown report here")
    args = ap.parse_args()

    if BACKUP.exists():
        print(f"error: {BACKUP} is left from a run that was killed: restore it over {SOURCE.name} "
              "(or delete it if the source is already clean) first", file=sys.stderr)
        return 2
    unknown = sorted(set(args.only or []) - {m[0] for m in MUTANTS})
    if unknown:
        print(f"error: no such mutant: {', '.join(unknown)}", file=sys.stderr)
        return 2
    original = SOURCE.read_bytes()
    text = original.decode("utf-8")
    newline = "\r\n" if "\r\n" in text else "\n"
    exe = ROOT / args.build / ("lazyverilog-tests.exe" if sys.platform == "win32" else "lazyverilog-tests")
    mutants = [m for m in MUTANTS if not args.only or m[0] in args.only]
    for name, _, old, _ in mutants:
        n = text.count(old.replace("\n", newline))
        if n != 1:
            print(f"error: mutant {name}: its snippet occurs {n} times; re-derive it", file=sys.stderr)
            return 2

    results = []
    BACKUP.write_bytes(original)
    try:
        for name, what, old, new in mutants:
            start = time.time()
            SOURCE.write_bytes(text.replace(old.replace("\n", newline), new.replace("\n", newline), 1).encode("utf-8"))
            code, log = run(["cmake", "--build", args.build, "--target", "lazyverilog-tests", "-j", str(args.jobs)],
                            3600)
            if code != 0:
                status, detail = "invalid", log.strip().splitlines()[-1:] or [""]
            else:
                # -a: the first failure kills the mutant; no need to run the rest.
                code, log = run([str(exe), args.tests, "-a"], 3600)
                failed = [l for l in log.splitlines() if "FAILED" in l or "with expansion" in l]
                status = "killed" if code != 0 else "survived"
                detail = failed[:1]
            results.append((name, what, status, detail[0].strip() if detail else "", time.time() - start))
            print(f"{status:9} {name} ({results[-1][4]:.0f} s)", flush=True)
    finally:
        SOURCE.write_bytes(original)
        BACKUP.unlink()

    print("note: the test binary is built from the last mutant; rebuild before running the tests", file=sys.stderr)
    survived = [r for r in results if r[2] == "survived"]
    lines = [f"# Formatter mutation testing\n\n{len(results)} mutants: "
             f"{sum(r[2] == 'killed' for r in results)} killed, {len(survived)} survived, "
             f"{sum(r[2] == 'invalid' for r in results)} invalid\n",
             "| mutant | breaks | result | first failure |", "|---|---|---|---|"]
    for name, what, status, detail, _ in results:
        lines.append(f"| `{name}` | {what} | {status} | {detail.replace('|', '/')[:120]} |")
    report = "\n".join(lines) + "\n"
    print(report)
    if args.summary:
        Path(args.summary).write_text(report, encoding="utf-8")
    return 1 if survived or any(r[2] == "invalid" for r in results) else 0


if __name__ == "__main__":
    sys.exit(main())
