# sanitizer server: every file, cut at random places and with random lines removed
import sys, os, time, random
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent/'tools'))
from lsp_client import Client
lsp, flist, secs = str(Path(sys.argv[1]).resolve()), sys.argv[2], float(sys.argv[3])
files = [l for l in open(flist).read().split() if not l.startswith('+')]; d = Path(sys.argv[4]).resolve(); (d/'lazyverilog.toml').write_text('[design]\nvcode = "%s"\n' % Path(flist).resolve())
c = Client([lsp], str(d), capture_stderr=True); c.request('initialize', {'processId': os.getpid(),'rootUri': d.as_uri(),'capabilities':{}}, timeout=60); c.notify('initialized', {})
r = random.Random(3); u = (d/'zz_cut.sv').as_uri(); v = 1; n = 0; end = time.time()+secs; wide = 0
c.notify('textDocument/didOpen', {'textDocument':{'uri':u,'languageId':'systemverilog','version':1,'text':''}})
while time.time() < end:
    s = open(r.choice(files), errors='replace').read()[:60000]; k = r.randrange(4)
    if k == 0: s = s[:r.randrange(len(s)+1)]
    elif k == 1: L = s.split('\n'); a = r.randrange(len(L)); s = '\n'.join(L[:a]+L[a+r.randrange(1,8):])
    elif k == 2:
        for _ in range(3): a = r.randrange(len(s)); s = s[:a]+r.choice(['(',')','begin ','end ',';','`ifdef X\n','`endif\n','[','{','.','"'])+s[a+r.randrange(3):]
    v += 1; c.notify('textDocument/didChange', {'textDocument':{'uri':u,'version':v},'contentChanges':[{'text':s}]})
    w = r.choice([1, 80, 97, 120, 300]); f = r.randrange(2)
    while True:
        x = c.request('workspace/executeCommand', {'command':'lazyverilog.diagram','arguments':[u,w,f]}, timeout=60)[1].get('result') or {}
        if not x.get('pending') or c.eof: break
        time.sleep(.01)
    n += 1
    if not f and any(len(l) > max(w, 80) for l in x.get('lines', [])): wide += 1; keep = (w, max(map(len, x['lines'])))
    if c.eof or c.sanitizer_hit: print('DIED', c.stderr_tail.decode(errors='replace')[-3000:]); break
print(n, 'broken texts drawn, server alive', c.proc.poll() is None, 'sanitizer', c.sanitizer_hit, 'overviews wider than asked', wide, keep if wide else '')
