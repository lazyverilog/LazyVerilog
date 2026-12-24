"""elab.py NAME K RESULT.json : apply K of the complete renames (spread over kinds) to a copy in memory and elaborate with slang; errors must not grow. In-memory: SourceManager buffers are assigned at the real paths."""
import sys,json,collections,random,re,pathlib,subprocess,time,os
import pyslang as P
name,K,res=sys.argv[1],int(sys.argv[2]),sys.argv[3]
a=subprocess.run([sys.executable,os.path.dirname(os.path.abspath(__file__))+"/list.py",name],capture_output=True,text=True).stdout.split("\n")[:-1]; i,j=a.index("--"),a.index("++"); incs,files=a[:i],a[i+1:j]
rd=lambda f:open(f,encoding="utf-8",errors="replace",newline="").read()
import shutil,tempfile
SRC=os.environ["S"]+"/c"; TMP=tempfile.mkdtemp(prefix="el-"+name+"-",dir=os.environ["S"]+"/tid"); roots=sorted({x[len(SRC)+1:].split("/")[0] for x in incs+files})
for r in roots: shutil.copytree(SRC+"/"+r,TMP+"/"+r,ignore=shutil.ignore_patterns(".git"))
m=lambda f:f.replace(SRC,TMP)
SM=getattr(P,"SourceManager",None) or P.text.SourceManager
def elab(changed):
    for f,t in changed.items(): open(m(f),"w",encoding="utf-8",newline="").write(t)
    try: return elab2()
    finally:
        for f in changed: shutil.copyfile(f,m(f))
def elab2():
    sm=SM()
    for d in incs: sm.addUserDirectories(m(d))
    pp=(P.PreprocessorOptions if hasattr(P,"PreprocessorOptions") else P.parsing.PreprocessorOptions)(); pp.predefines=["UVM_NO_DPI"]
    pp.additionalIncludePaths=[pathlib.Path(m(x)) for x in incs] if hasattr(pp,"additionalIncludePaths") else []
    bag=P.Bag([pp]); ST=getattr(P,"SyntaxTree",None) or P.syntax.SyntaxTree
    bufs=[sm.readSource(m(f)) for f in files]
    tree=ST.fromBuffers(bufs,sm,bag)
    C=getattr(P,"Compilation",None) or P.ast.Compilation
    c=C(); c.addSyntaxTree(tree); n=collections.Counter()
    for d in c.getAllDiagnostics():
        if d.isError(): n[(sm.getFileName(d.location).replace("\\","/").split("/")[-1],sm.getLineNumber(d.location),str(d.code))]+=1
    return n
t0=time.time(); base=elab({}); print(name,"errors before",sum(base.values()),"%.1fs"%(time.time()-t0),flush=True)
D=[x for x in json.load(open(res)) if x["v"]=="complete" and x["edits"]]; by=collections.defaultdict(list)
for x in D: by[x["mode"],x["kind"],x["frm"]].append(x)
R=random.Random(5); pick=[]
for v in by.values(): R.shuffle(v)
while len(pick)<K and any(by.values()):
    for k in sorted(by):
        if by[k] and len(pick)<K: pick.append(by[k].pop())
bad=0
for x in pick:
    E=collections.defaultdict(list)
    W=list(x["edits"])
    if os.environ.get("DROP") and len(W)>1: W.pop(R.randrange(len(W)))
    for f,l,c in W: E[f].append((l,c))
    ch={}
    for f,L in E.items():
        rows=rd(f).split("\n")
        for l,c in sorted(L,reverse=True):
            b=rows[l].encode("utf-16-le"); o=x["n"].encode("utf-16-le"); assert b[2*c:2*c+len(o)]==o,(f,l,c); rows[l]=(b[:2*c]+"zz_new_q".encode("utf-16-le")+b[2*c+len(o):]).decode("utf-16-le")
        ch[f]="\n".join(rows)
    n=elab(ch); new=n-base
    if sum(n.values())!=sum(base.values()) or new: bad+=1; print("NEW ERRORS",len(x["edits"]),x["mode"],x["kind"],x["n"],os.path.basename(x["p"][0]),x["p"][1]+1,sum(new.values()),list(new)[:4],flush=True)
print(name,"applied",len(pick),"with new errors",bad,"%.0fs"%(time.time()-t0),flush=True)

shutil.rmtree(TMP,ignore_errors=True)
