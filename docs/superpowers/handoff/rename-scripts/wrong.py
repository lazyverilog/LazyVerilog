"""wrong.py TAG NAME..: edits slang gives to another declaration, and what kind"""
import json,os,sys,collections; S=os.environ["S"]
for n in sys.argv[2:]:
    T=json.load(open(f"{S}/out/{n}.d.json")); L={}
    def line(f,l):
        if f not in L: L[f]=open(f,encoding="utf-8",errors="replace",newline="").read().split("\n")
        return L[f][l]
    at={}
    for k,e in T.items():
        f,l,c=k.split("\t"); l=int(l); c=int(c)
        at[(f,l,len(line(f,l).encode()[:c].decode(errors="replace")))]=e
    tot=0; bad=collections.Counter(); ex={}
    for x in json.load(open(f"{S}/out/ren-{n}-{sys.argv[1]}.json")):
        for e in x["edits"]:
            t=at.get(tuple(e)); tot+=1
            if t and len(t["defs"])==1 and t["defs"][0]!=x["d"]:
                bad[(x["kind"],x["n"])]+=1; ex.setdefault((x["kind"],x["n"]),(e[0][-40:],e[1]+1,t["defs"][0][0][-40:],t["defs"][0][1]+1,x["d"][0][-40:],x["d"][1]+1))
    print(n,"edits",tot,"to another declaration",sum(bad.values()))
    for k,v in bad.items(): print("   ",k,v,ex[k])
