import sys
exec(open('run.py').read().split("go('1label'")[0])
src="""module m(
input logic clk,
input logic [7:0] data,
output logic valid
);
logic [3:0] cnt;
my_type_t st = 1;

int x = 1;
function void f();
x = 1;
endfunction
sub u(.clk(clk), .data(data), .e());
endmodule
interface i;
modport p(input a, output bb);
endinterface
typedef enum { A=1, LONG=22, CC } t;
"""
import difflib
for ad in (False,True):
    o=[]
    for n in ('/tmp/claude-0/s/766661785213/scratchpad/tools/fmt-lead1',sys.argv[1]):
        d='z'; os.makedirs(d,exist_ok=True); open(d+'/lazyverilog.toml','w').write(cfg(ad,0,"[format]\ntab_align=true\nindent_size=4\n")); open(d+'/a.sv','w').write(src)
        o.append(subprocess.run([n,d+'/a.sv'],capture_output=True,text=True).stdout.split('\n'))
    print('### adaptive',ad)
    for a,b in zip(*o): print(('  ' if a==b else '* ')+a.ljust(42)+'|'+b)
