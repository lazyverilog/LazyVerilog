import random,subprocess,sys,os
S='/tmp/claude-0/s/766661785213/scratchpad'; random.seed(int(sys.argv[1])); n=int(sys.argv[2])
base,new=os.environ.get('BASE',S+'/tools/fmt-partA-base4'),sys.argv[3] if len(sys.argv)>3 else S+'/partA/fmt-shadow'
import glob; FL=[f for f in glob.glob(S+"/corpus/**/*.*v*",recursive=True) if f.endswith((".sv",".svh",".v")) and os.path.getsize(f)<60000]
d=f'{S}/partA/t/fz{sys.argv[1]}'; os.makedirs(d,exist_ok=True)
names=['a','bbbb','ccccccccc','\\e ','x','yy','longer_name_here','z','\\esc+a ','\\b[1] ','bb','d']
def mut(t):
    L=t.split('\n')
    for _ in range(random.randint(0,12)):
        i=random.randrange(len(L)); r=random.random()
        if r<.3: L.insert(i,random.choice(['// c','','/* q */','`ifdef Q','`endif','`else','// verilog_format: off','// verilog_format: on','`M(1)']))
        elif r<.6: L[i]=L[i].replace(random.choice(names),random.choice(names),1)
        elif r<.8: j=random.randrange(len(L)); L.insert(i,L[j])
        else: L[i]=L[i].replace(',',random.choice([', /* k */',' /* k */,',',//k\n']),1)
    return '\n'.join(L)
def cfg():
    b=lambda:random.choice(['true','false']); w=lambda:random.choice([0,0,1,3,5,8,13])
    t=f'[format]\nindent_size = {random.choice([2,2,3,4,8])}\ntab_align = {b()}\ncolumn_limit = {random.choice([0,0,40,60,100])}\n'
    t+=f'[format.statement]\nalign = true\nalign_adaptive = {b()}\nlhs_min_width = {w()}\n'
    for s,k in(('port_declaration',5),('var_declaration',4)): t+=f'[format.{s}]\nalign = true\nalign_adaptive = {b()}\n'+''.join(f'section{i}_min_width = {w()}\n' for i in range(1,k+1))
    t+=f'[format.instance]\nalign = true\nalign_adaptive = {b()}\ninstance_port_name_width = {w()}\ninstance_port_between_paren_width = {w()}\ninstance_parameter_name_width = {w()}\ninstance_parameter_between_paren_width = {w()}\n'
    t+=f'[format.enum_declaration]\nalign = true\nalign_adaptive = {b()}\nenum_name_min_width = {w()}\nenum_value_min_width = {w()}\n[format.modport]\nalign = true\nalign_adaptive = {b()}\ndirection_min_width = {w()}\nsignal_min_width = {w()}\n'
    t+=f'[format.spacing]\nassignment_operator_spacing = "{random.choice(["both","both","none","after","before"])}"\n'
    return t
bad=ok=ref=0
for i in range(n):
    open(d+'/lazyverilog.toml','w').write(cfg()); open(d+'/x.sv','w').write(mut(open(random.choice(FL),errors="replace").read()))
    a,b=[subprocess.run([f,d+'/x.sv'],capture_output=True) for f in(base,new)]
    ref+=a.returncode!=0; ok+=1
    if (a.returncode,a.stdout)!=(b.returncode,b.stdout):
        bad+=1
        if bad<=6:
            open(f'{d}/bad{bad}.toml','w').write(open(d+'/lazyverilog.toml').read()); open(f'{d}/bad{bad}.txt','w').write(open(d+'/x.sv').read())
            import difflib; print(f'== bad{bad}',a.returncode,b.returncode); print('\n'.join(list(difflib.unified_diff(a.stdout.decode().split('\n'),b.stdout.decode().split('\n'),n=1,lineterm=''))[:14]))
print('runs',ok,'refused',ref,'differ',bad)
