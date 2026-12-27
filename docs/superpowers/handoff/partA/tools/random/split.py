# split.py DIR BASE NEW: sort differing valid headers by the shape left after dropping lines
import subprocess,sys,glob,re,collections,shutil,os
d,b,n=sys.argv[1:4]; g=collections.defaultdict(list); os.makedirs(d+'/sp',exist_ok=True); os.chdir(d+'/sp')
def dif(t):
    open('dd.sv','w').write(t); r=[subprocess.run([p,'dd.sv'],capture_output=True) for p in(b,n)]
    return r[0].returncode==0 and r[0].stdout!=r[1].stdout,r
def red(t):
    ch=True
    while ch:
        ch=False
        for m in list(re.finditer(r'/\*.*?\*/|//[^\n]*',t,re.S))[::-1]:
            u=t[:m.start()]+' '+t[m.end():]
            if dif(u)[0]: t=u; ch=True
        L=t.replace('one\n','one\x01').split('\n'); i=0
        while i<len(L):
            M=L[:i]+L[i+1:]
            if not re.search(r'module|^\);|\);$|^#|^`(ifdef|ifndef|else|endif)|^ *\($',L[i]) and dif('\n'.join(M).replace('\x01','\n'))[0]: L=M; ch=True
            else: i+=1
        t='\n'.join(L).replace('\x01','\n')
    return t
for f in sorted(glob.glob(d+'/bad*.sv')):
    shutil.copy(f[:-2]+'toml','lazyverilog.toml'); t=red(open(f).read()); _,r=dif(t)
    k=[]
    if re.search(r'/\*[^*]*\n[^*]*\*/\s*(/\*|\(\*|[a-z`])',t): k.append('1 comment over lines')
    if re.search(r'(bus_if\.master|my_if\.mp|\bmy_t|interface\.slave|interface|pkg::long_type_t|cls#\(4\)::t|my_if|::t)\s*/\*',t): k.append('2 comment before the name')
    ind={len(l)-len(l.lstrip()) for l in r[1].stdout.decode().split('\n') if re.match(r'\s*(input|output|inout|ref|my_|bus|int|pkg|cls)',l)}
    if not k and len(ind)>1: k.append('3 indents')
    g['+'.join(k) or 'NONE'].append((f,t))
for k,v in g.items(): print(len(v),k)
for f,t in g.get('NONE',[])[:6]: print('-----',f); print(t)
