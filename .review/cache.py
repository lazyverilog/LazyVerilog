"""cache.py NAME main=BIN pr=BIN : a cache folder used by one build, then by the other, then by the first again; the answers against those from an empty one."""
import json, os, random, shutil, sys
import srv, corp
from srv import rd
name = sys.argv[1]; B = dict(a.split("=") for a in sys.argv[2:]); rnd = random.Random(3); root = str(srv.rootdir(name, "/tmp/c")); fs = [str(f) for f in corp.project(name, "/tmp/c")[2] if str(f).startswith(root) and 300 < f.stat().st_size < 100000]; Q = []
for f in rnd.sample(fs, 25): I = srv.idents(f); Q += [(f, l, c) for l, c, _ in rnd.sample(I, min(8, len(I)))]
def go(k, w, keep):
    s = srv.S(B[k], name, "/tmp/c", w, keep=keep, env="LAZYVERILOG_TRACE_PERF=1"); t = s.idle(4); r = []
    for f, l, c in Q: s.do_open(f); s.idle(.3); r.append((s.refs(f, l, c+1)[1], s.c.request("textDocument/definition", s.at(f, l, c+1))[1].get("result"))); s.close(f)
    s.kill(); n = sum(len([x for x in y if x.endswith(".idx")]) for _, _, y in os.walk(w)); return r, t, n
cold = {k: go(k, "/tmp/w-cc-" + k, False) for k in B}
for seq in (["main", "pr", "main", "pr"], ["pr", "pr", "main"]):
    shutil.rmtree("/tmp/w-c", ignore_errors=True)
    for i, k in enumerate(seq): r, t, n = go(k, "/tmp/w-c", True); print("CACHE", name, "->".join(seq[:i+1]), "answers other than from an empty cache:", sum(json.dumps(a) != json.dumps(b) for a, b in zip(r, cold[k][0])), "of", len(Q), "| idle %.1f s, cold %.1f s | cache files %d" % (t, cold[k][1], n), flush=True)
