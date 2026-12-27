# cls.py DIR BASE NEW: changed lines of each case that no accepted cause explains
import subprocess,sys,glob,difflib,shutil,re
d,b,n=sys.argv[1:4]; k={}
for f in glob.glob(d+'/bad*.sv'):
    shutil.copy(f[:-2]+'toml',d+'/lazyverilog.toml')
    a,c=[subprocess.run([x,f],capture_output=True,text=True).stdout.splitlines() for x in(b,n)]
    hit=set()
    for i,(x,y) in enumerate(zip(a,c)):
        if x==y: continue
        nx=c[i+1].strip() if i+1<len(c) else ''
        if re.search(r'\.oo?\(y ?\[',x): hit.add('explicit port subscript')
        elif nx.startswith(('`if','// verilog_format')) : hit.add('macro name' if re.search(r'`NM$',y) else 'type before directive/region')
        else: hit.add('other'); 
    key=','.join(sorted(hit)); k.setdefault(key,[]).append(f.split('/')[-1])
for q in k: print(len(k[q]),q,k[q][:5])
