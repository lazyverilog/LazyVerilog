"""dask.py TRUTH N MAIN NEW [OLD] -- list args : go-to-definition and signature help at places slang knows, each build against slang"""
import json, os, pathlib, random, re, statistics, sys, tempfile, time, collections
sys.path.insert(0, "tools")
from lsp_client import Client
from urllib.parse import unquote
T = json.load(open(sys.argv[1])); N = int(sys.argv[2]); d = sys.argv.index("--"); bins = sys.argv[3:d]; a = open(sys.argv[d+1]).read().split("\n")[:-1]
if a and a[0][:1] == "@": a = open(a[0][1:]).read().split("\n")
i = a.index("--"); incs, files = a[:i], a[i+1:]; opens = files
if "++" in files: j = files.index("++"); files, opens = files[:j], files[j+1:]
rd = lambda f: open(f, encoding="utf-8", errors="replace", newline="").read()
by = collections.defaultdict(list); O = set(map(str, opens))
for k, e in T.items():
    f, l, c = k.split("\t")
    if f in O: by[f].append((int(l), int(c), e))
R = random.Random(4); fs = sorted(by); R.shuffle(fs); fs = fs[:60]; allp = [(f, *p) for f in fs for p in by[f]]
calls = [p for p in allp if p[3]["kind"] in ("call", "new")]; vals = [p for p in allp if p[3]["kind"] not in ("call", "new")]
P = R.sample(calls, min(N, len(calls))) + R.sample(vals, min(N//3, len(vals))); P.sort(key=lambda p: (p[0], p[1], p[2])); A = {}
S = os.environ["S"]+"/tid"; os.makedirs(S, exist_ok=True)
def u16(s, b): return len(s.encode()[:b].decode(errors="replace").encode("utf-16-le"))//2
def run(b):
    os.environ["XDG_CACHE_HOME"] = os.environ["LOCALAPPDATA"] = tempfile.mkdtemp(dir=S)
    root = pathlib.Path(tempfile.mkdtemp(dir=S)); (root/"lazyverilog.toml").write_text('[design]\nvcode = "p.f"\n'); (root/"p.f").write_text("\n".join("+incdir+"+x for x in incs)+"\n"+"\n".join(files)+"\n")
    c = Client([os.path.abspath(b)], str(root), capture_stderr=True, keep_notifications=False); c.request("initialize", {"processId": None, "rootUri": root.as_uri(), "capabilities": {}}); c.notify("initialized", {})
    L = {}; ms = collections.defaultdict(list); out = []
    for f in fs: L[f] = rd(f); c.notify("textDocument/didOpen", {"textDocument": {"uri": pathlib.Path(f).as_uri(), "languageId": "systemverilog", "version": 1, "text": L[f]}})
    time.sleep(4); c.wait_quiet(5, 400); L = {f: t.split("\n") for f, t in L.items()}
    for f, l, k, e in P:
        u = pathlib.Path(f).as_uri(); t, m = c.request("textDocument/definition", {"textDocument": {"uri": u}, "position": {"line": l, "character": u16(L[f][l], k)}}, timeout=60); ms["def"].append(t); r = m.get("result") or []
        r = r if isinstance(r, list) else [r]; g = [[unquote(x["uri"])[8 if os.name=="nt" else 7:], x["range"]["start"]["line"], x["range"]["start"]["character"]] for x in r]; s = None
        if e["paren"] and e["names"] and max(map(len, e["names"])) and e["paren"][0] == f:
            t, m = c.request("textDocument/signatureHelp", {"textDocument": {"uri": u}, "position": {"line": e["paren"][1], "character": u16(L[f][e["paren"][1]], e["paren"][2])+1}}, timeout=60); ms["sig"].append(t); q = m.get("result") or {}
            s = [x["label"] for x in q.get("signatures", [])][q.get("activeSignature") or 0:][:1]
        out.append((g, s))
    print("DASK", b, len(P), {k: "median %.2f p95 %.1f max %.0f ms" % (statistics.median(v), sorted(v)[int(.95*len(v))], max(v)) for k, v in ms.items()}, "alive", c.proc.poll() is None, flush=True); c.proc.kill(); return out
for b in bins: A[b] = run(b)
def jd(g, e):
    if not g: return "none"
    return "right" if any(x in e["defs"] for x in g) or any(x[0] == y[0] and y[1] <= x[1] <= y[2] for x in g for y in e["cls"]) else "other"
def js(s, e):
    if s is None: return "-"
    if not s: return "none"
    ok = [all(re.search(r"\b%s\b" % re.escape(n), s[0]) for n in ns) and s[0].count(",") >= len(ns)-1 for ns in e["names"]]
    return "right" if all(ok) else "depends" if any(ok) else "other"
for w, jf, ix in (("DEF", jd, 0), ("SIG", js, 1)):
    n = collections.Counter(); ex = []
    for p, *r in zip(P, *(A[b] for b in bins)):
        v = tuple(jf(x[ix], p[3]) for x in r); n[(p[3]["kind"],)+v] += v[0] != "-"
        if v[0] != "-" and len({str(x[ix]) for x in r}) > 1: ex.append((v[0] == "right" and v[1] != "right", v, p, [x[ix] for x in r]))
    print("RESULT", w, "(kind, " + ", ".join(os.path.basename(b) for b in bins) + ")", *(f"\n     {k} {c}" for k, c in sorted(n.items()) if c)); ex.sort(key=lambda x: (not x[0], x[1][1] == "right"))
    print("  changed", len(ex), "LOST", sum(x[0] for x in ex))
    for lost, v, p, r in ex: print("   ", "LOST" if lost else "chg ", v, os.path.basename(p[0]), p[1]+1, p[3]["name"], "|", rd(p[0]).split("\n")[p[1]].strip()[:100], "|", *(str(x).replace(os.environ["S"]+"/c/", "")[:170] for x in r[:2]), "| slang", str(p[3]["defs"][:2]).replace(os.environ["S"]+"/c/", ""))
