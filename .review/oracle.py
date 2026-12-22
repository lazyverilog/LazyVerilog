"""True targets from slang's elaborator. oracle.py out.json incdir... -- file..."""
import json, sys, pyslang
from pyslang import ast, syntax, parsing
i = sys.argv.index("--")
out, incs, files = sys.argv[1], sys.argv[2:i], sys.argv[i+1:]
sm = pyslang.SourceManager()
for d in incs: sm.addUserDirectories(d)
bag = pyslang.Bag()
trees = [syntax.SyntaxTree.fromFile(f, sm, bag) for f in files]
comp = ast.Compilation(bag)
for t in trees: comp.addSyntaxTree(t)
root = comp.getRoot()
comp.getAllDiagnostics()
cache = {}
def pos(loc):
    if sm.isMacroLoc(loc): return None
    f = str(sm.getFullPath(loc.buffer)).replace("\\", "/")
    if not f: return None
    # columns are bytes; sources used are ASCII on these lines
    return (f, sm.getLineNumber(loc) - 1, sm.getColumnNumber(loc) - 1)
def anypos(loc):
    m = sm.isMacroLoc(loc)
    if m: loc = sm.getFullyExpandedLoc(loc)
    p = pos(loc)
    return p and [*p, bool(m)]
refs, calls = {}, {}
def name_token(syn):
    # last name token of the callee / reference
    k = type(syn).__name__
    if k == "InvocationExpressionSyntax": return name_token(syn.left)
    if k == "ArrayOrRandomizeMethodExpressionSyntax": return name_token(syn.method)
    if k == "MemberAccessExpressionSyntax": return syn.name
    if k == "ScopedNameSyntax": return name_token(syn.right)
    if k in ("IdentifierNameSyntax", "IdentifierSelectNameSyntax", "ClassNameSyntax"): return syn.identifier
    if k == "KeywordNameSyntax": return syn.keyword
    if k == "NewClassExpressionSyntax": return name_token(syn.scopedNew)
    return None
def add(syn, sym, params=None, has_paren=False):
    if syn is None: return
    t = name_token(syn)
    if t is None: return
    p = pos(t.location)
    if not p or t.valueText != (sym.name if params is None else t.valueText): return
    if params is None and t.valueText != sym.name: return
    d = anypos(sym.location)
    if not d: return
    refs.setdefault(p, [t.valueText, str(sym.kind).split(".")[-1], d])
    if params is not None: calls.setdefault(p, [t.valueText, params, d])
def visit(n):
    try:
        k = type(n).__name__
        if k == "CallExpression":
            if n.isSystemCall: return
            s = n.subroutine
            add(n.syntax, s, [a.name for a in s.arguments])
        elif k == "NewClassExpression":
            c = n.constructorCall
            if c is not None and type(c).__name__ == "CallExpression":
                s = c.subroutine
                add(n.syntax, s, [a.name for a in s.arguments])
            elif c is None and n.syntax is not None:
                t = name_token(n.syntax); p = t and pos(t.location)
                if p: calls.setdefault(p, ["new", [], None])
        elif k in ("NamedValueExpression", "HierarchicalValueExpression"):
            add(n.syntax, n.symbol)
        elif k == "MemberAccessExpression":
            add(n.syntax, n.member)
    except Exception as e:
        errs[type(e).__name__ + ": " + str(e)[:80]] = errs.get(type(e).__name__ + ": " + str(e)[:80], 0) + 1
errs = {}
root.visit(visit)
# class bodies in packages, including generic ones' default specialization
def classes(scope):
    for m in scope:
        k = type(m).__name__
        if k == "GenericClassDefSymbol":
            try:
                c = type(m).__dict__["defaultSpecialization"].fget(m, scope)
                if c: c.visit(visit)
            except Exception as e: errs[str(e)[:80]] = errs.get(str(e)[:80], 0) + 1
        elif k == "ClassType": classes(m)
for p in comp.getPackages(): classes(p)
json.dump({"refs": [[*k, *v] for k, v in refs.items()], "calls": [[*k, *v] for k, v in calls.items()]}, open(out, "w"))
print("refs", len(refs), "calls", len(calls), "errors in design", sum(d.isError() for d in comp.getAllDiagnostics()), errs)
