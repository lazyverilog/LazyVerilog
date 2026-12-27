# validp.py SEED N NEW BASE [ml]: random valid ANSI headers; ml = with comments over lines
import re,random,subprocess,sys,os,re,collections
S='/tmp/claude-0/s/766661785213/scratchpad'; random.seed(int(sys.argv[1])); n,new,base=int(sys.argv[2]),sys.argv[3],sys.argv[4]; ml='ml' in sys.argv; RP=.1 if 'dn' in sys.argv else .02 if 'rg' in sys.argv else 0
src=open('fuzz.py').read(); exec(src[src.index('def cfg'):src.index('bad=ok')])
R=random.choice
names=['a','bbbb','ccccccccc','\\e ','x','yy','longer_name_here','z','\\esc+a ','\\b[1] ','`CAT(a, b)','`NM','data_q']
types=['','','logic','logic','reg','wire','wire logic','var logic','int unsigned','my_t','pkg::cfg_t','cls#(int, 3)::t','p::t#(1, 2)','`T','`T(a, b)','logic signed','virtual my_if.mp','tri','byte','integer','real']
pk=['','','','[7:0]','[W-1:0]','[3:0][1:0]','[`M(a, b)-1:0]',"[$clog2(N)-1:0]"]
up=['','','','[2]','[3][4]','[$]','[f(1, 2):0]']
df=['','','','= 1',"= '{0, 1}",'= {a, b}','= f(x, y)','= DEF','= c ? x : y','= p::Z','= \\esc+z ',"= '{default: 0}"]
C=['']*14+['/* c */','/* long comment */','/* one\n   two */','/* o\n two more words */']
RG=['\n// verilog_format: off\n// verilog_format: on\n','\n// verilog_format: off\n   /* z  */\n// verilog_format: on\n','\n`ifdef X\n`endif\n','\n`ifndef Q\n`else\n`endif\n',' // cc\n','\n`ifdef W\n[7:0]\n`endif\n','\n`ifdef W\n[7:0]\n`else\n[3:0]\n`endif\n']
def cm(): return (R(RG) if random.random()<RP else ' '+R(C)+' ')
def nl(): return R(['']*10+['\n','\n'])
def port(first):
    r=random.random()
    if r<.05 and not first: return R(names)+cm()+R(up)
    if r<.17: return R(['bus_if.master','my_if.mp','my_t','interface.slave','interface','pkg::long_type_t','cls#(4)::t','my_if'])+cm()+' '+R(names)+cm()+R(up)
    if r<.23: return R(['input','output'])+cm()+' .'+R(['o','oo'])+'('+R(['y[1]','{a, b}',''])+')'
    if r<.26: return '.q('+R(['z','{a, b}'])+')'
    if r<.29: return 'input struct packed { logic a; '+R(['','int b; '])+'} '+R(names)
    t=R(types); p=R(pk) if t.split(' ')[0] in('','logic','reg','wire','var','tri') and 'logic signed'!=t or t in('my_t',) else ''
    d=R(['input','output','inout','ref','input','output'])
    return R(['']*8+['(* k *) ','(* k = "x" *) '])+d+cm()+nl()+R(['']*15+['(* z *) '])+t+cm()+p+cm()+nl()+' '+R(names)+cm()+R(up)+cm()+R(df)+cm()
def cmt(): return R(['']*8+[' // t',' // trailing one'])
def lst(k):
    o=[]; first=True
    while k>0:
        r=random.random()
        if r<.06 and not first:
            a,b=port(1),port(1); o.append(random.choice([f'\n`ifdef X\n{a}\n`else\n{b}\n`endif\n,\n',f'\n`ifdef X\n{a},{R(RG)}{b},\n`endif\n'])) if random.random()<.5 else o.append(f'\n`ifdef X\n{a},{cmt()}\n`else\n{b},{cmt()}\n`endif\n'); k-=2; continue
        if r<.09 and not first: o.append(f'\n`ifndef X\n{port(1)},{cmt()}\n`endif\n'); k-=1; continue
        if r<.12: o.append(R(['\n`PORTS\n','\n`PORTS(1)\n','\n`PORTS(a, b) // t\n'])); continue
        if r<.15: o.append(R(['\n// own\n','\n\n','\n/* own */\n']))
        if r<.17: o.append('\n// verilog_format: off\n'+port(1)+',\n// verilog_format: on\n'); k-=1; first=False; continue
        if ml and r<.25: o.append('/* one\n   two */ ')
        o.append(R(['']*9+['/* lead */ '])+port(first)+','+R(['\n']*8+[' ',' ','\n\n'])if random.random()<.8 else port(first)+','+cmt()+'\n'); first=False; k-=1
    o.append(port(0 if first else 1)+R(['\n',' ',' // last\n',' /* l */\n','\n// c\n'])); return ''.join(o)
def text(): return ''.join('module mm'+R(['',' import p::*;',' #(parameter W = 1, N = 2)'])+' ('+R(['','\n'])+lst(random.randint(1,14))+');\nendmodule\n' for _ in range(3))
d=f'{S}/partA/t/vp{sys.argv[1]}'; os.makedirs(d,exist_ok=True)
g=collections.Counter(); ex={}; ref=bad=ch=idem=bid=0
for i in range(n):
    c=cfg() if random.random()<.7 else re.sub(r'(\w+_width|align_adaptive) = \w+\n','',cfg()); t=text(); open(d+'/lazyverilog.toml','w').write(c); open(d+'/x.sv','w').write(t)
    a,b=[subprocess.run([f,d+'/x.sv'],capture_output=True) for f in(base,new)]
    ref+=b.returncode!=0
    if b.returncode==0:
        if re.sub(rb'\s',b'',b.stdout)!=re.sub(r'\s','',t).encode(): ch+=1; open(f'{d}/ch{ch}.sv','w').write(t)
        open(d+'/y.sv','wb').write(b.stdout); r=subprocess.run([new,d+'/y.sv'],capture_output=True)
        open(d+'/z.sv','wb').write(a.stdout); bid+=subprocess.run([base,d+'/z.sv'],capture_output=True).stdout!=a.stdout
        if r.stdout!=b.stdout: idem+=1; open(f'{d}/id{idem}.sv','w').write(t); open(f'{d}/id{idem}.toml','w').write(c)
    if (a.returncode,a.stdout)!=(b.returncode,b.stdout):
        bad+=1; open(f'{d}/bad{bad}.sv','w').write(t); open(f'{d}/bad{bad}.toml','w').write(c)
print('runs',n,'refused',ref,'text changed',ch,'not idempotent',idem,'base',bid,'differ',bad)
