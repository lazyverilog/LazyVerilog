"""Truth per written argument from slang. horacle.py out.json incdir... -- file...
key file\tline\tbytecol -> [names seen], callee kind; '!sys' = built-in / system call."""
import json, sys, pyslang
from pyslang import ast, syntax
if sys.argv[2][0] == "@": sys.argv[2:] = open(sys.argv[2][1:]).read().split("\n")
i = sys.argv.index("--")
out, incs, files = sys.argv[1], sys.argv[2:i], sys.argv[i+1:]
sm = pyslang.SourceManager()
for d in incs: sm.addUserDirectories(d)
bag = pyslang.Bag()
comp = ast.Compilation(bag)
for f in files: comp.addSyntaxTree(syntax.SyntaxTree.fromFile(f, sm, bag))
root = comp.getRoot(); diags = comp.getAllDiagnostics()
truth, errs, ncalls = {}, {}, [0]
def written(loc):
    for _ in range(50):
        if not sm.isMacroLoc(loc): break
        loc = sm.getOriginalLoc(loc) if sm.isMacroArgLoc(loc) else sm.getExpansionLoc(loc)
    f = str(sm.getFullPath(loc.buffer)).replace("\\", "/")
    return f and "%s\t%d\t%d" % (f, sm.getLineNumber(loc)-1, sm.getColumnNumber(loc)-1)
def args_of(syn):
    k = type(syn).__name__
    if k == "InvocationExpressionSyntax": return syn.arguments
    if k == "NewClassExpressionSyntax": return syn.argList
    if k == "ArrayOrRandomizeMethodExpressionSyntax": return args_of(syn.method)
def note(syn, names, what):
    a = args_of(syn) if syn is not None else None
    if a is None: return
    ncalls[0] += 1
    n = 0
    for p in a.parameters:
        k = type(p).__name__
        if k in ("OrderedArgumentSyntax", "EmptyArgumentSyntax", "NamedArgumentSyntax"):
            if k == "OrderedArgumentSyntax":
                key = written(p.getFirstToken().location)
                name = "!sys" if names is None else names[n] if n < len(names) else "!extra"
                if key:
                    e = truth.setdefault(key, [[], what])
                    if name not in e[0]: e[0].append(name)
            n += 1
def visit(n):
    k = type(n).__name__
    try:
        if k == "CallExpression":
            if n.isSystemCall: note(n.syntax, None, str(n.subroutineName))
            else: note(n.syntax, [a.name for a in n.subroutine.arguments], n.subroutine.hierarchicalPath)
        elif k == "NewClassExpression":
            c = n.constructorCall
            if c is not None and type(c).__name__ == "CallExpression":
                note(n.syntax, [a.name for a in c.subroutine.arguments], c.subroutine.hierarchicalPath)
    except Exception as e:
        errs[type(e).__name__+": "+str(e)[:90]] = errs.get(type(e).__name__+": "+str(e)[:90], 0)+1
root.visit(visit)
def classes(scope):
    for m in scope:
        k = type(m).__name__
        if k == "GenericClassDefSymbol":
            try:
                c = type(m).__dict__["defaultSpecialization"].fget(m, scope)
                if c: c.visit(visit); classes(c)
            except Exception as e: errs[str(e)[:90]] = errs.get(str(e)[:90], 0)+1
        elif k == "ClassType": classes(m)
for p in comp.getPackages(): classes(p)
for u in root.compilationUnits: classes(u)
json.dump(truth, open(out, "w"))
print("ORACLE", out, "args", len(truth), "calls", ncalls[0], "errors", sum(d.isError() for d in diags), errs)
if "-v" in sys.argv or len(files) < 40:
    de = pyslang.DiagnosticEngine(sm)
    for d in [d for d in diags if d.isError()][:25]: print("  ", written(d.location), d.code)
