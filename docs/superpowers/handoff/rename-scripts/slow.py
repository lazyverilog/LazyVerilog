"""slow.py NAME BIN [top]: latref's sample, the slowest places and what they cost; PROF=file profiles only the request at INDEX"""
import re,sys,os
src=open(os.environ["S"]+"/rs/latref.py").read()
head,tail=src.split("import statistics",1)
top=int(sys.argv[3]) if len(sys.argv)>3 else 10
only=os.environ.get("ONLY")
code=head+'''
def one(m,p,**x):
    t0=time.time(); r=c.request("textDocument/"+m,{"textDocument":{"uri":U(p[0])},"position":{"line":p[1],"character":u16(line(p[0],p[1]),p[2])},**x},timeout=120)[1]; return 1000*(time.time()-t0),r
import signal
R=[]
for i,(k,w,p,d,n) in enumerate(Q):
    if only and str(i) not in only.split(","): continue
    cl(); op(p[0]); time.sleep(.35); one("hover",p)
    if only and os.environ.get("CPUPROFILE"): c.proc.send_signal(signal.SIGUSR2)
    reps=int(os.environ.get("REPS","1"))
    for _ in range(reps): t,r=one(os.environ.get("REQ","references"),p,**({"newName":"zz"} if os.environ.get("REQ")=="rename" else {"context":{"includeDeclaration":True}}))
    if only and os.environ.get("CPUPROFILE"): c.proc.send_signal(signal.SIGUSR2)
    res=r.get("result"); R.append((t,i,k,w,n,os.path.basename(p[0]),p[1]+1,len(res) if isinstance(res,list) else (r.get("error") or {}).get("message","edits")[:120]))
for x in sorted(R,reverse=True)[:top]: print("%7.0f"%x[0],*x[1:])
'''
sys.argv=[sys.argv[0],sys.argv[1],sys.argv[2],"t"]
sys.path.insert(0,os.environ["S"]+"/rs")
exec(compile(code.replace('os.path.dirname(os.path.abspath(__file__))','os.environ["S"]+"/rs"'),"slow","exec"))
if only and os.environ.get("CPUPROFILE"): c.request("shutdown",None); c.notify("exit",{}) ; c.proc.wait(20)
else: c.proc.kill()
