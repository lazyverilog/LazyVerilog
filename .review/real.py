"""real.py NAME N SEED main=BIN pr=BIN : N random renames per build, applied and elaborated with slang."""
import collections, json, multiprocessing as mp, os, pathlib, random, shutil, subprocess, sys, time
import srv, corp
from srv import S, rd
BASE = os.environ.get("BASE", "/tmp/c"); PY = os.environ.get("PYSLANG", "/tmp/v/bin/python"); HERE = os.path.dirname(os.path.abspath(__file__)); SHM = os.environ.get("SHM", "/dev/shm/w")
name, N, seed = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]); B = [a.split("=") for a in sys.argv[4:]]; os.makedirs("out", exist_ok=True)
fl = "out/%s.f" % name; open(fl, "w").write(corp.filelist(name, BASE)); tj = "out/%s.t.json" % name
subprocess.run([PY, HERE+"/truth.py", tj, "out/%s.e.json" % name, fl], check=True); T = json.load(open(tj)); refs, decls, kind = T["refs"], T["decls"], T["kind"]
root = str(srv.rootdir(name, BASE)) + "/"; rnd = random.Random(seed)
uses = collections.defaultdict(set)
for k, g in refs.items():
    for x in g: uses[x].add(k)
for d, g in decls.items(): uses[g].add(d)
K = lambda k: (k.split("\t")[0], int(k.split("\t")[1]), int(k.split("\t")[2]))
def word(f, l, c):
    import re
    try: m = re.match(r"[A-Za-z_]\w*", rd(f).split("\n")[l][c:])
    except Exception: return ""
    return m.group() if m else ""
mine = lambda f: f.startswith(root) and os.path.getsize(f) < 400000
def good(k):
    f, l, c = K(k); w = word(f, l, c); return mine(f) and w and w not in srv.KW and rd(f).split("\n")[l].isascii()
places = [k for k in refs if len(refs[k]) == 1 and good(k)]; groups = [g for g, u in uses.items() if kind.get(g) != "macro" and any(good(k) for k in u) and not any(kind.get(k) == "macro" for k in u)]
fs = [f for f in corp.project(name, BASE)[2] if mine(str(f))]; Q = []
while len(Q) < N:
    t = len(Q) % 3
    if t == 0: k = rnd.choice(places); q = ("place", *K(k))
    elif t == 1: g = rnd.choice(groups); k = rnd.choice(sorted(x for x in uses[g] if good(x))); q = ("group", *K(k))
    else:
        f = str(rnd.choice(fs)); I = idents = srv.idents(f)
        if not I: continue
        l, c, w = rnd.choice(I); q = ("any", f, l, c)
    f, l, c = q[1:]; k = "%s\t%d\t%d" % (f, l, c); g = (refs.get(k) or [decls.get(k)])[0]
    more = [x for x in sorted({K(u)[0] for u in uses.get(g, ())}) if mine(x) and x != f]; more = rnd.sample(more, min(25, len(more))) if rnd.random() < .34 else []
    Q.append((q[0], f, l, c, word(f, l, c), g, more))
def ask(b):
    lab, bn = b; s = S(bn, name, BASE, "/tmp/w-%s-%s" % (lab, name)); s.idle(4); R = []
    for w, f, l, c, nm, g, more in Q:
        for x in [f] + more: s.do_open(x)
        s.idle(.3)
        try:
            rf, rl = s.refs(f, l, c + 1); s.change(f, rd(f)); s.idle(.3)
            pm, po, pe = s.prepare(f, l, c + 1); rm, e, err = s.rename(f, l, c + 1); n = 0
            while "still being read" in err + pe and n < 5: n += 1; time.sleep(1); pm, po, pe = s.prepare(f, l, c+1); rm, e, err = s.rename(f, l, c + 1)
        except Exception as x: R.append({"dead": repr(x)}); s.kill(); s = S(bn, name, BASE, "/tmp/w-%s-%s" % (lab, name)); s.idle(4); continue
        R.append({"e": e, "err": err, "perr": pe, "prep": po, "ms": [rf, pm, rm], "retries": n, "refs": len(rl)}); s.close_all()
    print("SERVER", lab, name, "rss MB", s.rss(), flush=True); s.kill(); return R
tree = None
def init():
    global tree
    tree = SHM + str(os.getpid()); src = [x for x in {"uvm", root[len(BASE)+1:-1]}]
    for r in src:
        for f in pathlib.Path(BASE, r).rglob("*"):
            if f.suffix in (".sv", ".svh", ".vh", ".svi", ".v") and f.is_file(): d = tree + str(f); os.makedirs(os.path.dirname(d), exist_ok=True); shutil.copy(f, d)
    open(tree + "/f", "w").write(open(fl).read().replace(BASE + "/", tree + BASE + "/"))
