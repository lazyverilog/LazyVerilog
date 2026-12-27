#!/usr/bin/env python3
"""drift.py OLD NEW OUTDIR [config...]: format the corpus with two builds.
Configs are dirs $S/drift/<cfg>/ holding a lazyverilog.toml and src/ (the corpus)."""
import concurrent.futures as cf, difflib, os, subprocess, sys, unicodedata
from pathlib import Path
S=Path(__file__).parent; old,new,out=sys.argv[1:4]; cfgs=sys.argv[4:] or ["default","all_align","limit60"]
LIM={"default":0,"all_align":100,"limit60":60,"limit40":40}
out=Path(out); out.mkdir(parents=True,exist_ok=True)
def fmt(b,p):
    try: r=subprocess.run([b,str(p)],capture_output=True,timeout=60)
    except subprocess.TimeoutExpired: return -9,b""
    return r.returncode,r.stdout
def over(t,l):
    if not l: return 0,0
    n=e=0
    for x in t.decode("utf8","replace").split("\n"):
        w=len(x.rstrip("\r"))
        if w>l: n+=1; e+=w-l
    return n,e
def one(a):
    cfg,p=a
    ro,to=fmt(old,p); rn,tn=fmt(new,p)
    idem=True
    if rn==0:
        q=p.with_name(f"{p.name}.{os.getpid()}.o2.sv"); q.write_bytes(tn); r2,t2=fmt(new,q); q.unlink(); idem=(r2==0 and t2==tn)
    return cfg,p,ro,rn,to,tn,idem
jobs=[(c,p) for c in cfgs for p in sorted((S/"drift"/c/"src").rglob("*")) if p.suffix in(".sv",".svh",".v") and p.is_file() and ".o2." not in p.name]
st={c:dict(files=0,diff=0,oldref=0,ref=0,nonidem=0,o=0,oe=0,n=0,ne=0) for c in cfgs}; diffs={c:[] for c in cfgs}; bad=[]
with cf.ThreadPoolExecutor(5) as ex:
    for cfg,p,ro,rn,to,tn,idem in ex.map(one,jobs):
        s=st[cfg]; s["files"]+=1; s["oldref"]+=ro!=0; s["ref"]+=rn!=0; s["nonidem"]+=not idem
        if rn!=0 or not idem: bad.append((cfg,str(p),rn,idem))
        a,b=over(to,LIM.get(cfg,0)); s["o"]+=a; s["oe"]+=b; a,b=over(tn,LIM.get(cfg,0)); s["n"]+=a; s["ne"]+=b
        if to!=tn:
            s["diff"]+=1; r=str(p.relative_to(S/"drift"/cfg/"src"))
            diffs[cfg]+=difflib.unified_diff(to.decode("utf8","replace").split("\n"),tn.decode("utf8","replace").split("\n"),r,r,lineterm="",n=3)
for c in cfgs:
    (out/f"diff_{c}.txt").write_text("\n".join(diffs[c])); s=st[c]
    print(f"{c}: files {s['files']} differ {s['diff']} refused {s['oldref']}->{s['ref']} non-idempotent {s['nonidem']} over-limit {s['o']}->{s['n']} excess {s['oe']}->{s['ne']}")
for b in bad[:20]: print("BAD",b)
