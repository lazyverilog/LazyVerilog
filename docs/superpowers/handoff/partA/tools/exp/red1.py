# line-delete reducer: keeps a line over the limit in B (fmt-$2) with no such in A
import subprocess,sys,re
A,B,f=sys.argv[1:4]; lim=int(sys.argv[4]); S='/tmp/claude-0/s/766661785213/scratchpad/partA/fmt-'
def bad(L):
    open('r.sv','w').write('\n'.join(L)); o=[subprocess.run([S+b,'r.sv'],capture_output=True).stdout.decode().split('\n') for b in (A,B)]
    n=[len([l for l in x if len(re.sub(r'//.*','',l).rstrip())>lim]) for x in o]; return n[1]>n[0]
L=open(f).read().split('\n'); assert bad(L); k=8
while k:
    i=0
    while i<len(L):
        M=L[:i]+L[i+k:]
        if bad(M): L=M
        else: i+=k
    k//=2
bad(L); print('\n'.join(L))
