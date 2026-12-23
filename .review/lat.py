# time and memory of one picture; how long another request waits behind it
import sys, os, time, tempfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent/'tools'))
from lsp_client import Client
lsp = str(Path(sys.argv[1]).resolve())
SUB = "module sub (input ck, input [7:0] d, output [7:0] q); reg [7:0] r; always @(posedge ck) r <= d; assign q = r; endmodule\n"
def chain(n): return SUB+"module t (input clk, input [7:0] a, output [7:0] y);\n wire [7:0] n [0:%d];\n"%n + "".join(f" wire [7:0] w{i}; sub u{i} (.ck(clk), .d({'a' if i==0 else f'w{i-1}'}), .q(w{i}));\n" for i in range(n)) + "endmodule\n"
def ckbits(n): return SUB+"module t (input [%d:0] ck, input [7:0] a);\n"%n + "".join(f" sub u{i} (.ck(ck[{i}]), .d(a), .q());\n" for i in range(n)) + "endmodule\n"
def alias(n): return "module t (input a, output y);\n wire w0; assign w0 = a;\n" + "".join(f" wire w{i}; assign w{i} = w{i-1};\n" for i in range(1,n)) + f" assign y = w{n-1};\nendmodule\n"
def clocks(n): return "module t (input d);\n" + "".join(f" wire c{i}; reg q{i}; always @(posedge c{i}) q{i} <= d;\n" for i in range(n)) + "endmodule\n"
def onenet(n): return SUB+"module t (input clk);\n wire [7:0] all;\n" + "".join(f" sub u{i} (.ck(clk), .d(all), .q(all));\n" for i in range(n)) + "endmodule\n"
def flops(n): return "module t (input clk, input d, output q);\n reg r0; always @(posedge clk) r0 <= d;\n" + "".join(f" reg r{i}; always @(posedge clk) r{i} <= r{i-1};\n" for i in range(1,n)) + f" assign q = r{n-1};\nendmodule\n"
def gens(n): return SUB+"module t (input clk, input [7:0] a);\n" + "".join(f" if (P{i}) begin : g{i} wire [7:0] x; sub u (.ck(clk), .d(a), .q(x)); end\n" for i in range(n)) + "endmodule\n"
def funcs(n): return "module t (input a, output reg y);\n function f0(input x); f0 = x & a; endfunction\n" + "".join(f" function f{i}(input x); f{i} = f{i-1}(x) ^ a; endfunction\n" for i in range(1,n)) + "".join(f" wire z{i} = f{i}(a);\n" for i in range(n)) + "endmodule\n"
def rss(pid): return max(int(l.split()[1])//1024 for l in open(f'/proc/{pid}/status') if l.startswith('VmHWM'))
print(f"{'shape':9}{'n':>7}{'overview s':>12}{'full s':>9}{'hover behind s':>16}{'peak MB':>9}{'full lines':>11}")
for name, fn, sizes in (('chain',chain,(1000,10000,50000)),('ckbits',ckbits,(4000,8000,16000)),('alias',alias,(5000,10000,20000)),('clocks',clocks,(2000,4000,8000)),('onenet',onenet,(2000,4000,8000)),('flops',flops,(4000,8000,16000)),('gens',gens,(1000,4000)),('funcs',funcs,(300,600,1200))):
    for n in sizes:
        d = Path(tempfile.mkdtemp()); (d/'lazyverilog.toml').write_text('[design]\nvcode="f.f"\n'); (d/'f.f').write_text('t.sv\n'); s = fn(n); (d/'t.sv').write_text(s); u = (d/'t.sv').as_uri()
        c = Client([lsp], str(d), capture_stderr=True); c.request('initialize', {'processId': os.getpid(),'rootUri': d.as_uri(),'capabilities':{}}, timeout=60); c.notify('initialized', {})
        c.notify('textDocument/didOpen', {'textDocument':{'uri':u,'languageId':'systemverilog','version':1,'text':s}})
        def ask(full):
            while True:
                t = time.time(); r = c.request('workspace/executeCommand', {'command':'lazyverilog.diagram','arguments':[u,120,full]}, timeout=120)[1].get('result') or {}
                if not r.get('pending'): return time.time()-t, len(r.get('lines',[]))
        try:
            ask(0); time.sleep(1); o = min(ask(0)[0] for _ in range(2)); f, ln = ask(1)
            import threading; th = threading.Thread(target=ask, args=(1,)); th.start(); time.sleep(.02)
            t = time.time(); c.request('textDocument/hover', {'textDocument':{'uri':u},'position':{'line':1,'character':8}}, timeout=120); h = time.time()-t; th.join()
            print(f"{name:9}{n:7}{o:12.2f}{f:9.2f}{h:16.2f}{rss(c.proc.pid):9}{ln:11}", flush=True)
        except Exception as e: print(name, n, 'FAILED', repr(e)[:150], 'exit', c.proc.poll(), c.stderr_tail[-300:], flush=True)
        c.proc.kill()
