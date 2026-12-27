import subprocess,sys
f,b=sys.argv[1:3]; L=open(f).read().split('\n'); r=lambda p:subprocess.run([b,p],capture_output=True)
def dif(L):
    open('dd.sv','w').write('\n'.join(L)); a=r('dd.sv'); open('de.sv','wb').write(a.stdout); return a.returncode==0 and r('de.sv').stdout!=a.stdout
for _ in range(3):
    i=0
    while i<len(L):
        if dif(L[:i]+L[i+1:]): L=L[:i]+L[i+1:]
        else: i+=1
dif(L); print('\n'.join(L)); print(open('de.sv').read()); print(r('de.sv').stdout.decode())
