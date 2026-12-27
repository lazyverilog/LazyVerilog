import subprocess,sys,glob,shutil,re,collections
d,b,n=sys.argv[1:4]; C=collections.Counter(); ex={}
for f in glob.glob(d+'/bad*.sv'):
    c=open(f[:-2]+'toml').read(); shutil.copy(f[:-2]+'toml',d+'/lazyverilog.toml')
    x,y=[subprocess.run([z,f],capture_output=True,text=True).stdout.splitlines() for z in(b,n)]
    if len(x)!=len(y): C['lines']+=1; ex.setdefault('lines',f); continue
    lim=int(re.search(r'column_limit = (\d+)',c)[1])
    for i,(p,q) in enumerate(zip(x,y)):
        if p==q: continue
        k='squeeze after = ' if re.sub(r'= +(//|/\*)',r'= \1',p)==q else 'last line of region value' if i and x[i-1].startswith('// verilog_format: on') else 'longer' if len(q)>len(p) else 'shorter'
        if lim and len(q.split('//')[0].rstrip())>lim>=len(p.split('//')[0].rstrip()): k+=' OVER'
        C[k]+=1; ex.setdefault(k,(f,i,p,q))
print(C)
for k in ex: print(k,ex[k])
