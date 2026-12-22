import json, sys, collections
name, b, h = sys.argv[1:]; B = {tuple(r[0]): r for r in json.load(open(b))}; H = {tuple(r[0]): r for r in json.load(open(h))}
ks = [k for k in H if k in B]
for kd in ("ClassProperty", "Subroutine", None):
    s = [k for k in ks if (H[k][1][1] == kd if kd else H[k][1][1] not in ("ClassProperty", "Subroutine"))]
    f = lambda D: (sum(not D[k][4] and not D[k][5] for k in s), sum(len(D[k][4]) for k in s), sum(len(D[k][5]) for k in s), sum(D[k][3] == 0 for k in s))
    print(f"== {name} references {kd or 'variables, formals, ...'}: {len(s)} symbols; (exact, wrong uses, missed uses, empty) main {f(B)} PR {f(H)}")
for tag, i in (("more wrong", 4), ("more missed", 5)):
    w = [k for k in ks if set(map(tuple, H[k][i])) - set(map(tuple, B[k][i]))]
    print(f"-- PR {tag} than main: {len(w)}")
    for k in w[:15]:
        d = sorted(set(map(tuple, H[k][i])) - set(map(tuple, B[k][i])))
        print("  ", H[k][1], "decl", k[0].split("/")[-1], k[1]+1, "asked", H[k][2][0].split("/")[-1], H[k][2][1]+1, "->", len(d), [(x[0].split("/")[-1], x[1]+1, x[2]) for x in d[:4]])
