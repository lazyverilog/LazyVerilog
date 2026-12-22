"""TEMPORARY. Positional AutoInst on every instance-like line of a project, two servers compared."""
import collections, os, pathlib, re, sys, time
sys.path.insert(0, "tools")
from lsp_client import Client

LINE = re.compile(r"^\s*(?!module|input|output|inout|assign|always|begin|end|if|else|for|case|return|function|task|typedef|import|wire|reg|logic|parameter|localparam)[A-Za-z_]\w*\s*(#\s*\(|[A-Za-z_]\w*\s*(\[[^\]]*\]\s*)?\(|#?\s*$)")

def run(binary, root, files):
    c = Client([os.path.abspath(binary)], str(root), capture_stderr=True)
    c.request("initialize", {"processId": os.getpid(), "rootUri": root.as_uri(), "capabilities": {}}, timeout=60)
    c.notify("initialized", {})
    time.sleep(15)
    out = {}
    for f in files:
        text = f.read_text(encoding="latin1")
        lines = text.split("\n")
        asks = [i for i, l in enumerate(lines) if LINE.match(l)]
        if not asks:
            continue
        uri = f.as_uri()
        c.notify("textDocument/didOpen", {"textDocument": {"uri": uri, "languageId": "systemverilog", "version": 1, "text": text}})
        for i in asks:
            col = len(lines[i]) - len(lines[i].lstrip())
            pos = {"line": i, "character": col}
            _, m = c.request("textDocument/codeAction", {"textDocument": {"uri": uri}, "range": {"start": pos, "end": pos}, "context": {"diagnostics": []}}, timeout=60)
            for a in m.get("result") or []:
                if a["title"].startswith("AutoInst"):
                    e = a.get("edit")
                    out[(str(f.relative_to(root)), i + 1)] = ("edit", str(e["changes"])) if e else ("refused", a["title"])
        c.notify("textDocument/didClose", {"textDocument": {"uri": uri}})
    c.proc.kill()
    return out

old, new, root = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3]).resolve()
files = sorted(p for p in root.rglob("*") if p.suffix in (".v", ".sv") and p.is_file() and p.stat().st_size < 400_000)
(root / "files.f").write_text("\n".join(str(p.relative_to(root)) for p in files) + "\n")
(root / "lazyverilog.toml").write_text('[design]\nvcode = "files.f"\n[autoinst]\nuse_named_arguments = false\n')
a, b = run(old, root, files), run(new, root, files)
def counts(r): return dict(collections.Counter(k for k, _ in r.values()))
changed = [k for k in sorted(set(a) | set(b)) if a.get(k) != b.get(k)]
print(f"{root.name}: files {len(files)} reviewed {counts(a)} now {counts(b)} changed {len(changed)}")
for k in changed[:15]:
    print("   ", k, "|", (a.get(k) or ("none", ""))[0], "->", *(b.get(k) or ("none", "")), sep=" ")
why = collections.Counter(re.sub(r"\([^)]*\)|'[^']*'|\d+", "", t.split(": ", 2)[-1]) for k, t in b.values() if k == "refused")
print("    now refused:", dict(why.most_common(8)))
