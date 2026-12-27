# pick.py <commit> ["<new test>" "<after test>"]...: cherry-pick, each new regression test put after the one named
import sys,subprocess
F='tests/test_formatter_regressions.cpp'
def g(*a): return subprocess.run(['git',*a],capture_output=True,text=True)
c=sys.argv[1]
r=g('cherry-pick',c)
if r.returncode:
    u=g('diff','--name-only','--diff-filter=U').stdout.split(); print('conflicts',u)
    if u!=[F]: sys.exit('stop: resolve by hand')
    g('cherry-pick','--abort'); r=g('cherry-pick','-X','ours',c); print(r.stdout[-200:],r.stderr[-300:])
def span(s,n):
    i=s.index('TEST_CASE("'+n); j=s.find('\nTEST_CASE(',i); return i,(len(s) if j<0 else j+1)
old=g('show',c+':'+F).stdout; s=open(F).read()
for n,a in zip(sys.argv[2::2],sys.argv[3::2]):
    i,j=span(old,n); t=old[i:j].strip('\n')+'\n'
    if 'TEST_CASE("'+n in s:
        i,j=span(s,n); s=(s[:i].rstrip('\n')+'\n\n'+s[j:]).rstrip('\n')+'\n'
    i,j=span(s,a); s=(s[:j].rstrip('\n')+'\n\n'+t+'\n'+s[j:]).rstrip('\n')+'\n'
open(F,'w').write(s); g('commit','-qa','--amend','--no-edit'); print(g('log','--oneline','-1').stdout, g('show','--stat','--format=').stdout)
