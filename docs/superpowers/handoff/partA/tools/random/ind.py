# do ports of one header take two indents without a macro line before them?
import random,subprocess,sys,re,os
src=open('validp.py').read(); exec(src[:src.index("d=f'")].replace("sys.argv[2]","'0'").replace("sys.argv[3],sys.argv[4]","'',''"))
d=S+'/partA/t/ind'; os.makedirs(d,exist_ok=True); two=mac=0
for i in range(1500):
    open(d+'/lazyverilog.toml','w').write(cfg().replace('align = true','align = false')); t=text(); open(d+'/x.sv','w').write(t)
    o=subprocess.run([S+'/tools/fmt-partA-base8',d+'/x.sv'],capture_output=True,text=True).stdout
    for m in re.split(r'(?m)^endmodule',o):
        if not re.search(r'\)\($|^\($|^module mm\($',m,re.M): continue
        m=re.sub(r'(?s)// verilog_format: off.*?verilog_format: on','',m); ind={}; prev=''
        for l in m.split('\n'):
            if re.match(r' *(input|output|inout|ref|my_t|bus_if|interface|pkg|cls|my_if)\b',l) and prev.rstrip().endswith((',','(','t','r','one','c','own')) : ind.setdefault(len(l)-len(l.lstrip()),l)
            if l.strip() and not l.startswith('`') and '//' not in l[:3] : prev=re.sub(r'\s*(//.*|/\*.*\*/)$','',l)
        if len(ind)>1:
            if '`PORTS' in m: mac+=1
            else:
                two+=1
                if two<4: print('----',ind); print(m[:900])
print('two indents without a macro line',two,'with',mac)
