"""sweep.py BIN ORACLE OUT SHARD NSHARDS MAXFILES incdir... -- file...   (project = those files)"""
import json, pathlib, re, sys, tempfile, time, collections, os, random
sys.path.insert(0, "tools")
from lsp_client import Client
i = sys.argv.index("--")
binp, oracle, out, shard, nsh, maxf = sys.argv[1:7]
shard, nsh, maxf = int(shard), int(nsh), int(maxf)
incs, files = sys.argv[7:i], sys.argv[i+1:]
o = json.load(open(oracle))
root = pathlib.Path(tempfile.mkdtemp())
(root/"lazyverilog.toml").write_text('[design]\nvcode = "project.f"\n')
(root/"project.f").write_text("\n".join("+incdir+"+d for d in incs)+"\n"+"\n".join(files)+"\n")
c = Client([os.path.abspath(binp)], str(root), capture_stderr=True)
c.request("initialize", {"processId": None, "rootUri": root.as_uri(), "capabilities": {}})
c.notify("initialized", {})
byfile = collections.defaultdict(lambda: ([], []))
for r in o["refs"]: byfile[r[0]][0].append(r)
for r in o["calls"]: byfile[r[0]][1].append(r)
# files outside the project's root have no toml above them: give them one
uri = lambda f: pathlib.Path(f).as_uri()
names = sorted(byfile)
if maxf and len(names) > maxf:
    random.Random(7).shuffle(names); names = sorted(names[:maxf])
mine = names[shard::nsh]
def opn(f):
    t = open(f, encoding="utf-8", errors="replace", newline="").read()
    c.notify("textDocument/didOpen", {"textDocument": {"uri": uri(f), "languageId": "systemverilog", "version": 1, "text": t}})
    return t
def cls(f): c.notify("textDocument/didClose", {"textDocument": {"uri": uri(f)}})
opn(mine[0]); time.sleep(3); c.wait_quiet(4, 120)
def D(f, l, ch):
    _, m = c.request("textDocument/definition", {"textDocument": {"uri": uri(f)}, "position": {"line": l, "character": ch}})
    r = m.get("result")
    if isinstance(r, list): r = r[0] if r else None
    if not r: return None
    u = r.get("uri") or r.get("targetUri"); s = (r.get("range") or r.get("targetSelectionRange"))["start"]
    return [u.replace("file://", ""), s["line"], s["character"]]
def warm(n=8):
    k = 0
    for r in byfile[mine[0]][0][:200]:
        if r[5][0] != r[0] and D(r[0], r[1], r[2]): k += 1
        if k >= n: return True
    return False
time.sleep(12); c.wait_quiet(3, 60)
t0 = time.time()
while not warm() and time.time() - t0 < 60: time.sleep(2)
res = {"def": [], "sig": []}
for f in mine:
    if f != mine[0]: opn(f)
    lines = open(f, encoding="utf-8", errors="replace", newline="").read().split("\n")
    for r in byfile[f][0]:
        res["def"].append([r[0], r[1], r[2], r[3], r[4], r[5], D(f, r[1], r[2])])
    for r in byfile[f][1]:
        ln = lines[r[1]]; m = re.match(r"\s*\(", ln[r[2]+len(r[3]):])
        if not m: continue
        ch = r[2] + len(r[3]) + m.end()
        _, m = c.request("textDocument/signatureHelp", {"textDocument": {"uri": uri(f)}, "position": {"line": r[1], "character": ch}})
        s = m.get("result"); lab = None
        if s and s.get("signatures"):
            s = s["signatures"][0]; lab = [s["label"], [p["label"] for p in s.get("parameters") or []]]
        res["sig"].append([r[0], r[1], r[2], r[3], r[4], r[5], lab])
    cls(f)
json.dump(res, open(out, "w"))
print(binp, shard, "files", len(mine), "def", len(res["def"]), "sig", len(res["sig"]), "%.0fs" % (time.time()-t0), "alive", c.proc.poll())
c.proc.kill()
