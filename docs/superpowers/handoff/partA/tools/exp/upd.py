# upd.py <filter>: rewrites expected lines of failed `actual == expected` checks to the output; review the diff after
import subprocess,sys,re,xml.etree.ElementTree as ET
W='/tmp/claude-0/s/766661785213/scratchpad/partA/wt-ansi'
x=subprocess.run([W+'/build/lazyverilog-tests',sys.argv[1],'-r','xml'],capture_output=True,cwd=W).stdout.decode()
x=x[x.index('<?xml'):x.rindex('</Catch2TestRun>')+17]; x=re.sub(r'(?m)^\[scaling\].*\n|^\[consumer.*\n','',x)
fails=[]
for tc in ET.fromstring(x).iter('TestCase'):
    for e in tc.iter('Expression'):
        if e.get('success')=='false': fails.append((e.get('filename'),int(e.get('line')),tc.get('name'),e.find('Expanded').text))
print(len(fails),'failed checks'); seen=set()
esc=lambda l:l.replace('\\','\\\\').replace('"','\\"')
for f,line,name,exp in fails:
    p=f if f.startswith('/') else W+'/build/'+f
    m=re.match(r'\s*"(.*)"\s*==\s*"(.*)"\s*$',exp,re.S)
    if not m: print('SKIP',f,line,name,'(no equality)'); continue
    a,b=(t.split('\n') for t in m.groups())
    if len(a)!=len(b): print('SKIP',f,line,name,'(line count)'); continue
    s=open(p).read(); i=s.index('TEST_CASE("'+esc(name)) if 'TEST_CASE("'+esc(name) in s else -1
    if i<0: print('SKIP name',name); continue
    j=s.find('\nTEST_CASE(',i); j=len(s) if j<0 else j; body=s[i:j]; at=0
    ok=True
    for t,(u,v) in enumerate(zip(a,b)):
        if u==v: continue
        hit=False
        for q in (esc,lambda l:l):
            if t==0: break
            g=re.search(r'(?:"|\\n|\n)'+re.escape(q(a[t-1]))+r'(?:\\n|\n|\\n"\s*\n\s*")('+re.escape(q(v))+r')(?:\\n|\n|")',body)
            if g: body=body[:g.start(1)]+q(u)+body[g.end(1):]; hit=True; break
        if hit: continue
        for q in (esc,lambda l:l):
            o,n=q(v),q(u)
            for pre,post in (('"','\\n'),('\\n','\\n'),('\n','\n'),('"','"')):
                k=body.find(pre+o+post)
                if k>=0: body=body[:k]+pre+n+post+body[k+len(pre+o+post):]; hit=True; break
            if hit: break
        if not hit: ok=False; print('MISS',f,line,repr(v),'->',repr(u))
    open(p,'w').write(s[:i]+body+s[j:])
