"""lost.py A B names..: main's renames that B refuses, written as ren-NAME-lost.json for elab.py"""
import json,sys,os
S=os.environ["S"];A,B=sys.argv[1:3]
for n in sys.argv[3:]:
    a,b=[json.load(open(f"{S}/out/ren-{n}-{t}.json")) for t in (A,B)]
    l=[x for x,y in zip(a,b) if x["v"]=="complete"!=y["v"]]
    json.dump(l,open(f"{S}/out/ren-{n}-lost.json","w")); print(n,len(l))
