# shd.py DIR BASE NEW [max]: per bad case the changed lines only
import subprocess,sys,glob,difflib,shutil
d,b,n=sys.argv[1:4]; mx=int(sys.argv[4]) if len(sys.argv)>4 else 99
for f in sorted(glob.glob(d+'/bad*.sv'),key=len)[:mx]:
    shutil.copy(f[:-2]+'toml',d+'/lazyverilog.toml')
    a,c=[subprocess.run([x,f],capture_output=True,text=True).stdout.splitlines() for x in(b,n)]
    print('=====',f.split('/')[-1])
    print('\n'.join(l for l in difflib.unified_diff(a,c,lineterm='',n=0) if not l.startswith(('---','+++'))))
