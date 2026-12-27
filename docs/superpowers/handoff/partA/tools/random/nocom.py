import re,subprocess,os,sys
R='/tmp/claude-0/s/766661785213/scratchpad/'; srcf,seed,N,new=sys.argv[1:5]; sys.argv=['x',seed,N,new]
code=open('fuzz.py').read().replace("open('c1.sv')","open('%s')"%srcf); exec(code[:code.index('bad=ok=ref=0')])
n=0; o=R+'partA/t/fz'+seed; os.makedirs(o+'/v',exist_ok=True); os.system('rm -f %s/bad*'%o)
for i in range(int(N)):
    T=mut(src); c=cfg(); T=re.sub(r'/\*.*?\*/','',T)
    open(d+'/lazyverilog.toml','w').write(c); open(d+'/x.sv','w').write(T)
    a,b=[subprocess.run([f,d+'/x.sv'],capture_output=True).stdout for f in (R+'tools/fmt-partA-base7',new)]
    if a!=b:
        n+=1
        if n<=20: open(o+'/bad%d.txt'%n,'w').write(T); open(o+'/bad%d.toml'%n,'w').write(c)
print('without comments differ',n)
