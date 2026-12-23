# every picture through the real server; all marks and notes, by file
import sys, os, re, time, collections
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent/'tools'))
from lsp_client import Client
lsp, name, flist, out = Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3], Path(sys.argv[4])
root = Path(name).resolve()
files = [l for l in open(flist).read().split() if not l.startswith('+')]
(root/'lazyverilog.toml').write_text('[design]\nvcode = "%s"\n' % Path(flist).resolve())
c = Client([str(lsp)], str(root), capture_stderr=True)
c.request('initialize', {'processId': os.getpid(), 'rootUri': root.as_uri(), 'capabilities': {}}); c.notify('initialized', {})
def ask(uri, w, full):
    while True:
        r = c.request('workspace/executeCommand', {'command':'lazyverilog.diagram','arguments':[uri,w,full]}, timeout=60)[1].get('result') or {}
        if not r.get('pending'): return r
        time.sleep(.02)
def opn(f, v=1):
    u = Path(f).resolve().as_uri(); c.notify('textDocument/didOpen', {'textDocument':{'uri':u,'languageId':'systemverilog','version':v,'text':open(f,errors='replace').read()}}); return u
u0 = opn(files[-1]); t = time.time()
while time.time()-t < 120 and 'still being indexed' in '\n'.join(ask(u0,120,0).get('lines',[])): time.sleep(.3)
time.sleep(3)
marks = collections.Counter(); m = open(out/'marks.txt','w'); full = open(out/'full.txt','w'); over = open(out/'over.txt','w'); slow = []
for f in files:
    u = opn(f) if f != files[-1] else u0
    t = time.time(); r = ask(u,120,0); dt = time.time()-t; slow.append((round(dt*1000), os.path.basename(f)))
    over.write('######## %s\n%s\n' % (f, '\n'.join(r.get('lines',[]))))
    r = ask(u,120,1); L = r.get('lines',[]); full.write('######## %s\n%s\n' % (f, '\n'.join(L)))
    mod = ''
    for i, l in enumerate(L):
        g = re.search(r'\| (module|interface|program) (\S+)', l); mod = g.group(2) if g else mod
        for k in re.findall(r'\[((?:FIFO|synchronizer|\S+ flops|which edge)[^\]]*)\]?', l):
            marks[re.sub(r'[:(].*','',k)] += 1; m.write('%s %s: [%s]  %s\n' % (os.path.basename(f), mod, k, '' if 'module' in l else L[i-1].strip()[:90]))
        g = re.search(r'\| +((?:\S+: )?(?:clock|async reset|, )[^|]*?) -> ', l)
        if g and not re.search(r'\| (clock|reset) \S+ <-', l): m.write('%s %s: ROW %s\n' % (os.path.basename(f), mod, l.strip()[:200]))
    if f != files[-1]: c.notify('textDocument/didClose', {'textDocument':{'uri':u}})
print('marks', dict(marks)); print('slowest overview ms', sorted(slow)[-4:], 'server alive', c.proc.poll() is None)
