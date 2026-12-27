# rnd4.py KIND SEED N A B: outputs of A against B; counts, unstable, over limit; saves texts that differ
import sys,subprocess,os,re,random,collections
S='/tmp/claude-0/s/766661785213/scratchpad/partA'; os.chdir(S+'/corner')
kind,seed,NN=sys.argv[1],int(sys.argv[2]),int(sys.argv[3]); A,B=(S+'/fmt-'+x for x in sys.argv[4:6]); X=sys.argv[6:]
G={'__name__':'x'}; src=open('validh3.py' if kind=='h' else 'validb3.py').read()
sys.argv=['x',str(seed),'0','a','b']+([] if kind=='h' else [kind])+['rg','ml']+X
exec(src[:src.index("d=f'{S}/partA/t/v")],G)
d=f'{S}/t/r4{kind}{seed}'; os.system('rm -rf '+d); os.makedirs(d); C=collections.Counter()
run=lambda b,f:subprocess.run([b,f],capture_output=True)
for i in range(NN):
    c=re.sub(r'column_limit = \d+',f'column_limit = {random.choice([40,50,60,80,100])}',G['cfg']())
    if random.random()<.7: c=c.replace('align_adaptive = true','align_adaptive = false')
    t=G['text'](); open(d+'/lazyverilog.toml','w').write(c); f=d+'/x.sv'; open(f,'w').write(t)
    a,b=run(A,f),run(B,f)
    if b.returncode: C['refused']+=1; continue
    if re.sub(rb'\s',b'',b.stdout)!=re.sub(r'\s','',t).encode(): C['TEXT CHANGED']+=1
    for nm,o,x in(('A',a,A),('B',b,B)):
        open(d+'/y.sv','wb').write(o.stdout); C['unstable '+nm]+=run(x,d+'/y.sv').stdout!=o.stdout
    lim=int(re.search(r'column_limit = (\d+)',c)[1]); al=a.stdout.decode().split('\n'); bl=b.stdout.decode().split('\n')
    ov=lambda L:[l for l in L if len(re.sub(r'//.*','',l).rstrip())>lim]
    C['over A']+=len(ov(al)); C['over B']+=len(ov(bl)); C['more over in B']+=len(ov(bl))>len(ov(al))
    if a.stdout==b.stdout: continue
    C['differ']+=1; n='o' if len(ov(bl))>len(ov(al)) else 'd'
    open(f"{d}/{n}{C['differ']}.sv",'w').write(t); open(f"{d}/{n}{C['differ']}.toml",'w').write(c)
print(kind,NN,dict(C),flush=True)
