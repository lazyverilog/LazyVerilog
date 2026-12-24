"""truth.py OUT|- ERRS FILELIST : FILELIST has +incdir+DIR, +define+X and files.  OUT: what slang says each use leads to
{"refs": {file\tline\tcol: [group...]}, "kind": {group: kind}, "decls": {key: group}}; ERRS: errors as [code, file, line]."""
import sys, json, collections, pyslang
from pyslang import ast, syntax, parsing
out, errf, fl = sys.argv[1:4]
L = [x.strip() for x in open(fl) if x.strip()]
sm = pyslang.SourceManager()
for x in L:
    if x.startswith("+incdir+"): sm.addUserDirectories(x[8:])
bag = pyslang.Bag()
defs = [x[8:] for x in L if x.startswith("+define+")]
po = parsing.PreprocessorOptions(); po.predefines = defs; co = ast.CompilationOptions(); co.errorLimit = 0
bag.preprocessorOptions = po; bag.compilationOptions = co
comp = ast.Compilation(bag)
for x in L:
    if not x.startswith("+"): comp.addSyntaxTree(syntax.SyntaxTree.fromFile(x, sm, bag))
root = comp.getRoot(); diags = comp.getAllDiagnostics()
def written(loc):
    for _ in range(50):
        if not sm.isMacroLoc(loc): break
        loc = sm.getOriginalLoc(loc) if sm.isMacroArgLoc(loc) else sm.getExpansionLoc(loc)
    f = str(sm.getFullPath(loc.buffer))
    return f and "%s\t%d\t%d" % (f, sm.getLineNumber(loc)-1, sm.getColumnNumber(loc)-1)
E = sorted({(str(d.code).split("(")[-1].strip(")"), *(written(d.location) or "?\t0\t0").split("\t")[:2]) for d in diags if d.isError()})
json.dump(E, open(errf, "w"))
if out == "-": print("ERRS", len(E)); sys.exit()
P = {}; kind = {}; errs = collections.Counter(); refs = collections.defaultdict(set)
def find(x):
    P.setdefault(x, x)
    while P[x] != x: P[x] = P[P[x]]; x = P[x]
    return x
def union(a, b):
    if a and b: P[find(a)] = find(b)
def plain(loc): return not sm.isMacroLoc(loc) or sm.isMacroArgLoc(loc)
def decl(sym):
    d = written(sym.location)
    if d:
        find(d); kind.setdefault(d, type(sym).__name__)
        if not plain(sym.location): kind[d] = "macro"
    return d
def put(tok, sym):
    if not tok or sym is None or tok.valueText != sym.name: return
    k = written(tok.location)
    if not k or not plain(tok.location): return
    d = decl(sym)
    if d: refs[k].add(d)
seen = set()
def named_args(syn, sub):
    a = getattr(syn, "arguments", None) or getattr(syn, "argList", None)
    if a is None: return
    for p in a.parameters:
        if type(p).__name__ == "NamedArgumentSyntax":
            for x in sub.arguments:
                if x.name == p.name.valueText: put(p.name, x)
def halves(sub, proto):
    union(decl(sub), decl(proto))
    A = {x.name: x for x in proto.arguments}
    for x in sub.arguments:
        if x.name in A: union(decl(x), decl(A[x.name]))
def v(n):
    k = type(n).__name__
    try:
        if k == "CallExpression":
            if n.isSystemCall or n.syntax is None: return
            s = n.syntax
            if type(s).__name__ == "InvocationExpressionSyntax": put(s.left.getLastToken(), n.subroutine); named_args(s, n.subroutine)
            else: put(s.getLastToken(), n.subroutine)
        elif k == "NewClassExpression":
            c = n.constructorCall
            if type(c).__name__ == "CallExpression": named_args(n.syntax, c.subroutine)
        elif k in ("NamedValueExpression", "HierarchicalValueExpression") and n.syntax is not None:
            put(n.syntax.getLastToken() if type(n.syntax).__name__ in ("IdentifierNameSyntax", "ScopedNameSyntax") else n.syntax.getFirstToken(), n.symbol)
        elif k == "MemberAccessExpression" and n.syntax is not None and type(n.syntax).__name__ in ("MemberAccessExpressionSyntax", "ScopedNameSyntax"): put(n.syntax.getLastToken(), n.member)
        elif k == "SubroutineSymbol":
            d = decl(n)
            if n.override is not None and d: union(d, decl(n.override))
            if n.prototype is not None: halves(n, n.prototype)
            for a in n.arguments: decl(a)
        elif k == "MethodPrototypeSymbol":
            d = decl(n)
            if n.override is not None and d: union(d, decl(n.override))
            if n.subroutine is not None: halves(n.subroutine, n)
        elif k == "InstanceSymbol":
            decl(n)
            s = n.syntax
            if type(s).__name__ == "HierarchicalInstanceSyntax":
                for c in s.connections:
                    if type(c).__name__ == "NamedPortConnectionSyntax":
                        q = n.body.findPort(c.name.valueText)
                        if q is not None: put(c.name, q)
                pa = getattr(s.parent, "parameters", None)
                if pa is not None:
                    M = {x.name: x for x in n.body.parameters}
                    for c in pa.parameters:
                        if type(c).__name__ == "NamedParamAssignmentSyntax" and c.name.valueText in M: put(c.name, M[c.name.valueText])
        elif k == "PortSymbol":
            if n.internalSymbol is not None and n.internalSymbol.name == n.name: union(decl(n), decl(n.internalSymbol))
        elif k == "ModportPortSymbol":
            if n.internalSymbol is not None and n.internalSymbol.name == n.name: union(decl(n), decl(n.internalSymbol))
        elif k == "ClockVarSymbol":
            i = n.parentScope.parentScope.find(n.name) if getattr(n.parentScope, "parentScope", None) else None
            if i is not None and "ClockVar" not in type(i).__name__: union(decl(n), decl(i))
        elif k in ("ClassPropertySymbol", "VariableSymbol", "NetSymbol", "ParameterSymbol", "FieldSymbol", "EnumValueSymbol", "FormalArgumentSymbol", "TypeAliasType", "ClassType", "TypeParameterSymbol", "GenericClassDefSymbol"):
            if n.name: decl(n)
    except Exception as e: errs[k + ": " + str(e)[:90]] += 1
root.visit(v)
def classes(scope):
    for m in scope:
        k = type(m).__name__
        if k == "GenericClassDefSymbol":
            try:
                c = type(m).__dict__["defaultSpecialization"].fget(m, scope)
                if c: c.visit(v); classes(c)
            except Exception as e: errs["generic " + str(e)[:90]] += 1
        elif k == "ClassType": classes(m)
for p in comp.getPackages(): classes(p)
for u in root.compilationUnits: classes(u)
g = {d: find(d) for d in P}
json.dump({"refs": {k: sorted({g[d] for d in x}) for k, x in refs.items()}, "decls": g, "kind": kind}, open(out, "w"))
print("TRUTH", out, "refs", len(refs), "decls", len(g), "groups", len(set(g.values())), "errors", len(E), dict(errs.most_common(6)), collections.Counter(e[0] for e in E).most_common(6))
