"""stress.py BIN NAME SECONDS SEED : rename/references/prepareRename while files are opened, edited, broken, closed and requests are cancelled; reports crash, hang, sanitizer output, memory."""
import collections, os, random, sys, time
import srv, corp
from srv import rd, uri
b, name, secs, seed = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]); BASE = os.environ.get("BASE", "/tmp/c"); rnd = random.Random(seed); s = srv.S(b, name, BASE, "/tmp/w-stress-%s-%d" % (name, seed)); c = s.c; print("idle", s.idle(4), flush=True)
root = str(srv.rootdir(name, BASE)); fs = [str(f) for f in corp.project(name, BASE)[2] if str(f).startswith(root) and 200 < f.stat().st_size < 60000]; pend = {}; n = collections.Counter(); t0 = time.time(); cur = {}; worst = 0
def broken(t):
    for _ in range(rnd.randint(1, 4)):
        i = rnd.randrange(len(t) + 1); k = rnd.randrange(6)
        t = t[:i] + t[min(len(t), i + rnd.randint(1, 300)):] if k == 0 else t[:i] + rnd.choice(["(", ")", "begin ", "end ", "class x;", "endclass", "`ifdef Q\n", "`endif\n", "`define M(a) a``_x\n", "\"", "/*", "*/", ".", "::", "`include \"uvm_macros.svh\"\n", "\\", "with {", "}", "\u00e9\U0001F600", "#("]) + t[i:] if k < 5 else t[:i]
    return t
while time.time() - t0 < secs:
    k = rnd.random()
    if k < .1 or not cur: f = rnd.choice(fs); s.do_open(f); cur.setdefault(f, rd(f)); n["open"] += 1
    elif k < .17 and len(cur) > 3: f = rnd.choice(list(cur)); s.close(f); del cur[f]; n["close"] += 1
    elif k < .4: f = rnd.choice(list(cur)); cur[f] = rd(f) if rnd.random() < .35 else broken(cur[f]); s.change(f, cur[f]); n["change"] += 1
    else:
        f = rnd.choice(list(cur)); L = cur[f].split("\n"); I = [(l, m) for l, x in enumerate(L) for m in [x.find(rnd.choice("abcdefim_"))] if m >= 0]; l, col = rnd.choice(I) if I else (0, 0)
        m = rnd.choice(["rename", "prepareRename", "references", "references", "rename", "hover", "completion", "documentHighlight", "definition", "inlayHint"]); c.next_id += 1; i = c.next_id; p = s.at(f, l, col); p.update({"newName": "zz_q", "context": {"includeDeclaration": True}})
        if m == "inlayHint": p = {"textDocument": p["textDocument"], "range": {"start": {"line": 0, "character": 0}, "end": {"line": len(L), "character": 0}}}
        c.send({"jsonrpc": "2.0", "id": i, "method": "textDocument/" + m, "params": p}); pend[i] = (time.time(), m, f, l, col); n[m] += 1
        if rnd.random() < .15: c.notify("$/cancelRequest", {"id": i}); n["cancel"] += 1
    while pend:
        with c.cv:
            for i in [i for i in pend if i in c.responses]: _, r = c.responses.pop(i); w = time.time() - pend.pop(i)[0]; worst = max(worst, w); n["error reply"] += "error" in r
            if c.eof: break
            if len(pend) < 5: break
            c.cv.wait(.5)
        if any(time.time() - x[0] > 240 for x in pend.values()): print("HANG", pend); break
    if c.eof: print("DIED", c.proc.wait(), list(pend.values())[:3], flush=True); break
    if n["open"] % 40 == 0: print("  rss", s.rss(), "MB at", round(time.time() - t0), flush=True)
print("STRESS", name, seed, dict(n), "worst reply %.1f s" % worst, "rss", s.rss(), "MB", "alive", c.proc.poll() is None, flush=True)
if not c.eof:
    s.close_all(); s.idle(3); print("closed all: rss", s.rss())
    try: c.request("shutdown", None, 60); c.notify("exit", None); print("exit code", c.proc.wait(120))
    except Exception as e: print("exit", repr(e)); c.proc.kill()
import re; t = open(s.log, errors="replace").read(); print("log bytes", len(t)); hits = collections.Counter(re.findall(r"(?:SUMMARY|runtime error)[^\n]*", t)); [print("  ", v, k) for k, v in hits.most_common(15)]; i = t.find("ERROR: Address"); print(t[i:i+5000] if i >= 0 else ""); os.makedirs("out", exist_ok=True); open("out/stress-%s-%s-%d.log" % (os.path.basename(b), name, seed), "w").write(t[-3000000:])
