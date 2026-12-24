"""rencorp.py NAME BUILD.. : rename at sampled places (by kind), each file alone, then with the files of all its uses open.
Run in r285.  Result in out/ren-NAME-TAG.json; edits judged by slang's uses."""
import collections,json,os,pathlib,random,re,subprocess,sys,tempfile,time
from urllib.parse import unquote
sys.path.insert(0,"tools"); from lsp_client import Client
SP=os.environ["S"]; name,build,tag=sys.argv[1:4]; N=int(os.environ.get("N","12")); SEED=int(os.environ.get("SEED","3"))
T=json.load(open(f"{SP}/out/{name}.d.json"))
a=subprocess.run([sys.executable,os.path.dirname(os.path.abspath(__file__))+"/list.py",name],capture_output=True,text=True).stdout.split("\n")[:-1]
i,j=a.index("--"),a.index("++"); incs,files,allf=a[:i],a[i+1:j],a[j+1:]; S=set(allf)
own={f for f in S if "/c/uvm/" not in f} or S
rd=lambda f:open(f,encoding="utf-8",errors="replace",newline="").read()
L={}
def line(f,l):
    if f not in L: L[f]=rd(f).split("\n")
    return L[f][l] if l<len(L[f]) else ""
u16=lambda s,b:len(s.encode()[:b].decode(errors="replace").encode("utf-16-le"))//2
uses=collections.defaultdict(set); by=collections.defaultdict(list)
for k,e in T.items():
    f,l,c=k.split("\t"); p=(f,int(l),int(c))
    if len(e["defs"])==1: uses[tuple(e["defs"][0])].add(p)
for d,us in uses.items():
    if d[0] not in own: continue
    for p in us:
        if p[0] not in own: continue
        e=T["%s\t%d\t%d"%p]; pre=line(p[0],p[1]).encode()[:p[2]].decode(errors="replace")
        kind="static" if re.search(r"::\s*$",pre) else e["kind"]
        same=line(d[0],d[1])[d[2]:].startswith(e["name"])
        if e["name"]!="new" and same: by[kind].append((p,d,e["name"]))
R=random.Random(SEED); Q=[]
for k in sorted(by):
    seen=set(); xs=sorted(by[k]); R.shuffle(xs)
    for p,d,n in xs:
        if d in seen: continue
        seen.add(d); Q.append((k,"use",p,d,n))
        if len(seen)%2: Q.append((k,"decl",d,d,n))
        if len(seen)>=N: break
TMP=SP+"/tid"; os.makedirs(TMP,exist_ok=True); os.environ["XDG_CACHE_HOME"]=os.environ["LOCALAPPDATA"]=tempfile.mkdtemp(dir=TMP)
root=pathlib.Path(tempfile.mkdtemp(dir=TMP)); (root/"lazyverilog.toml").write_text('[design]\nvcode = "p.f"\n'); (root/"p.f").write_text("\n".join("+incdir+"+x for x in incs)+"\n"+"\n".join(files)+"\n")
c=Client([os.path.abspath(build)],str(root),capture_stderr=True,keep_notifications=False); c.request("initialize",{"processId":None,"rootUri":root.as_uri(),"capabilities":{}}); c.notify("initialized",{})
U=lambda f:pathlib.Path(f).as_uri(); opened=set()
def op(f):
    if f not in opened: opened.add(f); c.notify("textDocument/didOpen",{"textDocument":{"uri":U(f),"languageId":"systemverilog","version":1,"text":rd(f)}})
def cl():
    for f in list(opened): c.notify("textDocument/didClose",{"textDocument":{"uri":U(f)}})
    opened.clear()
op(sorted(own)[0]); time.sleep(3); c.wait_quiet(4,120); cl(); out=[]
def ask(m,p,**x):
    t=time.time(); r=c.request("textDocument/"+m,{"textDocument":{"uri":U(p[0])},"position":{"line":p[1],"character":u16(line(p[0],p[1]),p[2])},**x},timeout=120)[1]; return r,time.time()-t
for mode in ("alone","open"):
    for k,w,p,d,n in Q:
        cl(); op(p[0])
        if mode=="open":
            for f in list(dict.fromkeys([d[0]]+sorted(u[0] for u in uses[d] if u[0] in S)))[:15]: op(f)
        time.sleep(.35 if mode=="alone" else .8)
        r,t=ask("rename",p,newName="zz_new"); g,_=ask("prepareRename",p); res=r.get("result") or {}; E=set()
        for x,es in (res.get("changes") or {}).items():
            for e in es: E.add((unquote(x)[8 if os.name=="nt" else 7:],e["range"]["start"]["line"],e["range"]["start"]["character"]))
        for x in res.get("documentChanges") or []:
            for e in x.get("edits",[]): E.add((unquote(x["textDocument"]["uri"])[8 if os.name=="nt" else 7:],e["range"]["start"]["line"],e["range"]["start"]["character"]))
        need={(f,l,u16(line(f,l),b)) for f,l,b in uses[d]|{d} if line(f,l).encode()[b:].startswith(n.encode())}; msg=(r.get("error") or {}).get("message","")
        wrong=[x for x in E if n!=line(x[0],x[1]).encode("utf-16-le")[2*x[2]:2*(x[2]+len(n))].decode("utf-16-le","replace")]
        v="refused" if msg else "nothing" if not E else "complete" if need<=E else "partial"
        out.append(dict(mode=mode,kind=k,frm=w,p=p,d=d,n=n,v=v,edits=sorted(E),miss=sorted(need-E) if E else [],msg=msg,t=t,prep=("refused" if g.get("error") else "ok" if g.get("result") else "null"),bad=len(wrong)))
json.dump(out,open(f"{SP}/out/ren-{name}-{tag}.json","w")); c.proc.kill()
print(name,tag,len(out),dict(collections.Counter((x["mode"],x["v"]) for x in out)),"max %.1fs"%max(x["t"] for x in out),flush=True)
