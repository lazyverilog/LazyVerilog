"""reask3.py CORPUS incdir... -- file...  what the sweeps had right before and not now, asked again."""
import json, os, pathlib, re, sys, tempfile, time
sys.path.insert(0, "tools")
from lsp_client import Client
i = sys.argv.index("--"); corp = sys.argv[1]; incs, files = sys.argv[2:i], sys.argv[i+1:]
T = lambda x: tuple(x)
def right(r):
    names = [re.sub(r"\s*(\[[^\]]*\]\s*)*(=.*)?$", "", p, flags=re.S).split()[-1:] for p in r[6][1]] if r[6] else None
    return names is not None and [n[0] if n else "" for n in names] == r[4]
S = {b: {T(r[:3]): r for r in json.load(open(f"out/{corp}-{b}.json"))["sig"]} for b in ("prev", "head")}
sig = [k for k in S["head"] if k in S["prev"] and right(S["prev"][k]) and not right(S["head"][k])]
R = {b: {T(r[0]): r for r in json.load(open(f"out/refs-{corp}-{b}.json"))} for b in ("prev", "head")}
new = lambda k, n: set(map(T, R["head"][k][n])) - set(map(T, R["prev"][k][n]))
refs = [k for k in R["head"] if k in R["prev"] and (new(k, 4) or new(k, 5))]
uses = {}
for r in json.load(open(f"out/{corp}.json"))["refs"]: uses.setdefault(T(r[5][:3]), set()).add(T(r[:3]))
print(f"== {corp}: {len(sig)} signatures and {len(refs)} symbols to ask again")
root = pathlib.Path(tempfile.mkdtemp()); (root/"lazyverilog.toml").write_text('[design]\nvcode = "p.f"\n')
(root/"p.f").write_text("\n".join("+incdir+"+d for d in incs)+"\n"+"\n".join(files)+"\n")
td = lambda f: {"textDocument": {"uri": pathlib.Path(f).as_uri()}}
for b in ("prev", "head"):
    c = Client([os.path.abspath("bins/lsp-"+b)], str(root), capture_stderr=True)
    c.request("initialize", {"processId": None, "rootUri": root.as_uri(), "capabilities": {}}); c.notify("initialized", {})
    def op(f): c.notify("textDocument/didOpen", {"textDocument": {"uri": pathlib.Path(f).as_uri(), "languageId": "systemverilog", "version": 1, "text": open(f, errors="replace", newline="").read()}})
    if sig or refs: first = (sig or [R["head"][refs[0]][2]])[0][0]; op(first); time.sleep(20); c.wait_quiet(4, 120); c.notify("textDocument/didClose", td(first))
    for k in sig:
        op(k[0]); out = []
        for wait in (0, .5, 2):
            time.sleep(wait)
            line = open(k[0], errors="replace").read().split("\n")[k[1]]
            s = c.request("textDocument/signatureHelp", {**td(k[0]), "position": {"line": k[1], "character": line.index("(", k[2]) + 1}})[1].get("result")
            out.append(s["signatures"][0]["label"][:60] if s and s.get("signatures") else None)
        print("  sig", b, k[0].split("/")[-1], k[1]+1, out); c.notify("textDocument/didClose", td(k[0]))
    for k in refs:
        u = R["head"][k][2]; ops = {u[0], k[0]} | {x[0] for x in sorted(uses[k])[:4]}
        for f in ops: op(f)
        out = []
        for wait in (0, .5, 2):
            time.sleep(wait)
            r = c.request("textDocument/references", {**td(u[0]), "position": {"line": u[1], "character": u[2]}, "context": {"includeDeclaration": True}})[1].get("result") or []
            got = {(x["uri"].replace("file://", ""), x["range"]["start"]["line"], x["range"]["start"]["character"]) for x in r}
            out.append((len(got), "missed", len(uses[k]-got)))
        print("  refs", b, R["head"][k][1][0], u[0].split("/")[-1], u[1]+1, out)
        for f in ops: c.notify("textDocument/didClose", td(f))
    c.proc.kill()
