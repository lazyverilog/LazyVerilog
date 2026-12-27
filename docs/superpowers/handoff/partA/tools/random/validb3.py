# validb.py SEED N NEW BASE KINDS [ml]: random valid bodies; KINDS of v(ariables) s(tatements) i(nstances) e(nums) m(odports) p(orts in a body)
import random,subprocess,sys,os,re,collections
S='/tmp/claude-0/s/766661785213/scratchpad'; random.seed(int(sys.argv[1])); n,new,base,kinds=int(sys.argv[2]),sys.argv[3],sys.argv[4],sys.argv[5]; ml='ml' in sys.argv; PR=.12 if 'dn' in sys.argv else .03 if 'rg' in sys.argv else 0
src=open('fuzz.py').read(); exec(src[src.index('def cfg'):src.index('bad=ok')])
R=random.choice
nm=['a','bbbb','ccccccccc','\\e ','x','yy','longer_name_here','z','\\esc+a ','\\b[1] ','data_q','n1']
mn=nm+['`NM','`CAT(a, b)']
ty=['logic','logic','reg','wire','bit','int','int unsigned','my_t','pkg::cfg_t','cls#(int, 3)::t','p::t#(1, 2)','`T','`T(a, b)','logic signed','virtual my_if.mp','real','static int','automatic logic','const int','my_if.mp','tri','string']
pk=['','','','[7:0]','[W-1:0]','[3:0][1:0]','[`M(a, b)-1:0]']; up=['','','','[2]','[3][4]','[$]','[f(1, 2):0]']
df=['','','','= 1',"= '{0, 1}",'= {a, b}','= f(x, y)','= DEF','= c ? x : y','= \\esc+z ',"= '{default: 0}"]
ex=['1','a','f(x, y)','{a, b}','c ? x : y','\\esc+z ','a + b * c','`M(a, b)',"'{0, 1}",'x[3:0]','p.q[2].r',"4'hF"]
C=['']*26+['/* c */','/* long comment */']+(['/* one\n  two */','/* o\n     two more words */'] if ml else [])
RG=['\n`ifdef W\n','\n`endif\n']*0+['\n// verilog_format: off\n// verilog_format: on\n','\n// verilog_format: off\n   /* z  */\n// verilog_format: on\n','\n`ifdef X\n`endif\n','\n`ifndef Q\n`else\n`endif\n',' // cc\n']
DN='dn' in sys.argv
cm=lambda:(R(RG) if random.random()<PR else ' '+R(C)+' ')
cmt=lambda:R(['']*8+[' // t',' // trailing one',' /* z */'])
def between(): return R(['']*14+['\n','// own\n','/* own */\n','`ifdef X\n`endif\n','// verilog_format: off\nxx  yy ;\n// verilog_format: on\n'])
def dcl(names): return ','.join(cm()+R(names)+cm()+R(up)+cm()+R(df)+cm() for _ in range(R([1,1,1,2,3])))
def var():
    t=R(ty); p=R(pk) if t in('logic','reg','wire','bit','logic signed','my_t','tri') else ''
    return R(['']*9+['(* k *) '])+t+cm()+p+dcl(mn)+';'
def bport():
    t=R(['','','logic','reg','wire','my_t','`T','logic signed','p::t#(1, 2)']); p=R(pk)
    return R(['input','output','inout'])+cm()+t+cm()+p+' '+dcl(mn)+';'
lhs=lambda:R([R(nm),R(nm)+'[3]','{a, b}','p.q[2].r',R(nm)+'[W-1:0]','x.y'])
def st(proc):
    if not proc: return R(['','','l1: '])*0+'assign'+cm()+R(['','','#1 '])+lhs()+cm()+'='+cm()+R(ex)+cm()+';'
    r=random.random()
    if r<.8: return R(['']*7+['lab: '])+lhs()+cm()+R(['=','=','<=','+=','|=','<<='])+cm()+R(['']*6+['#1 '])+R(ex)+cm()+';'
    if r<.9: return R(['if (a) ','for (int i = 0; i < 2; i++) '])+'begin '+st(1)+' '+st(1)+' end'
    return 'f(a, b);'
def conn():
    r=random.random(); w=cm
    if r<.06: return '.*'
    if r<.16: return '.'+R(nm)
    return '.'+cm()+R(nm)+cm()+'('+cm()+R(ex+[''])+cm()+')'
def excl(f):
    g=lambda:cm()+f()+cm()
    return R([lambda:'\n`ifdef A\n'+g()+'\n`endif\n`ifdef B\n'+g()+'\n`endif\n',
              lambda:'\n`ifdef A\n'+g()+cmt()+'\n`else\n'+g()+cmt()+'\n`endif\n,',
              lambda:'\n`ifdef A\n'+g()+',\n`else\n'+R(RG)+g()+'\n,'+R(RG)+'\n`endif\n',
              lambda:g()+'\n`ifdef A\n,'+g()+'\n`endif\n,'])()
