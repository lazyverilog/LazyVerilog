"""score.py NAME out/base*.json -- out/head*.json"""
import json, sys, re, collections
i = sys.argv.index("--"); name = sys.argv[1]
def load(fs):
    d = {"def": {}, "sig": {}}
    for f in fs:
        j = json.load(open(f))
        for k in d:
            for r in j[k]: d[k][tuple(r[:3])] = r[3:]
    return d
srcs = {}
B, H = load(sys.argv[2:i]), load(sys.argv[i+1:])
def vdef(r):
    want, got = r[2], r[3]
    if got is None: return "none"
    if want[3]: return "macro"          # declared by a macro: position not comparable
    if want[0] in (".", ""): return "WRONG"   # a built-in has no source
    if got[:2] == want[:2]: return "right"
    line = open_line(got)                      # the prototype of the body slang points at
    if got[0] == want[0] and re.search(r"\b(extern|pure)\b.*\b" + re.escape(r[0]) + r"\b", line): return "right"
    return "WRONG"
def open_line(got):
    try: return src(got[0], got[1], 400)
    except Exception: return ""
def vsig(r):
    got = r[3]
    if got is None: return "none"
    names = [re.sub(r"\s*(\[[^\]]*\]\s*)*(=.*)?$", "", p, flags=re.S).split()[-1:] for p in got[1]]
    names = [n[0] if n else "" for n in names]
    return "right" if names == r[1] else "WRONG"
def src(f, l, n=110):
    if f not in srcs: srcs[f] = open(f, errors="replace").read().split("\n")
    return srcs[f][l].strip()[:n]
for k, v in (("def", vdef), ("sig", vsig)):
    t = collections.Counter(); ex = collections.defaultdict(list)
    for key in H[k]:
        if key not in B[k]: continue
        a, b = v(B[k][key]), v(H[k][key]); t[(a, b)] += 1
        if a != b or b == "WRONG": ex[(a, b)].append(key)
    print(f"== {name} {k}: main -> PR"); 
    for q, n in t.most_common(): print(f"   {q[0]:>6} -> {q[1]:<6} {n}")
    for q in ex:
        if q[1] == "right": continue
        print(f"-- {q[0]} -> {q[1]} ({len(ex[q])})")
        for key in ex[q][:: max(1, len(ex[q])//25)][:28]:
            h, b = H[k][key], B[k][key]
            short = lambda x: x and (x[0].split("/")[-1], *x[1:]) if k == "def" else x and x[0][:110]
            print(f"   {key[0].split('/')[-1]}:{key[1]+1}:{key[2]} `{h[0]}` | {src(key[0], key[1])}\n       want {(h[2] and (h[2][0].split('/')[-1], h[2][1]+1)) if k=='def' else h[1]} main {short(b[3])} PR {short(h[3])}")
