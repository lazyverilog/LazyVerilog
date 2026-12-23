# gate-level netlist shapes: many cells, a few nets that go everywhere
import sys; sys.argv = [sys.argv[0], sys.argv[1]]
src = open('lat.py').read().split("print(f\"{'shape'")[0]; exec(src)
import random
def netlist(n, cells=True):
    r = random.Random(1); out = ["module t (input clk, input scan_en, input [31:0] di, output [31:0] do);"]
    if cells: out.insert(0, "module DFF (input CK, D, SE, RN, output Q); reg q; always @(posedge CK) q <= D; assign Q = q; endmodule\nmodule NAND2 (input A, B, output Y); assign Y = ~(A & B); endmodule")
    out.append(f" wire [{n-1}:0] w; wire rn;")
    for i in range(n):
        a, b = (r.randrange(max(1, i-200), i+1) if i else 0), r.randrange(i+1)
        out.append(f" DFF r{i} (.CK(clk), .D(w[{a}]), .SE(scan_en), .RN(rn), .Q(w[{i}]));" if i % 4 == 0 else f" wire n{i}; NAND2 g{i} (.A(n{i-1 if i%4>1 else i}), .B(w[{b}]), .Y(w[{i}]));")
    out.append(" NAND2 grn (.A(di[0]), .B(di[1]), .Y(rn));\nendmodule"); return '\n'.join(out)+'\n'
def scalar(n):
    r = random.Random(1); out = ["module DFF (input CK, D, RN, output Q); reg q; always @(posedge CK) q <= D; assign Q = q; endmodule", "module t (input clk, input d0, d1);", " wire rn, en; DFF a (.CK(clk), .D(d0), .RN(d1), .Q(rn)); DFF b (.CK(clk), .D(d0), .RN(d1), .Q(en)); wire n0; DFF c (.CK(clk), .D(en), .RN(rn), .Q(n0));"]
    for i in range(1, n): out.append(f" wire n{i}; DFF r{i} (.CK(clk), .D(n{r.randrange(max(0,i-50), i)}), .RN(rn), .Q(n{i}));")
    return '\n'.join(out)+"\nendmodule\n"
for name, fn, sizes in (('bitnet', netlist, (5000, 10000, 20000)), ('scalar', scalar, (3000, 5000, 10000, 20000, 40000))):
    for n in sizes:
        d = Path(tempfile.mkdtemp()); (d/'lazyverilog.toml').write_text('[design]\nvcode="f.f"\n'); (d/'f.f').write_text('t.sv\n'); s = fn(n); (d/'t.sv').write_text(s); u = (d/'t.sv').as_uri()
        c = Client([lsp], str(d), capture_stderr=True); c.request('initialize', {'processId': os.getpid(),'rootUri': d.as_uri(),'capabilities':{}}, timeout=60); c.notify('initialized', {})
        c.notify('textDocument/didOpen', {'textDocument':{'uri':u,'languageId':'systemverilog','version':1,'text':s}})
        def ask(full):
            while True:
                t = time.time(); r = c.request('workspace/executeCommand', {'command':'lazyverilog.diagram','arguments':[u,120,full]}, timeout=280)[1].get('result') or {}
                if not r.get('pending'): return time.time()-t
        try: ask(0); time.sleep(1); print(f"{name:8}{n:7} overview {ask(0):.2f} s", end='', flush=True); print(f", full {ask(1):.2f} s, peak {rss(c.proc.pid)} MB", flush=True)
        except Exception as e: print(name, n, 'FAILED', repr(e)[:150], 'exit', c.proc.poll(), flush=True)
        c.proc.kill()
