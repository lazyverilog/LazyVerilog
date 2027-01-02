#!/usr/bin/env python3
"""Mutation testing for the formatter's classifiers: break one predicate on
purpose, rebuild the tests, and see whether any `[formatter]` test fails.  A
mutant no test kills marks a decision the tests do not pin down.

    tools/mutate_formatter.py [--build build] [--jobs 6] [--only NAME...]
                              [--summary out.md]

Each mutant replaces one exact snippet of its source file -- the item parser
src/features/formatter_items.hpp or the passes src/features/formatter_passes.hpp
-- (it must occur once there).  The file is restored after every mutant, also
on error or Ctrl-C; a copy is kept beside it while a mutant is in, so a run
killed outright leaves e.g. formatter_items.hpp.unmutated to restore from (the
next run refuses to start until it is gone).  The test binary is left built from the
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
ITEMS = "src/features/formatter_items.hpp"
PASSES = "src/features/formatter_passes.hpp"
TOKEN = "src/features/formatter_token.hpp"

# (source, name, what it breaks, old, new).  The item parser decides what a
# declaration is (StructureParser::declares_variable(), DeclarationStart);
# AlignPass's var_declaration reader only takes the columns.  Left out as
# equivalent -- no output can tell them from the original: dropping
# declares_variable's port-direction check, since `input` is no type keyword
# and no identifier, so the plausible-start test turns the item away anyway.
MUTANTS = [
    (ITEMS, "var-decl-genvar",
     "declares_variable drops `genvar g;`",
     "lead == TK::GenVarKeyword || lead == TK::LocalKeyword ||",
     "lead == TK::LocalKeyword ||"),
    (ITEMS, "var-decl-virtual-class",
     "declares_variable takes `virtual class c;` as a handle",
     "plausible = nx != npos && kind(nx) != TK::ClassKeyword;",
     "plausible = nx != npos;"),
    (ITEMS, "var-decl-struct-member-in-parens",
     "declares_variable turns away a struct member inside parentheses",
     "        if (t_[first].immutable.syntax.paren_depth > 0 && !(open != npos && bracket(open) == BracketKind::StructBody))",
     "        (void)open;\n        if (t_[first].immutable.syntax.paren_depth > 0)"),
    (ITEMS, "delim-in-parens",
     "first_top_level_comma takes a `,` inside a net delay as a declarator's",
     "            if (opens_group(kind(k))) {\n"
     "                k = close_before(k, end);\n"
     "                if (k == npos)\n"
     "                    break;\n"
     "            } else if (kind(k) == TK::Comma) {",
     "            if (opens_group(kind(k)) && kind(k) != TK::OpenParenthesis) {\n"
     "                k = close_before(k, end);\n"
     "                if (k == npos)\n"
     "                    break;\n"
     "            } else if (kind(k) == TK::Comma) {"),
    (ITEMS, "block-level-inside-item",
     "block_level forgets the blocks open inside the token's own item",
     "level_ + item_blocks_.size()",
     "level_ + size_t{0}"),
    (ITEMS, "unit-nested-in-block",
     "in_outer_unit forgets the unit around a block",
     "frames_.back().in_unit || opens_unit(opener)});",
     "opens_unit(opener)});"),
    (ITEMS, "closer-past-subroutine",
     "an extra `end` in a function closes a `begin` around it",
     "if (own != npos && (bound == npos || own >= bound))",
     "if (own != npos)"),
    (ITEMS, "decl-name-dimension",
     "last_top_level_name stops skipping a dimension",
     "                if (open != npos && open >= begin && open < k)\n                    n = open + 1;\n",
     "                (void)open;\n"),
    (ITEMS, "decl-first-equals",
     "a declarator's initializer `=` is looked for past its `,`",
     "first_beside(first, comma, [&](size_t k) { return kind(k) == TK::Equals; })",
     "first_beside(first, end, [&](size_t k) { return kind(k) == TK::Equals; })"),
    (ITEMS, "assign-member-of-body",
     "statement_assignment takes a clocking signal's or a brace body's `=`",
     "if (at.member_kind != ItemKind::None || at.paren_depth > 0 || is_port_direction(kind(first)) ||",
     "if (at.paren_depth > 0 ||"),
    (ITEMS, "assign-dpi-linkage",
     "statement_assignment takes the `=` of a DPI import",
     "            kind(first) == TK::ImportKeyword || kind(first) == TK::ExportKeyword)",
     "            false)"),
    (ITEMS, "assign-in-brackets",
     "first_beside takes a token inside a bracket",
     "t_[k].immutable.syntax.enclosing_open == around && is(k)",
     "(void(around), true) && is(k)"),
    (ITEMS, "port-type-macro",
     "a header port that starts with a built-in type or a macro gets PortTypeName",
     "(kind(first) == TK::Identifier || kind(first) == TK::InterfaceKeyword))",
     "true)"),
    (TOKEN, "case-label-compare",
     "a `<=` in a case item's label assigns",
     "s.item_kind != ItemKind::CaseItem &&",
     "true &&"),
    (ITEMS, "decl-type-body",
     "a qualified `enum {...} x;` takes declarator roles",
     "if (bracket(k) == BracketKind::EnumBody || bracket(k) == BracketKind::StructBody)",
     "if (false)"),
    (ITEMS, "port-after-macro-line",
     "a macro line in a header is part of the port after it",
     "if (role(k) == TokenRole::MacroItemEnd && t_[k].immutable.syntax.enclosing_open == open)",
     "if (false)"),
    (PASSES, "pattern-key-conditional",
     "a conditional's `:` inside a pattern reads as a key's",
     "if (opens.back().questions > 0) {",
     "if (false) {"),
    (PASSES, "enclosing-open-after-close",
     "enclosing_open forgets the bracket around a closed group",
     "enclosing = open == npos || open >= i - 1 ? npos : tokens[open].immutable.syntax.enclosing_open;",
     "enclosing = npos;"),
    (PASSES, "struct-body-union",
     "StructBody misses a union body",
     "else if (kind_is(t, TK::StructKeyword) || kind_is(t, TK::UnionKeyword))",
     "else if (kind_is(t, TK::StructKeyword))"),
    (PASSES, "struct-body-macro-args",
     "a `struct` in a macro call's arguments leaks past the call",
     "                keyword = calls.back().second;\n",
     ""),
    (PASSES, "list-struct-body-depth",
     "a struct body inside a list gives its lines no level of their own",
     "            ++bodies;\n",
     ""),
    (PASSES, "formals-with-struct-body",
     "a function's formals holding a struct body no longer break",
     "                           user || holds_body()\n                       ? ListChoice::MustBreak",
     "                           user\n                       ? ListChoice::MustBreak"),
    (PASSES, "struct-close-empty-body",
     "an empty struct body's `}` is broken onto its own line",
     "                !is_empty_brace_pair(tokens, t.immutable.syntax.matching_token))\n",
     "                true)\n"),
]


def backup_of(source: Path) -> Path:
    return source.with_name(source.name + ".unmutated")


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

    for source in sorted({ROOT / m[0] for m in MUTANTS}):
        if backup_of(source).exists():
            print(f"error: {backup_of(source)} is left from a run that was killed: restore it over {source.name} "
                  "(or delete it if the source is already clean) first", file=sys.stderr)
            return 2
    unknown = sorted(set(args.only or []) - {m[1] for m in MUTANTS})
    if unknown:
        print(f"error: no such mutant: {', '.join(unknown)}", file=sys.stderr)
        return 2
    exe = ROOT / args.build / ("lazyverilog-tests.exe" if sys.platform == "win32" else "lazyverilog-tests")
    mutants = [m for m in MUTANTS if not args.only or m[1] in args.only]
    originals = {m[0]: (ROOT / m[0]).read_bytes() for m in mutants}
    for rel, name, _, old, _ in mutants:
        text = originals[rel].decode("utf-8")
        newline = "\r\n" if "\r\n" in text else "\n"
        n = text.count(old.replace("\n", newline))
        if n != 1:
            print(f"error: mutant {name}: its snippet occurs {n} times in {rel}; re-derive it", file=sys.stderr)
            return 2

    results = []
    for rel, original in originals.items():
        backup_of(ROOT / rel).write_bytes(original)
    try:
        for rel, name, what, old, new in mutants:
            start = time.time()
            source, text = ROOT / rel, originals[rel].decode("utf-8")
            newline = "\r\n" if "\r\n" in text else "\n"
            source.write_bytes(text.replace(old.replace("\n", newline), new.replace("\n", newline), 1).encode("utf-8"))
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
            source.write_bytes(originals[rel])
            results.append((name, what, status, detail[0].strip() if detail else "", time.time() - start))
            print(f"{status:9} {name} ({results[-1][4]:.0f} s)", flush=True)
    finally:
        for rel, original in originals.items():
            (ROOT / rel).write_bytes(original)
            backup_of(ROOT / rel).unlink()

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
