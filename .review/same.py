"""same.py NAME main=BIN pr=BIN [--files=40] [--per=40] : every other feature, same places, answers compared; definitions judged with slang."""
import collections, json, os, random, subprocess, sys
import srv, corp
from srv import rd, uri, path
BASE = os.environ.get("BASE", "/tmp/c"); PY = os.environ.get("PYSLANG", "/tmp/v/bin/python"); HERE = os.path.dirname(os.path.abspath(__file__)); name = sys.argv[1]; B = [a.split("=") for a in sys.argv[2:] if a[0] != "-"]; o = dict(a[2:].split("=") for a in sys.argv if a.startswith("--")); rnd = random.Random(int(o.get("seed", 5)))
os.makedirs("out", exist_ok=True); fl = "out/%s.f" % name; open(fl, "w").write(corp.filelist(name, BASE)); T = {"refs": {}, "decls": {}}
if name != "ot": subprocess.run([PY, HERE+"/truth.py", "out/%s.t.json" % name, "out/%s.e.json" % name, fl], check=True); T = json.load(open("out/%s.t.json" % name))
root = str(srv.rootdir(name, BASE)); fs = [str(f) for f in corp.project(name, BASE)[2] if str(f).startswith(root) and 300 < f.stat().st_size < 200000]; fs = rnd.sample(fs, min(len(fs), int(o.get("files", 40)))); Q = []
for f in fs:
    I = srv.idents(f); Q += [(f, l, c) for l, c, w in rnd.sample(I, min(len(I), int(o.get("per", 40))))]
A = {}
for lab, b in B:
    s = srv.S(b, name, BASE, "/tmp/w-%s-%s" % (lab, name)); s.idle(5); R = {}
    for f in fs:
        s.do_open(f); s.idle(.6); n = rd(f).count("\n")
        R["inlayHint", f] = s.c.request("textDocument/inlayHint", {"textDocument": {"uri": uri(f)}, "range": {"start": {"line": 0, "character": 0}, "end": {"line": n, "character": 0}}})[1].get("result")
        for k in ("documentSymbol", "foldingRange"): R[k, f] = s.c.request("textDocument/" + k, {"textDocument": {"uri": uri(f)}})[1].get("result")
        for _ in range(40):
            d = s.c.request("workspace/executeCommand", {"command": "lazyverilog.diagram", "arguments": [uri(f), 160, 1]})[1]
            if not (d.get("result") or {}).get("pending"): break
            s.idle(.2)
        R["diagram", f] = [d.get("result"), d.get("error")]
        for g, l, c in Q:
            if g == f:
                for k, p in (("definition", 1), ("hover", 1), ("documentHighlight", 1), ("completion", 2), ("signatureHelp", 2)): R[k, f, l, c] = s.c.request("textDocument/" + k, s.at(f, l, c + p))[1].get("result")
        s.close(f)
    A[lab] = R; s.kill()
a, b = (A[x[0]] for x in B); tot = collections.Counter(); ex = collections.defaultdict(list)
def right(k, r):
    g = T["refs"].get("%s\t%d\t%d" % k[1:]); 
    if not g or len(g) != 1: return "?"
    r = (r or [None])[0] if isinstance(r, list) else r
    if not r: return "none"
    d = "%s\t%d\t%d" % (path(r["uri"]), r["range"]["start"]["line"], r["range"]["start"]["character"]); return "right" if T["decls"].get(d) == g[0] else "wrong"
for k in a:
    same = json.dumps(a[k], sort_keys=True) == json.dumps(b[k], sort_keys=True); tot[k[0], "same" if same else "DIFFERENT"] += 1
    if k[0] == "definition":
        x = right(k, a[k]), right(k, b[k]); tot["definition main->pr", *x] += x[0] != x[1]
    if not same: ex[k[0]].append((os.path.basename(k[1]), *k[2:], rd(k[1]).split("\n")[k[2]].strip()[:100] if len(k) > 2 else "", right(k, a[k]) + "->" + right(k, b[k]) if k[0] == "definition" else "", json.dumps(a[k])[:200], json.dumps(b[k])[:200]))
print("SAME", name, {k: v for k, v in sorted(tot.items()) if v})
for k in ex: print("  ##", k); [print("    ", *x) for x in ex[k][:14]]
