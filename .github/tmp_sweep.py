"""TEMPORARY (#66): signature help at every `x = new(`, `super.new(`, `h.f(` and
`C::f(` of UVM's own sources, for two servers; prints where they differ."""
import collections, pathlib, re, sys, tempfile, time
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "tools"))
from lsp_client import Client
from signature_help_smoke import ask

CALL = re.compile(r"(?:\bsuper\.new|\bnew|\b\w+(?:\[[^\]\n]*\])?(?:\.\w+)+|\b\w+(?:#\([^()\n]*\))?::\w+)[ \t]*\(")

def calls(text):
    clean = re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"',
                   lambda m: re.sub(r"[^\n]", " ", m[0]), text, flags=re.S)
    for m in CALL.finditer(clean):
        line = clean[clean.rfind("\n", 0, m.start()) + 1:m.start()]
        if re.search(r"\b(function|task|define)\b", line) or m[0].startswith("."):
            continue
        name = m[0].rstrip("( \t")
        kind = ("super.new" if name == "super.new" else "new" if name == "new"
                else "scoped" if "::" in name else "member")
        yield m.end(), kind, line.strip() + m[0]

def run(server, src):
    out, times = {}, []
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp).resolve()
        (root / "lazyverilog.toml").write_text('[design]\nvcode = "p.f"\n')
        (root / "p.f").write_text(f"+incdir+{src}\n{src}/uvm_pkg.sv\n")
        c = Client([server], str(root), capture_stderr=True)
        c.request("initialize", {"processId": None, "rootUri": root.as_uri(), "capabilities": {}})
        c.notify("initialized", {})
        probe = root / "probe.sv"
        text = "module m; import uvm_pkg::*; uvm_phase p; initial p.raise_objection(1); endmodule\n"
        probe.write_text(text)
        c.notify("textDocument/didOpen", {"textDocument": {"uri": probe.as_uri(),
                 "languageId": "systemverilog", "version": 1, "text": text}})
        end = time.time() + 120
        while not ask(c, probe.as_uri(), text, text.index("(1)") + 1)[1] and time.time() < end:
            time.sleep(0.3)
        c.wait_quiet(5)
        first = {}
        for f in sorted(src.rglob("*.svh")) * 2:
            if f.name == "uvm_barrier.svh" and out:
                first, out, times = out, {}, []
            text = f.read_text(encoding="utf-8", errors="replace")
            found = list(calls(text))
            if not found:
                continue
            uri = f.as_uri()
            c.notify("textDocument/didOpen", {"textDocument": {"uri": uri,
                     "languageId": "systemverilog", "version": 1, "text": text}})
            for offset, kind, code in found:
                ms, got = ask(c, uri, text, offset)
                times.append(ms)
                out[f"{f.relative_to(src)}:{text.count(chr(10), 0, offset) + 1}:{offset}"] = (
                    kind, code, got[1] if got else None)
            c.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
        c.request("shutdown", {}); c.notify("exit", {})
        code = c.proc.wait(30)
    print("first pass differed on", sum(first.get(k) != v for k, v in out.items()), "of", len(out))
    times.sort()
    print(f"{server}: {len(times)} requests, median {times[len(times)//2]:.2f} ms, "
          f"p95 {times[int(len(times)*.95)]:.2f} ms, max {times[-1]:.1f} ms, exit {code}")
    tally = collections.Counter((k, "shown" if g else "none") for k, _, g in out.values())
    print("  ", dict(sorted(tally.items())))
    return out, code

src = pathlib.Path(sys.argv[3]).resolve()
base, _ = run(sys.argv[1], src)
head, code = run(sys.argv[2], src)
for title, pick in (("LOST (main showed one, this branch none)", lambda a, b: a and not b),
                    ("CHANGED", lambda a, b: a and b and a != b),
                    ("GAINED", lambda a, b: b and not a),
                    ("STILL NONE for new", lambda a, b: not a and not b)):
    rows = [(w, *head[w], base[w][2]) for w in head if pick(base[w][2], head[w][2])
            and (title[0] != "S" or "new" in head[w][0])]
    print(f"\n== {title}: {len(rows)}")
    for where, kind, call, got, was in rows[:400]:
        print(f"{where} [{kind}] {call[-70:]}\n      main: {was}\n      here: {got}")
sys.exit(code)
