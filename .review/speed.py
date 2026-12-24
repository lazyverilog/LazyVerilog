"""speed.py NAME main=BIN pr=BIN [--n=80] : how long references / prepareRename / rename take and what other requests wait."""
import collections, json, os, random, sys, time
import srv, corp
from srv import rd, uri
BASE = os.environ.get("BASE", "/tmp/c"); name = sys.argv[1]; B = [a.split("=") for a in sys.argv[2:] if a[0] != "-"]; N = int(next((a[4:] for a in sys.argv if a.startswith("--n=")), 80)); rnd = random.Random(31)
root = str(srv.rootdir(name, BASE)); fs = [f for f in corp.project(name, BASE)[2] if str(f).startswith(root) and 200 < f.stat().st_size < 300000]
cnt = collections.Counter(); where = {}
for f in fs:
    for l, c, w in srv.idents(f):
        cnt[w] += 1; where.setdefault(w, []).append((str(f), l, c)) if cnt[w] < 400 else None
rand = []
while len(rand) < N:
    I = srv.idents(rnd.choice(fs)) if 0 else None; f = rnd.choice(fs); I = srv.idents(f)
    if I: l, c, w = rnd.choice(I); rand.append(("random", str(f), l, c, w))
common = [("common", *rnd.choice(where[w]), w) for w, _ in cnt.most_common(70) if len(w) > 1][:40]; Q = rand + common
pct = lambda v: "median %.0f 90%% %.0f max %.0f" % (sorted(v)[len(v)//2], sorted(v)[len(v)*9//10], max(v)) if v else "-"
def late(s, wait):
    """sends nothing; reply arrival of ids"""
sv = {}; res = {}
for lab, b in B:
    s = srv.S(b, name, BASE, "/tmp/w-%s-%s" % (lab, name)); t = s.idle(5); print("SPEED", name, lab, "start idle after %.1f s, rss %d MB" % (t, s.rss()), flush=True); R = []
    for i, (w, f, l, c, nm) in enumerate(Q):
        s.do_open(f); s.idle(.4)
        r1, x = s.refs(f, l, c+1); h1, _ = s.c.request("textDocument/documentHighlight", s.at(f, l, c+1)); p1, ok, err = s.prepare(f, l, c+1); r2, e, err2 = s.rename(f, l, c+1); R.append((w, nm, os.path.basename(f), l+1, r1, p1, r2, len(x), len(e), err2[:110], h1)); s.close(f)
    for w in ("random", "common"):
        v = [r for r in R if r[0] == w]; print("  ", w, "references", pct([r[4] for r in v]), "| prepareRename", pct([r[5] for r in v]), "| rename right after", pct([r[6] for r in v]), "| highlight", pct([r[10] for r in v]), "| over 0.5 s", sum(r[5] > 500 for r in v), "over 1 s", sum(r[5] > 1000 for r in v), "over 3 s", sum(r[5] > 3000 for r in v), "of", len(v), flush=True)
    res[lab] = R; sv[lab] = (s, b); print("   rss after", s.rss(), "MB", flush=True)
slow = sorted(range(len(Q)), key=lambda i: -res[B[-1][0]][i][4])[:8]
for i in sorted(range(len(Q)), key=lambda i: -res[B[-1][0]][i][5])[:12]: print("   slow", *["%s: refs %.0f prepare %.0f n %d edits %d %s |" % (lab, r[4], r[5], r[7], r[8], r[9]) for lab, _ in B for r in [res[lab][i]]], *Q[i][4:5], os.path.basename(Q[i][1]), Q[i][2]+1, flush=True)
for lab, (s, b) in sv.items():
    c = s.c
    def post(m, p): c.next_id += 1; c.send({"jsonrpc": "2.0", "id": c.next_id, "method": m, "params": p}); return c.next_id, time.perf_counter()
    def wait(i, t0, cap=120):
        with c.cv: c.cv.wait_for(lambda: i in c.responses or c.eof, cap); a = c.responses.pop(i, None)
        return (a[0] - t0) * 1000 if a else -1
    for i in slow[:5]:
        _, f, l, col, nm = Q[i]; g = str(rnd.choice(fs)); s.do_open(f); s.do_open(g); s.idle(1); I = srv.idents(g) or [(0, 0, "")]; x, y, _ = rnd.choice(I); out = {}
        for what, m in (("references", "textDocument/references"), ("prepareRename", "textDocument/prepareRename")):
            a = post(m, dict(s.at(f, l, col+1), context={"includeDeclaration": True})); time.sleep(.03); s.change(g, rd(g) + "\n// x%d\n" % len(out)); q = [(k, *post("textDocument/" + k, s.at(g, x, y+1))) for k in ("completion", "hover", "definition")]; w = {k: round(wait(j, t)) for k, j, t in q}; out[what] = (round(wait(*a)), w); s.idle(1)
        # five times the same question, each withdrawn at once, then a completion
        ids = []
        for _ in range(5): a = post("textDocument/references", dict(s.at(f, l, col+1), context={"includeDeclaration": True})); c.notify("$/cancelRequest", {"id": a[0]}); ids.append(a)
        z = post("textDocument/completion", s.at(g, x, y+1)); out["completion after 5 cancelled references"] = round(wait(*z)); err = 0
        for a in ids: err += wait(*a) < 0
        out["unanswered"] = err; print("   WAIT", lab, nm, out, flush=True); s.close_all(); s.idle(.5)
    r0 = s.rss(); _, f, l, col, nm = Q[slow[0]]; s.do_open(f); s.idle(1); v = []
    for k in range(25): s.refs(f, l, col+1); s.change(f, rd(f) + "\n//%d" % k); s.idle(.3); s.prepare(f, l, col+1); v.append(s.rss())
    print("   MEMORY", lab, nm, "rss before", r0, "after 1,5,10,25 rounds", v[0], v[4], v[9], v[24], flush=True); s.kill()
