# ddl.py FILE BASE NEW: drop lines while the two still differ
import subprocess,sys
f,b,n=sys.argv[1:4]; L=open(f).read().split('\n')
def dif(L):
    open('dd.sv','w').write('\n'.join(L)); r=[subprocess.run([p,'dd.sv'],capture_output=True) for p in(b,n)]
    return r[0].returncode==0 and r[0].stdout!=r[1].stdout
c=len(L)//2
while c:
    i=0; hit=False
    while i<len(L):
        M=L[:i]+L[i+c:]
        if dif(M): L=M; hit=True
        else: i+=c
    c=c if hit and c==1 else c//2
dif(L); print('\n'.join(L))
