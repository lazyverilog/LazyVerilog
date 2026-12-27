# cdiff.py A B cfg [n]: diffs of the changed corpus files, and lines that lost or gained padding
import subprocess,os,sys,re,difflib
from concurrent.futures import ThreadPoolExecutor as P
S='/tmp/claude-0/s/766661785213/scratchpad/partA'; A,B=(S+'/fmt-'+x for x in sys.argv[1:3]); c=sys.argv[3]; n=int(sys.argv[4]) if len(sys.argv)>4 else 10**9
d=f'{S}/t/cmpc/{c}'; g=lambda x,f: subprocess.run([x,f],capture_output=True).stdout.decode(errors='replace').split('\n')
fs=sorted((f for f in os.listdir(d) if f.endswith('.sv')),key=lambda f:int(f[:-3]))
R=list(P(2).map(lambda f:(f,g(A,d+'/'+f),g(B,d+'/'+f)),fs)); plain=lambda l:re.sub(r' +',' ',l.strip()); pad=lambda l: '  ' in l.strip()
lost=gain=moved=files=0
for f,a,b in R:
    if a==b: continue
    files+=1; show=files<=n
    if show: print('==',f)
    if len(a)==len(b):
        for x,y in zip(a,b):
            if x!=y:
                if pad(x) and not pad(y): lost+=1
                elif pad(y) and not pad(x): gain+=1
                else: moved+=1
    if show:
        for l in list(difflib.unified_diff(a,b,lineterm='',n=1))[2:]: print(l[:130])
print('files',files,'lost padding',lost,'gained',gain,'moved',moved)