def lst(f,k,sep=True):
    o=[]
    for j in range(k):
        e=f(); last=j==k-1
        if DN and random.random()<.15: o.append(excl(f)+('' if not last else '')); continue
        if random.random()<.1 and not last: e='\n`ifdef X\n'+e+',\n`else\n'+f()+',\n`endif\n'; o.append(e); continue
        if random.random()<.05: o.append(R(['\n// own\n','\n/* own */\n','\n\n']))
        o.append(cm()+e+cm()+('' if last else ',')+cmt()+R(['\n','\n',' ']) if True else '')
        if o[-1].rstrip(' ').endswith(('t','one')) : o[-1]=o[-1].rstrip(' ')+'\n'
    return ''.join(o)
def inst():
    p=R(['',' #('+lst(conn,random.randint(1,4))+'\n)']); return R(['sub','my_mod','p_x'])+p+' '+R(nm)+' '+R(['','','[1:0] '])+'(\n'+lst(conn,random.randint(1,7))+'\n);'
def ev():
    if DN and (EA or random.random()<.15): return R(['','= 1','=\n`ifdef W\n 8\n`else\n 9\n`endif\n','= // c\n`ifdef W\n8\n`else\n7\n`endif\n','='+R(RG)+'1','= 1 +\n`ifdef W\n1\n`else\n2\n`endif\n'])
    return R(['','= 1',"= 2'b01",'= A | B','= \\e '])
EA=0
def enum(): return 'typedef enum'+R([' ',' logic [1:0] '])+'{\n'+lst(lambda:R(nm)+cm()+R(['','','[3]'])+cm()+ev(),random.randint(1,7))+'\n} '+R(['e_t','state_e'])+';'
def modp(): return 'modport'+' '+R(nm)+' (\n'+lst(lambda:R(['input ','output ','inout ','ref ','(* k *) input ','import '])+cm()+R(nm)+(R(['',', x'])),random.randint(1,7))+'\n);'
def seq(f,k): return ''.join(between()+f()+cmt()+'\n' for _ in range(k))
def text():
    global EA; EA=random.random()<.3
    o=''
    for k in kinds:
        m=random.randint(1,9)
        if k=='v': o+='module mv;\n'+seq(var,m)+'function void f();\n'+seq(var,3)+'endfunction\ntypedef struct packed {\n'+seq(lambda:'logic'+cm()+R(pk)+' '+R(nm)+cm()+R(up)+';',3)+'} s_t;\nendmodule\n'
        if k=='s': o+='module ms;\n'+seq(lambda:st(0),m)+'always_comb begin\n'+seq(lambda:st(1),m)+'case (a)\n'+''.join(f"2'd{j}: {st(1) if j%2 else lhs()+' = '+R(ex)+';'}\n" for j in range(3))+'endcase\nend\nparameter W = 1;\nlocalparam int LONG_NAME = 2;\nendmodule\n'
        if k=='i': o+='module mi;\n'+''.join(inst()+'\n' for _ in range(3))+'endmodule\n'
        if k=='e': o+='module me;\n'+''.join(enum()+'\n' for _ in range(3))+'endmodule\n'
        if k=='m': o+='interface ifc;\n'+''.join(modp()+'\n' for _ in range(3))+'endinterface\n'
        if k=='p': o+='module mp(a, b);\n'+seq(bport,m)+'task t;\n'+seq(bport,3)+'endtask\nendmodule\n'
    return o
d=f'{S}/partA/t/vb{sys.argv[1]}'; os.makedirs(d,exist_ok=True)
ref=bad=ch=idem=bid=0
for i in range(n):
    c=cfg() if not DN or random.random()<.7 else re.sub(r'(\w+_width|align_adaptive) = \w+\n','',cfg()); t=text(); open(d+'/lazyverilog.toml','w').write(c); open(d+'/x.sv','w').write(t)
    a,b=[subprocess.run([f,d+'/x.sv'],capture_output=True) for f in(base,new)]
    ref+=b.returncode!=0
    if b.returncode==0:
        if re.sub(rb'\s',b'',b.stdout)!=re.sub(r'\s','',t).encode(): ch+=1; open(f'{d}/ch{ch}.sv','w').write(t)
        open(d+'/y.sv','wb').write(b.stdout); idem+=subprocess.run([new,d+'/y.sv'],capture_output=True).stdout!=b.stdout
        open(d+'/z.sv','wb').write(a.stdout); bid+=subprocess.run([base,d+'/z.sv'],capture_output=True).stdout!=a.stdout
    if (a.returncode,a.stdout)!=(b.returncode,b.stdout): bad+=1; open(f'{d}/bad{bad}.sv','w').write(t); open(f'{d}/bad{bad}.toml','w').write(c)
print(kinds,'ml' if ml else '','runs',n,'refused',ref,'text changed',ch,'not idempotent',idem,'base',bid,'differ',bad)
