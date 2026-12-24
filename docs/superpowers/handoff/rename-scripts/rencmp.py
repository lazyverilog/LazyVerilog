import json,sys,os,collections
S=os.environ["S"]; A,B=sys.argv[1:3]; tot=collections.Counter(); ex=[]; T=[]
for n in sys.argv[3:]:
    a,b=[json.load(open(f"{S}/out/ren-{n}-{t}.json")) for t in (A,B)]
    for x,y in zip(a,b):
        assert x["p"]==y["p"]; tot[x["mode"],x["kind"],x["v"],y["v"]]+=1; T.append(y["t"])
        lost=x["v"]=="complete"!=y["v"]
        if lost or y["v"]=="partial" or (y["prep"]=="ok")!=(y["v"] in("complete","partial")): ex.append((n,x["mode"],x["kind"],x["frm"],x["n"],os.path.basename(x["p"][0]),x["p"][1]+1,x["v"],y["v"],y["prep"],y["msg"][:230] or [(os.path.basename(m[0]),m[1]+1) for m in y["miss"][:3]]))
for k,v in sorted(tot.items()): print(v,*k)
print("time max %.2f mean %.2f"%(max(T),sum(T)/len(T)))
for e in ex: print("*",*e)
