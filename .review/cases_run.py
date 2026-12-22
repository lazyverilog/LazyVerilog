import concurrent.futures as cf, json, os, pathlib, re, sys, tempfile, time
sys.path.insert(0, "tools"); sys.path.insert(0, ".review")
from lsp_client import Client
import importlib
CASES = {}
for mod in sys.argv[1].split(","): CASES.update(importlib.import_module(mod).CASES)
MK = re.compile(r"/\*(s:[^*]*?|d\w|D\w|r\w|=\w)\*/")
def parse(t):
    out, ps, at = "", [], 0
    for m in MK.finditer(t):
        out += t[at:m.start()]; ps.append((len(out), m.group(1))); at = m.end()
    return out + t[at:], ps
def lc(t, o): return t.count("\n", 0, o), o - (t.rfind("\n", 0, o) + 1)
def run(binp, name, crlf):
    k = CASES[name]; root = pathlib.Path(tempfile.mkdtemp(prefix="lvr"))
    P = {}
    for f, t in k["files"].items():
        if crlf: t = t.replace("\n", "\r\n")
        P[f] = parse(t)
    ed = k["edit"] or {}
    (root/"lazyverilog.toml").write_text('[design]\nvcode = "p.f"\n')
    (root/"p.f").write_text("\n".join(["+incdir+"+d for d in sorted({os.path.dirname(f) for f in P if "/" in f})] + [f for f in P if "/" not in f or not f.endswith(".svh")]) + "\n")
    disk = {f: (t if f not in ed else t) for f, (t, _) in P.items()}
    for f, t in disk.items(): ((root/f).parent.mkdir(parents=True, exist_ok=True), (root/f).write_bytes(t.encode()))
    c = Client([os.path.abspath(binp)], str(root), capture_stderr=True)
    c.request("initialize", {"processId": None, "rootUri": root.as_uri(), "capabilities": {}}); c.notify("initialized", {})
    op = k["open"] or list(P); U = {f: (root/f).as_uri() for f in P}
    for f in op: c.notify("textDocument/didOpen", {"textDocument": {"uri": U[f], "languageId": "systemverilog", "version": 1, "text": disk[f]}})
    time.sleep(1.0); c.wait_quiet(1.0, 20)
    for f, (a, b) in ed.items():
        t = P[f][0]; assert a in t; P[f] = (t.replace(a, b), P[f][1])
        c.notify("textDocument/didChange", {"textDocument": {"uri": U[f], "version": 2}, "contentChanges": [{"text": P[f][0]}]})
    if ed and os.environ.get("SETTLE"): time.sleep(float(os.environ["SETTLE"]))
    res = []; exp = {}; D = {}
    for f, (t, ps) in P.items():
        for o, m in ps:
            if m[0] == "D": D[m[1]] = (f, *lc(t, o))
            if m[0] in "r=": exp.setdefault(m[1], set()).add((f, *lc(t, o)))
    back = {u: f for f, u in U.items()}
    def pp(f, o): l, ch = lc(P[f][0], o); return {"textDocument": {"uri": U[f]}, "position": {"line": l, "character": ch}}
    try:
      for f, (t, ps) in P.items():
        n = 0
        for o, m in ps:
            where = f"{f}:{lc(t,o)[0]+1}"
            if m[0] == "s":
                n += 1; want = m[2:]; _, r = c.request("textDocument/signatureHelp", pp(f, o), 20); r = r.get("result")
                got = f'{r["signatures"][0]["label"]}|{r.get("activeParameter",0)}' if r and r.get("signatures") else "none"
                part, _, act = want.partition("|"); ok = got == "none" if want == "none" else part in got and got.endswith("|" + act)
                res.append((f"{where}#{n} sig", "ok" if ok else ("NONE" if got == "none" else "WRONG"), want, got))
            elif m[0] == "d":
                _, r = c.request("textDocument/definition", pp(f, o), 20); r = r.get("result")
                if isinstance(r, list): r = r[0] if r else None
                got = r and (back.get(r["uri"], r["uri"]), r["range"]["start"]["line"], r["range"]["start"]["character"])
                res.append((where + " def", "ok" if got == D[m[1]] else ("NONE" if not got else "WRONG"), D[m[1]], got))
            elif m[0] == "r":
                _, r = c.request("textDocument/rename", {**pp(f, o), "newName": "zz_new"}, 20); err = r.get("error"); r = r.get("result") or {}
                got = {(back.get(u, u), e["range"]["start"]["line"], e["range"]["start"]["character"]) for u, es in (r.get("changes") or {}).items() for e in es}
                w = exp[m[1]]; extra, miss = sorted(got - w), sorted(w - got)
                res.append((where + " rename", "ok" if got == w else ("WRONG" if extra else "NONE" if not got else "PARTIAL"), f"{len(w)} edits", f"extra {extra} missing {miss} {err or ''}"))
    except Exception as e: res.append(("exception", "WRONG", "", repr(e) + str(c.stderr_tail[-300:])))
    if c.proc.poll() is not None: res.append(("server died", "WRONG", "", str(c.stderr_tail[-300:])))
    c.proc.kill()
    return name, crlf, res
jobs = [(b, n, x) for n in CASES for x in (False, True) for b in ("bins/lsp-base", "bins/lsp-head")]
with cf.ThreadPoolExecutor(int(os.environ.get("J","4"))) as ex: R = list(ex.map(lambda j: (j[0], run(*j)), jobs))
T = {}
for b, (n, x, res) in R: T.setdefault((n, x), {})[b[-4:]] = res
for (n, x), d in T.items():
    if x:  # CRLF: print only when it differs from LF
        if [r[1] for r in d["head"]] == [r[1] for r in T[(n, False)]["head"]]: continue
        n += " [CRLF]"
    print("##", n)
    for h, b in zip(d["head"], d["base"]):
        flag = "" if h[1] == "ok" else ("  <<<<<< REGRESSION" if b[1] == "ok" else "  <<")
        print(f"   {h[0]}: main {b[1]:<7} PR {h[1]:<7}{flag}" + ("" if h[1] == "ok" else f"\n        want {h[2]}\n        PR   {h[3]}\n        main {b[3]}"))
