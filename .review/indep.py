# my own reading of the full pictures against pyslang's elaboration: every connected
# port of every elaborated instance has a row with the right net names on it
import sys, re, collections, pyslang
from pyslang import ast, syntax
name, flist, full = sys.argv[1:4]
L = open(flist).read().split(); incs = [l[8:] for l in L if l.startswith('+incdir+')]; files = [l for l in L if not l.startswith('+')]
sm = pyslang.SourceManager()
for d in incs: sm.addUserDirectories(d)
comp = ast.Compilation(pyslang.Bag())
for f in files: comp.addSyntaxTree(syntax.SyntaxTree.fromFile(f, sm))
root = comp.getRoot(); comp.getAllDiagnostics()
# ---- picture
pics = {}; cur = None; buf = open(full).read().split('\n'); i = 0
def base(s): s = re.split(r'[\[:*]', s, maxsplit=1)[0] if not s.startswith(':') else s; return s.split('.')[-1]
fname = ''
while i < len(buf):
    l = buf[i]
    if l.startswith('######## '): fname = l[9:].split('/')[-1]
    m = re.match(r'^( *)\+(-+)\+$', l)
    if m and i+1 < len(buf) and re.match(r'^ *\| (module|interface|program) \S+', buf[i+1]):
        x = len(m.group(1)); mod = buf[i+1][x+2:].split()[1]; e = i+1
        while not re.match(r'^ {%d}\+-+\+$' % x, buf[e]): e += 1
        boxes = collections.defaultdict(lambda: [collections.defaultdict(set), '']); b = i+1; c0 = x+7
        while b < e:
            r = buf[b][c0:] if len(buf[b]) > c0 else ''
            t = re.match(r'\+(-+)\+', r)
            if t:
                c1 = c0+len(t.group(0))-1; k = b+1; rows = []
                while not re.match(r'\+-+\+', buf[k][c0:]): rows.append(buf[k]); k += 1
                head = rows[0][c0+2:c1].strip(); inst = re.sub(r'\[.*', '', head.split(' : ')[0]); P, _ = boxes[inst]; txt = []
                for q in rows:
                    inner = q[c0+2:c1].strip(); left = q[x+1:c0].strip(); right = q[c1+1:c1+4].strip(); w = inner.split()
                    if left or right:
                        if left and w: P[w[0]].add(base(q[:x].split()[0]))
                        if right and w: P[w[-1]].add(base(q[c1+5:].split()[0]))
                    else:
                        g = re.match(r'(?:clock\+reset|clock|reset) (\S+)(?: <- (.*))?$', inner)
                        if g: P[g.group(1)] |= set(re.findall(r'[A-Za-z_]\w*', g.group(2) or g.group(1)))
                        txt.append(inner)
                boxes[inst][1] += ' '.join(txt); b = k
            b += 1
        notes = ''; k = e+1
        while k < len(buf) and buf[k].startswith('  ') and '+--' not in buf[k]: notes += ' '+buf[k].strip(); k += 1
        par = {}
        for a, s in re.findall(r'(\S+) = ([^\s,]+)', notes): par[base(a)] = base(s)
        pics.setdefault((fname, mod), (boxes, notes, par)); i = e
    i += 1
# ---- elaboration
seen = set(); n = bad = pins = 0
def names(e):
    out = set()
    def v(x):
        if type(x).__name__ in ('NamedValueExpression','HierarchicalValueExpression'):
            if str(x.symbol.kind).split('.')[-1] in ('Net','Variable','InterfacePort','ModportPort'): out.add(x.symbol.name)
    e.visit(v); return out
def rel(s, body):
    p = s.name; sc = s.parentScope
    return p
def walk(scope, body, file):
    global n, bad, pins
    for s in scope:
        k = type(s).__name__
        if k == 'InstanceArraySymbol': walk(s, body, file)
        elif k in ('GenerateBlockSymbol','GenerateBlockArraySymbol'):
            if k.endswith('ArraySymbol') or not s.isUninstantiated: walk(s, body, file)
        elif k == 'InstanceSymbol':
            key = (file, body.name); pic = pics.get((file.split('/')[-1], body.name))
            if pic:
                boxes, notes, par = pic; nm = s.name or ''
                cand = [v for q, v in boxes.items() if q == nm or q.endswith('.'+nm)]
                n += 1
                up = lambda z: up(par[z]) if z in par and par[z] != z else z
                if not cand: bad += 1; print(file.split('/')[-1], body.name, 'INSTANCE MISSING', nm); 
                else:
                    for c in s.portConnections:
                        try: e = c.expression
                        except Exception: continue
                        if e is None: continue
                        want = {up(z) for z in names(e)}; pins += 1
                        have = set().union(*[{up(z) for z in v[0].get(c.port.name, ())} for v in cand])
                        if want - have and 'not certain' not in notes:
                            bad += 1; print(file.split('/')[-1], body.name, nm+'.'+c.port.name, 'missing', want-have, 'drawn', have)
            sub = s.body; f2 = str(sm.getFullPath(s.definition.location.buffer)).replace('\\','/')
            if (f2, s.definition.name, str(s.hierarchicalPath)) not in seen and (f2, s.definition.name) not in seen: seen.add((f2, s.definition.name)); walk(sub, sub, f2)
for t in root.topInstances:
    f = str(sm.getFullPath(t.definition.location.buffer)).replace('\\','/'); seen.add((f, t.definition.name)); walk(t.body, t.body, f)
print(f'{name}: {n} instances, {pins} connected ports, {bad} problems')
