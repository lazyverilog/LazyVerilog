# overview: names cut to the same letters in one module
import sys, re, collections
def gut(path):
    f = m = None; out = collections.OrderedDict()
    for l in open(path):
        if l.startswith('########'): f = l.split('/')[-1].strip()
        g = re.search(r'\| (?:module|interface) (\S+)', l); 
        if g: m = (f, g.group(1)); out.setdefault(m, set())
        g = re.match(r'^(\S+) [<=-][=-]*>?\|', l)
        if g and m: out[m].add(re.sub(r'[\[:*].*', '', g.group(1)))
    return out
o, F = gut(sys.argv[1]+'/over.txt'), gut(sys.argv[1]+'/full.txt'); amb = mods = 0; ex = []
for m, S in o.items():
    cut = [s for s in S if '..' in s]; mods += bool(cut); bad = []
    for s in cut:
        a, b = s.split('..', 1); hit = [x for x in F.get(m, ()) if x.startswith(a) and x.endswith(b) and len(x) > len(s)]
        if len(hit) > 1: bad.append((s, hit[:4]))
    amb += bool(bad)
    if bad: ex.append((m, bad[:2]))
print(f'{len(o)} modules, {mods} with cut port names, {amb} where a cut name fits two or more ports'); [print('  ', e) for e in ex[:4]]
