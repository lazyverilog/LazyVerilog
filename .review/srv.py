"""srv.py : one server on one code base, with the project file in the code base itself (as a user has it)."""
import json, os, pathlib, re, shutil, sys, time
from urllib.parse import quote, unquote
sys.path[:0] = ["tools", os.environ.get("LVTOOLS", "tools"), os.path.dirname(os.path.abspath(__file__))]
from lsp_client import Client
import corp
_T = {}
def rd(f):
    f = str(f)
    if f not in _T: _T[f] = open(f, encoding="utf-8", errors="replace", newline="").read()
    return _T[f]
def uri(f): return "file://" + quote(str(f))
def path(u): return unquote(u)[7:]
def rootdir(n, base): return pathlib.Path(base)/{"otrtl": "ot", "otdv": "ot", "tvip": "tvip"}.get(n, n)
class S:
    def __init__(s, binary, name, base="/tmp/c", work="/tmp/w", extra="", log=None, keep=False, env=""):
        s.work = pathlib.Path(work); shutil.rmtree(s.work, ignore_errors=True) if not keep else None; s.work.mkdir(parents=True, exist_ok=True)
        s.root = rootdir(name, base); (s.root/"lazyverilog.toml").write_text('[design]\nvcode = "project_%s.f"\n' % name + extra); (s.root/("project_%s.f" % name)).write_text(corp.filelist(name, base))
        s.log = str(log or s.work/"log"); s.c = Client(["/bin/sh", "-c", f"XDG_CACHE_HOME={s.work}/xdg HOME={s.work}/home {env} exec {os.path.abspath(binary)} 2>{s.log}"], str(s.root), keep_notifications=False)
        s.c.request("initialize", {"processId": None, "rootUri": s.root.as_uri(), "capabilities": {"textDocument": {"rename": {"prepareSupport": True}}, "workspace": {"workspaceEdit": {"documentChanges": False}}}}, 120); s.c.notify("initialized", {})
        s.ver = 1; s.open = set()
    def cpu(s):
        try: a = pathlib.Path("/proc/%d/stat" % s.c.proc.pid).read_text().rsplit(")", 1)[1].split(); return int(a[11]) + int(a[12])
        except OSError: return -1
    def rss(s):
        try: return int(re.search(r"VmRSS:\s+(\d+)", pathlib.Path("/proc/%d/status" % s.c.proc.pid).read_text()).group(1))//1024
        except Exception: return -1
    def idle(s, secs=0.4, cap=600):
        t0 = last = time.time(); u = s.cpu()
        while time.time() - t0 < cap:
            time.sleep(0.05); v = s.cpu()
            if v > u + (1 if secs > 1 else 0): u, last = v, time.time()
            elif time.time() - last >= secs: return time.time() - t0
        return -1
    def do_open(s, f, text=None):
        if str(f) in s.open: return
        s.open.add(str(f)); s.c.notify("textDocument/didOpen", {"textDocument": {"uri": uri(f), "languageId": "systemverilog", "version": 1, "text": rd(f) if text is None else text}})
    def change(s, f, text):
        s.ver += 1; s.c.notify("textDocument/didChange", {"textDocument": {"uri": uri(f), "version": s.ver}, "contentChanges": [{"text": text}]})
    def close(s, f): s.open.discard(str(f)); s.c.notify("textDocument/didClose", {"textDocument": {"uri": uri(f)}})
    def close_all(s): [s.close(f) for f in list(s.open)]
    def at(s, f, l, c): return {"textDocument": {"uri": uri(f)}, "position": {"line": l, "character": c}}
    def rename(s, f, l, c, new="zz_new_301", timeout=120):
        ms, m = s.c.request("textDocument/rename", dict(s.at(f, l, c), newName=new), timeout); r = m.get("result") or {}; o = set()
        for x in r.get("documentChanges") or []: o |= {(path(x["textDocument"]["uri"]), e["range"]["start"]["line"], e["range"]["start"]["character"], e["range"]["end"]["character"]) for e in x.get("edits", [])}
        for x, es in (r.get("changes") or {}).items(): o |= {(path(x), e["range"]["start"]["line"], e["range"]["start"]["character"], e["range"]["end"]["character"]) for e in es}
        return ms, sorted(o), (m.get("error") or {}).get("message", "")
    def prepare(s, f, l, c, timeout=120):
        ms, m = s.c.request("textDocument/prepareRename", s.at(f, l, c), timeout); return ms, bool(m.get("result")), (m.get("error") or {}).get("message", "")
    def refs(s, f, l, c, timeout=120):
        ms, m = s.c.request("textDocument/references", dict(s.at(f, l, c), context={"includeDeclaration": True}), timeout)
        return ms, sorted((path(x["uri"]), x["range"]["start"]["line"], x["range"]["start"]["character"]) for x in m.get("result") or [])
    def kill(s): s.c.proc.kill(); s.c.proc.wait()
KW = set("begin end if else for class endclass function endfunction task endtask virtual new this super input output inout int bit logic string void return extends typedef static local protected package endpackage import module endmodule case casez casex endcase foreach null interface endinterface assign always always_ff always_comb always_latch initial final generate endgenerate genvar wire reg integer real time parameter localparam enum struct union packed unique priority default posedge negedge or and not inside with rand randc constraint covergroup endgroup coverpoint cross bins do while repeat forever break continue fork join join_any join_none modport clocking endclocking property endproperty sequence endsequence assert assume cover disable iff ref const automatic extern pure signed unsigned byte shortint longint type wait event randomize var export context define include ifdef ifndef endif undef solve before soft illegal_bins ignore_bins option type_option iff throughout within s_eventually nexttime until bind chandle shortreal realtime supply0 supply1 tri program endprogram checker endchecker let implements nettype specparam specify endspecify force release deassign".split())
def idents(f):
    t = rd(f); u = re.sub(r"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\\n])*\"", lambda m: re.sub(r"[^\n]", " ", m.group()), t, flags=re.S)
    return [(l, m.start(), m.group()) for l, x in enumerate(u.split("\n")) if x.isascii() for m in re.finditer(r"(?<![\w$`'\\])[A-Za-z_]\w*", x) if m.group() not in KW]
