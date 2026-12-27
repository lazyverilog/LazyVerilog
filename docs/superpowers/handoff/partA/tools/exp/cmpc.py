# cmpc.py A B cfgs: corpus files whose output differs, and B's second format
import subprocess,os,sys
from concurrent.futures import ThreadPoolExecutor as P
S='/tmp/claude-0/s/766661785213/scratchpad/partA'; A,B=(S+'/fmt-'+x for x in sys.argv[1:3])
fs=sorted(subprocess.run(['find',S+'/../corpus','-name','*.sv','-o','-name','*.svh','-o','-name','*.v'],capture_output=True,text=True).stdout.split())
for c in sys.argv[3:]:
    d=f'{S}/t/cmpc/{c}'; os.makedirs(d,exist_ok=True); os.system(f'cp {S}/cfg/{c}.toml {d}/lazyverilog.toml')
    def one(i):
        t=f'{d}/{i}.sv'; os.system(f'cp {fs[i]} {t}'); a,b=(subprocess.run([x,t],capture_output=True) for x in(A,B))
        return a.stdout!=b.stdout or a.returncode!=b.returncode
    D=[i for i,x in enumerate(P(2).map(one,range(len(fs)))) if x]
    print(c,len(D),[(i,fs[i].split('/')[-1]) for i in D[:6]],flush=True)
