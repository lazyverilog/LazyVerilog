import subprocess,os,sys,re,collections
from concurrent.futures import ThreadPoolExecutor as P
S='/tmp/claude-0/s/766661785213/scratchpad/partA'; A,B=(S+'/fmt-'+x for x in sys.argv[1:3]); c=sys.argv[3]
d=f'{S}/t/cmpc/{c}'; g=lambda x,f: subprocess.run([x,f],capture_output=True).stdout.decode(errors='replace').split('\n')
fs=[f for f in os.listdir(d) if f.endswith('.sv')]
R=P(2).map(lambda f:(f,g(A,d+'/'+f),g(B,d+'/'+f)),fs)
pad=lambda l:'  ' in l.strip()
def kind(y,sec):
    s=y.strip()
    if re.match(r'\.\w',s): return 'connection'
    if re.match(r'(input|output|inout|ref)\b',s): return 'port'
    if re.match(r'(parameter|localparam)\b',s): return 'param'
    if re.search(r'(?<![=<>!])(<?=)(?!=)',s) and s.rstrip().split('//')[0].rstrip().endswith(('[',';','(','{','?')) and not re.match(r'(logic|int|bit|wire|reg|automatic|static|rand|string|byte|const|integer|genvar|real|virtual|\w+_t\b|\w+::\w+\s+\w)',s): return 'statement'
    if s.split('//')[0].rstrip().endswith(','): return 'enum/list'
    return 'decl/other'
K=collections.Counter();L=[];n=0;st=set();other=set()
for f,a,b in R:
    if a==b: continue
    if len(a)!=len(b): n+=1; continue
    for x,y in zip(a,b):
        if x==y: continue
        k=kind(y,0); K[k]+=1; (st if k=='statement' else other).add(f)
        if pad(x) and not pad(y): L.append((k,f,x,y))
print(c,dict(K),'line count differs',n,'files only statements',len(st-other))
print(collections.Counter(k for k,*_ in L))
seen=collections.Counter()
for k,f,x,y in L:
    seen[k]+=1
    if seen[k]<=int(sys.argv[4]): print(k,f);print('  -',x[:110]);print('  +',y[:110])
