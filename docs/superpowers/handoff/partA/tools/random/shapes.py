# shapes.py SRC SEED N NEW BASE: changed lines, grouped
import re,collections,sys,os,subprocess
src_name,seed,n,new,base=sys.argv[1:6]; sys.argv=['x',seed,n,new]; os.environ['BASE']=base
code=open('fuzz.py').read().replace("open('c1.sv')","open('%s')"%src_name); exec(code[:code.index('bad=ok=ref=0')])
K=collections.Counter(); ex={}; runs=0
for i in range(int(n)):
    T=mut(src); open(d+'/lazyverilog.toml','w').write(cfg()); open(d+'/x.sv','w').write(T)
    a,b=[subprocess.run([f,d+'/x.sv'],capture_output=True) for f in(base,new)]
    if (a.returncode,a.stdout)==(b.returncode,b.stdout): continue
    runs+=1
    A,B=a.stdout.decode().split('\n'),b.stdout.decode().split('\n')
    if len(A)!=len(B): k='LINES %d %d'%(a.returncode,b.returncode); K[k]+=1; ex.setdefault(k,(T[:0],)); open(d+'/lines.sv','w').write(T); continue
    for x,y in zip(A,B):
        if x==y: continue
        k='TEXT' if re.sub(r'\s+','',x)!=re.sub(r'\s+','',y) else re.sub(r'\d+|\s+','',x)[:18]+(' tighter' if len(y)<len(x) else ' WIDER' if len(y)>len(x) else ' same')
        K[k]+=1; ex.setdefault(k,(x,y,i))
print('runs differing',runs)
for k,v in K.most_common(40): print(v,k,*ex[k],sep='  |  ')
