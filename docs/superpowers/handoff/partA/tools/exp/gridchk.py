import subprocess,os,re,glob,sys
S='/tmp/claude-0/s/766661785213/scratchpad/partA'
bad=n=0
for f in glob.glob('/tmp/claude-0/s/766661785213/scratchpad/corpus/**/*.*v',recursive=True):
    t=open(f,errors='replace').read()
    if '(*' not in t: continue
    d=S+'/t/gc'; os.makedirs(d,exist_ok=True); open(d+'/lazyverilog.toml','w').write(open(S+'/cfg/'+sys.argv[2]+'.toml').read()); open(d+'/x.sv','w').write(t)
    o=subprocess.run([S+'/fmt-'+sys.argv[1],d+'/x.sv'],capture_output=True).stdout.decode()
    for l in o.split('\n'):
        if not re.match(r'\s*\(\*(?!\))',l): continue
        c=re.sub(r'//.*','',l).rstrip()
        for m in re.finditer(r'\S {2,}(?=\S)',c):
            n+=1
            if m.end()%4: bad+=1; print(l) if bad<6 else 0
print(sys.argv[1:],'aligned',n,'off grid',bad)
