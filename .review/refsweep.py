"""refsweep.py BIN ORACLE OUT N incdir... -- file...  references from a use site, against the oracle's uses."""
import json, pathlib, sys, tempfile, time, collections, os, random
sys.path.insert(0, "tools")
from lsp_client import Client
i = sys.argv.index("--"); binp, oracle, out, N = sys.argv[1:5]; incs, files = sys.argv[5:i], sys.argv[i+1:]
o = json.load(open(oracle)); root = pathlib.Path(tempfile.mkdtemp())
(root/"lazyverilog.toml").write_text('[design]\nvcode = "project.f"\n')
(root/"project.f").write_text("\n".join("+incdir+"+d for d in incs)+"\n"+"\n".join(files)+"\n")
c = Client([os.path.abspath(binp)], str(root), capture_stderr=True)
c.request("initialize", {"processId": None, "rootUri": root.as_uri(), "capabilities": {}}); c.notify("initialized", {})
uri = lambda f: pathlib.Path(f).as_uri()
truth = {}; uses = collections.defaultdict(set); kind = {}
for f, l, ch, name, k, d in o["refs"]:
    if d[3] or d[0] in (".", ""): continue
    t = (d[0], d[1], d[2]); truth[(f, l, ch)] = t; uses[t].add((f, l, ch)); kind[t] = (name, k)
cand = sorted(t for t in uses if len(uses[t]) >= 2)
random.Random(11).shuffle(cand)
fields = [t for t in cand if kind[t][1] == "ClassProperty"][:int(N)//2]
other = [t for t in cand if kind[t][1] != "ClassProperty"][:int(N)//2]
picked = fields + other
def opn(f): c.notify("textDocument/didOpen", {"textDocument": {"uri": uri(f), "languageId": "systemverilog", "version": 1, "text": open(f, encoding="utf-8", errors="replace", newline="").read()}})
first = next(iter(uses[picked[0]]))[0]; opn(first); time.sleep(3); c.wait_quiet(4, 120)
time.sleep(12)
for _ in range(30):
    if any((c.request("textDocument/definition", {"textDocument": {"uri": uri(f)}, "position": {"line": l, "character": ch}})[1].get("result")) for (f, l, ch), t in list(truth.items()) if f == first and t[0] != f): break
    time.sleep(2)
c.notify("textDocument/didClose", {"textDocument": {"uri": uri(first)}})
R = []; t0 = time.time()
for t in picked:
    if time.time() - t0 > 150: break
    u = sorted(uses[t])[0]; op = {u[0], t[0]} | {x[0] for x in sorted(uses[t])[:4]}
    for f in op: opn(f)
    for f in op: c.request("textDocument/definition", {"textDocument": {"uri": uri(f)}, "position": {"line": u[1], "character": u[2]}})  # waits for the parse
    _, m = c.request("textDocument/references", {"textDocument": {"uri": uri(u[0])}, "position": {"line": u[1], "character": u[2]}, "context": {"includeDeclaration": True}})
    got = {(r["uri"].replace("file://", ""), r["range"]["start"]["line"], r["range"]["start"]["character"]) for r in m.get("result") or []}
    wrong = sorted(g for g in got if g in truth and truth[g] != t)
    miss = sorted(uses[t] - got)
    R.append([t, kind[t], list(u), len(got), wrong, miss, t in got])
    for f in op: c.notify("textDocument/didClose", {"textDocument": {"uri": uri(f)}})
json.dump(R, open(out, "w")); print(binp, "symbols", len(R), "alive", c.proc.poll(), "%.0fs" % (time.time()-t0)); c.proc.kill()
