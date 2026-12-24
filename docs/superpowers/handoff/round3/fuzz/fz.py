import random,subprocess,sys,collections
R=sys.argv[1]; N=int(sys.argv[2]); CM=float(sys.argv[3]); random.seed(int(sys.argv[4])); IF=len(sys.argv)>5
names=['a','bb','ccc','dddddddddd','eeeeeeeeeeeeeeee','ffffffffffffffffffffffff']
n=lambda:random.choice(names)
def expr(): return random.choice([lambda:f"{n()} < {n()} ;",lambda:f"{n()} inside {{ 1 , [ 2 : 3 ] , {n()} }} ;",lambda:f"{n()} == {n()} + {n()} && {n()} != {n()} ;",lambda:f"{n()} dist {{ 1 := 2 , {n()} :/ 3 }} ;",lambda:f"soft {n()} == 1 ;",lambda:f"solve {n()} before {n()} ;",lambda:f"{n()} -> {n()} > g( {n()} , {n()} ) ;"])()
def item(d):
    k=random.random()
    if d<=0 or k<.65: return expr()
    if k<.75: return f"if ( {n()} && {n()} ) {{ {body(d-1)} }}"+(f" else {{ {body(d-1)} }}" if random.random()<.5 else '')
    if k<.82: return f"foreach ( {n()} [ i ] ) {{ {body(d-1)} }}"
    if k<.9: return f"if ( {n()} ) {expr()}"+(f" else {expr()}" if random.random()<.5 else '')
    return f"{n()} -> {{ {body(d-1)} }}"
def body(d): return ' '.join(item(d) for _ in range(random.choice([1,1,2,3])))
def rz(d=2): return f"r.randomize() with {{ {body(d)} }}"
def stmt():
    return random.choice([lambda:f"foo( {rz()} ) ;",lambda:f"foo( {n()} , {n()} , {rz()} ) ;",lambda:f"foo( {n()} , {rz()} , {n()} ) ;",lambda:f"void'( {rz()} ) ;",
    lambda:f"if ( ! {rz()} ) x = 1 ;",lambda:f"if ( {n()} && {rz()} ) begin x = 1 ; end else y = 2 ;",lambda:f"while ( {rz()} ) x = 1 ;",lambda:f"assert ( {rz()} ) else $error( {n()} ) ;",
    lambda:f"y = f( {n()} , {rz()} ) ;",lambda:f"`uvm_do_with( {n()} , {{ {body(2)} }} )\n",lambda:f"`uvm_do_on_with( {n()} , {n()} , {{ {body(2)} }} )\n",lambda:f"`DV_CHECK( {n()} , {body(2)} )\n",lambda:f"`DV_CHECK( {rz()} , \"m\" )\n",lambda:f"y = foo( {n()} , g( {n()} , {rz()} ) ) ;"])()
def lay(s):
    p=random.choice([0,.1,.3]); o=''
    for t in s.split(' '):
        o+=t
        r=random.random()
        if r<CM and t: o+=random.choice([' // c\n','\n// own\n',' /* b */ '])
        elif IF and t.endswith(';') and r<CM+.05: o+='\n`ifdef X\n z < 1;\n`else\n w < 2;\n`endif\n'
        elif r<CM+p: o+='\n'
        else: o+=' '
    return o
def run(b,f):
    try: p=subprocess.run([f'{R}/bin/{b}',f],capture_output=True,timeout=20)
    except subprocess.TimeoutExpired: return 'T',b''
    return p.returncode,p.stdout.decode()
def shape(o):
    L=o.split('\n'); st=[]; bad=[]
    for i,l in enumerate(L):
        c=l.split('//')[0]
        lead=len(l)-len(l.lstrip())
        first=True
        for j,ch in enumerate(c):
            if ch in '{': st.append((i,c[j+1:].strip()=='' ,lead))
            if ch=='}' and st:
                a,brk,ld=st.pop()
                sl=c[:j].strip()==''
                if a!=i and brk!=sl and ('with' in L[a] or '->' in L[a] or 'if (' in L[a] or 'foreach' in L[a] or '_with(' in L[a]) and 'inside' not in L[a]: bad.append(('half',i+1))
                elif a!=i and brk and sl:
                    k=a+1
                    while k<i and not L[k].strip(): k+=1
                    bl=len(L[k])-len(L[k].lstrip())
                    if k<i and L[k].strip()[0]!='`' and bl!=lead+2: bad.append(('body',i+1))
                    if L[a].lstrip().startswith(('if','foreach','else','}')) and not L[a].count('with') and lead!=ld: bad.append(('close',i+1))
    return bad
C=collections.Counter(); ex={}
for it in range(N):
    s=lay(stmt()); src=f"module m;\ninitial begin\n{s}\nend\nendmodule\n"
    for c in ['nl','l40','l60','l80','aa']:
        f=f'{R}/probes/fz/{c}/t.sv'; open(f,'w').write(src)
        got={}
        for b in ('new','r1','base'):
            r,o=run(b,f)
            if r!=0: got[b]={'exit'+str(r)}; continue
            open(f.replace('t.sv','u.sv'),'w').write(o); r2,o2=run(b,f.replace('t.sv','u.sv'))
            g=set()
            if o2!=o: g.add('nonidem')
            g|={x for x,_ in shape(o)}
            got[b]=g
            if b=='new': out=o
        for x in got['new']:
            key=(x,'nl' if c=='nl' else 'lim','r1 '+('Y' if x in got['r1'] else 'n'),'base '+('Y' if x in got['base'] else 'n'))
            C[key]+=1
            if key not in ex or len(src)<len(ex[key][1]): ex[key]=(c,src,out)
for k,v in sorted(C.items()): print(v,k)
for k,(c,s,o) in ex.items(): print('#####',k,c); print(s); print('--->'); print(o)
