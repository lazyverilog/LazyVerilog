"""doracle.py OUT incdir.. -- file.. : where slang says each called subroutine / named member is declared, and its formals.
key file\tline\tbytecol of the NAME -> {defs:[[file,line,col]], cls:[[file,l0,l1]], names:[..], paren:[l,c], kind}"""
import sys, json
src = open(__import__("os").path.dirname(__import__("os").path.abspath(__file__))+"/horacle.py").read(); src = src[:src.index("json.dump(truth")]
argv = sys.argv; out = argv[1]; exec(compile(src.replace("root.visit(visit)", "pass", 1).split("def classes(scope)")[0], "h", "exec"))
T = {}
def loc(l):
    w = written(l); return w and [w.split("\t")[0], int(w.split("\t")[1]), int(w.split("\t")[2])]
def put(tok, sym, names, paren, kind):
    k = written(tok.location)
    if not k or sm.isMacroLoc(tok.location) and not sm.isMacroArgLoc(tok.location): return
    e = T.setdefault(k, {"defs": [], "cls": [], "names": [], "paren": paren and loc(paren.location), "kind": kind, "name": tok.valueText})
    d = loc(sym.location)
    if d and d not in e["defs"]: e["defs"].append(d)
    p = sym.parentScope; s = getattr(p, "syntax", None)
    if s is not None and "Class" in type(p).__name__:
        a, b = loc(s.sourceRange.start), loc(s.sourceRange.end); c = [a[0], a[1], b[1]] if a and b else None
        if c and c not in e["cls"]: e["cls"].append(c)
    if names is not None and names not in e["names"]: e["names"].append(names)
def dv(n):
    k = type(n).__name__
    try:
        if k == "CallExpression" and not n.isSystemCall and n.syntax is not None:
            s = n.syntax
            if type(s).__name__ == "InvocationExpressionSyntax": put(s.left.getLastToken(), n.subroutine, [a.name for a in n.subroutine.arguments], s.arguments and s.arguments.openParen, "call")
        elif k == "NewClassExpression" and type(n.constructorCall).__name__ == "CallExpression":
            s = n.syntax; c = n.constructorCall.subroutine; put(s.scopedNew.getLastToken(), c, [a.name for a in c.arguments], s.argList and s.argList.openParen, "new")
        elif k == "NamedValueExpression" and n.syntax is not None: put(n.syntax.getLastToken() if type(n.syntax).__name__ in ("IdentifierNameSyntax", "ScopedNameSyntax") else n.syntax.getFirstToken(), n.symbol, None, None, "value")
        elif k == "MemberAccessExpression" and n.syntax is not None and type(n.syntax).__name__ in ("MemberAccessExpressionSyntax", "ScopedNameSyntax"): put(n.syntax.getLastToken(), n.member, None, None, "member")
    except Exception as e: errs[str(e)[:90]] = errs.get(str(e)[:90], 0)+1
root.visit(dv)
def classes(scope):
    for m in scope:
        k = type(m).__name__
        if k == "GenericClassDefSymbol":
            try:
                c = type(m).__dict__["defaultSpecialization"].fget(m, scope)
                if c: c.visit(dv); classes(c)
            except Exception as e: errs[str(e)[:90]] = errs.get(str(e)[:90], 0)+1
        elif k == "ClassType": classes(m)
for p in comp.getPackages(): classes(p)
for u in root.compilationUnits: classes(u)
json.dump(T, open(out, "w")); import collections
print("DORACLE", out, len(T), dict(collections.Counter(e["kind"] for e in T.values())), "errors", sum(d.isError() for d in diags), errs)