def elab(ed):
    by = collections.defaultdict(list)
    for f, l, a, b in ed: by[f].append((l, a, b))
    bad = [f for f in by if not os.path.exists(tree + f)]
    if bad: return ["edit in a file not of the project " + bad[0]]
    for f, x in by.items():
        L = rd(f).split("\n")
        for l, a, b in sorted(x, reverse=True): L[l] = L[l][:a] + "zz_new_301" + L[l][b:]
        open(tree + f, "w", newline="").write("\n".join(L))
    try:
        p = subprocess.run([PY, HERE+"/truth.py", "-", tree + "/e", tree + "/f"], capture_output=True, text=True, timeout=600)
        r = [[a, x.replace(tree, ""), y] for a, x, y in json.load(open(tree + "/e"))] if p.returncode == 0 else ["CRASH " + p.stderr[-200:]]
    except Exception as x: r = ["CRASH " + repr(x)]
    for f in by: shutil.copy(f, tree + f)
    return r
if __name__ == "__main__":
    with mp.get_context("fork").Pool(len(B)) as p: A = p.map(ask, B, 1)
    sets = {tuple(map(tuple, r["e"])) for a in A for r in a if r.get("e")}; sets = sorted(sets); ctl = []
    for s in rnd.sample([s for s in sets if len(s) > 1], min(40, sum(len(s) > 1 for s in sets))): i = rnd.randrange(len(s)); ctl.append(s[:i] + s[i+1:])
    with mp.get_context("fork").Pool(4, init) as p: E = p.map(elab, [()] + sets + ctl, 1)
    base = {tuple(x) for x in E[0]}; new = lambda e: [x for x in e if isinstance(x, str) or tuple(x) not in base]
    res = {s: new(e) for s, e in zip(sets, E[1:])}; print("CONTROL", name, "one edit left out: errors in", sum(bool(new(e)) for e in E[1+len(sets):]), "of", len(ctl), "| base errors", len(base))
    st = lambda f: os.path.basename(f)
    out = []; tot = collections.defaultdict(collections.Counter); ex = collections.defaultdict(list)
    for i, q in enumerate(Q):
        w, f, l, c, nm, g, more = q; u = {K(x) for x in uses.get(g, ())}; u = {x for x in u if word(*x) == nm}; cl = []
        for a in A:
            r = a[i]; e = r.get("e") or []; es = {tuple(x[:3]) for x in e}; note = ""
            if "dead" in r: k = "DEAD"; note = r["dead"]
            elif not e: k = "refused" if r["err"] else "nothing"; note = r["err"]
            else:
                ers = res[tuple(map(tuple, e))]; miss = sorted(u - es) if g else []
                wrong = [x for x in es for kk in ["%s\t%d\t%d" % x] if g and (kk in refs and g not in refs[kk] or kk in decls and decls[kk] != g)]
                k = "+".join([x for x, y in (("wrong", wrong), ("partial", miss), ("errors", ers)) if y]) or "complete"
                note = "; ".join(["%s %s" % (n, [(st(x[0]), x[1]+1) for x in y[:3]] if n != "errors" else y[:2]) for n, y in (("wrong", wrong), ("missed", miss), ("errors", ers)) if y])
                if any(word(*x[:3]) != nm for x in e): k = "OTHERTEXT+" + k
                if (f, l, c) not in es: k += "+notcursor"
            cl.append(k); tot[w, bool(more)][A.index(a), k] += 1
            ag = "prepare/rename disagree" if "dead" not in r and bool(r["err"]) != bool(r["perr"]) else ""
            if ag: tot["agree", False][A.index(a), ag] += 1
            out.append({"q": q, "b": B[A.index(a)][0], "k": k, "note": note, "ms": r.get("ms"), "n": len(e), "kind": kind.get(g), "retries": r.get("retries"), "perr": r.get("perr"), "refs": r.get("refs")})
        ex[tuple(cl)].append((nm, kind.get(g), st(f), l+1, c+1, "open" if more else "alone", [x["n"] for x in out[-len(A):]], [x["note"][:260] for x in out[-len(A):]]))
    json.dump(out, open("out/real-%s-%d.json" % (name, seed), "w"))
    print("REAL", name, seed, [b[0] for b in B])
    for k in sorted(tot, key=str): print("  ", k, dict(sorted(tot[k].items())))
    for i, b in enumerate(B):
        c = collections.Counter(); [c.update({x["k"]: 1}) for x in out if x["b"] == b[0]]; print("TOTAL", name, b[0], dict(c))
        for j, m in enumerate(("references", "prepareRename", "rename after it")):
            v = sorted(x["ms"][j] for x in out if x["b"] == b[0] and x["ms"]); print("  MS", b[0], m, "median %.0f 90%% %.0f 99%% %.0f max %.0f" % (v[len(v)//2], v[len(v)*9//10], v[len(v)*99//100], v[-1]))
    for k, v in sorted(ex.items(), key=lambda x: -len(x[1])):
        print("  ##", k, len(v))
        if k[-1] == "complete" : continue
        for x in v[:(60 if k[-1] not in ("refused",) or k[0] == "complete" else 25)]: print("     ", *x)
