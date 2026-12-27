import re,sys,subprocess,os
src_name,seed,n,new=sys.argv[1:5]; sys.argv=['x',seed,n,new]
code=open('fuzz.py').read().replace("open('c1.sv')","open('%s')"%src_name); exec(code[:code.index('bad=ok=ref=0')])
ref=text=idem=oidem=0; sq=lambda b:re.sub(rb'\s+',b'',b); base=os.environ['BASE']
def f(x,t):
    open(d+'/x.sv','wb').write(t); return subprocess.run([x,d+'/x.sv'],capture_output=True)
for i in range(int(n)):
    T=mut(src).encode(); open(d+'/lazyverilog.toml','w').write(cfg()); r=f(new,T)
    if r.returncode: ref+=1; continue
    text+=sq(r.stdout)!=sq(T)
    if f(new,r.stdout).stdout!=r.stdout: idem+=1; open('/tmp/claude-0/s/766661785213/scratchpad/partA/p8/ni%d.sv'%idem,'wb').write(T); open('/tmp/claude-0/s/766661785213/scratchpad/partA/p8/ni%d.toml'%idem,'w').write(open(d+'/lazyverilog.toml').read())
    o=f(base,T).stdout; oidem+=f(base,o).stdout!=o
print('runs',n,'refused',ref,'text changed',text,'not idempotent',idem,'base not idempotent',oidem)
