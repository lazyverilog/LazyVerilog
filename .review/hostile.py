"""hostile.py main=BIN pr=BIN [name] : small hostile projects.  <x> marks every use that has to change; every mark is asked from, with only its file open and with all open."""
import collections, json, os, pathlib, re, shutil, subprocess, sys, time
import srv
from lsp_client import Client
PY = os.environ.get("PYSLANG", "/tmp/v/bin/python"); HERE = os.path.dirname(os.path.abspath(__file__)); C = {}
def case(n, sym, **f): C[n] = (sym, {k.replace("__", "."): v.strip("\n") + "\n" for k, v in f.items()})
case("same_member_unrelated", "len", a__sv="package p; class a; int <len>; function void f(); <len> = 1; this.<len> = 2; endfunction endclass\nclass b; int len; a h; function void f(); len = 1; h.<len> = 3; endfunction endclass endpackage", b__sv="module m; import p::*; a x; b y; int len; initial begin x.<len> = 1; y.len = 2; y.h.<len> = 3; len = 4; end endmodule")
case("two_packages_same_class", "go", a__sv="package pa; class c; function void <go>(); endfunction endclass endpackage", b__sv="package pb; class c; function void go(); endfunction endclass endpackage", z__sv="package z; class u; pa::c x; pb::c y; function void f(); x.<go>(); y.go(); endfunction endclass endpackage", y__sv="package y; import pa::*; class u; c x; function void f(); x.<go>(); endfunction endclass endpackage", w__sv="package w; import pb::*; class u; c x; function void f(); x.go(); endfunction endclass endpackage")
case("param_class_chain", "m", a__sv="package p; class b #(type T=int, int N=1); static function int <m>(int a); return a; endfunction function int k(); return <m>(1); endfunction endclass\nclass d #(int N=3) extends b #(int, N); function int z(); return super.<m>(1) + <m>(2) + this.<m>(3); endfunction endclass\ntypedef d #(5) d5; typedef d5 dd; endpackage", b__sv="module t; import p::*; int m1; initial begin m1 = b#(int,2)::<m>(1); m1 = dd::<m>(2); m1 = p::d#(4)::<m>(3); m1 = p::dd::<m>(4); end endmodule")
case("typedef_chain_fields", "val", a__sv="package p; typedef struct packed { logic [3:0] <val>; logic en; } s_t; typedef s_t s2_t; typedef s2_t s3_t; typedef struct { s3_t in; int val; } o_t; endpackage", b__sv="module t; import p::*; s3_t a; o_t o; s2_t arr[4]; logic [3:0] val; initial begin a.<val> = 1; o.in.<val> = 2; o.val = 3; arr[2].<val> = 4; val = a.<val>; a = '{<val>: 1, en: 0}; end endmodule")
case("extern_bodies", "run", a__sv="package p; class a; extern virtual task <run>(int n); endclass\ntask a::<run>(int n); endtask\nclass b extends a; extern virtual task <run>(int n); endclass\ntask b::<run>(int n); super.<run>(n); endtask class z; extern task run(int n); endclass task z::run(int n); endtask endpackage", b__sv="module t; import p::*; a x; b y; z w; initial begin x.<run>(1); y.<run>(2); w.run(3); end endmodule")
case("override_levels", "build", a__sv="package p1; class l0; virtual function void <build>(); endfunction endclass class l1 extends l0; endclass endpackage", b__sv="package p2; import p1::*; class l2 extends l1; function void <build>(); super.<build>(); endfunction endclass class l3 extends l2; function void other(); <build>(); endfunction endclass endpackage", c__sv="package p3; class l3 extends p2::l3; virtual function void <build>(); super.<build>(); endfunction endclass class free; virtual function void build(); endfunction endclass endpackage", d__sv="module t; p3::l3 h; p3::free f; p1::l0 q; initial begin h.<build>(); f.build(); q = h; q.<build>(); end endmodule")
case("macro_calls_name", "ping", m__svh="`define CALL(H) H.ping();\n", a__sv="`include \"m.svh\"\npackage p; class a; function void <ping>(); endfunction endclass class b; a h; function void f(); `CALL(h) h.<ping>(); endfunction endclass endpackage")
case("macro_arg_name", "cnt", a__sv="`define INC(X) X = X + 1;\nmodule t; int <cnt>; int o; initial begin `INC(<cnt>) o = <cnt>; end endmodule")
case("macro_paste", "a_q", a__sv="`define REG(N) N``_q <= N``_d;\nmodule t(input logic clk, a_d, output logic <a_q>); always_ff @(posedge clk) `REG(a) endmodule")
case("macro_stringify", "sig", a__sv="`define SHOW(X) $display(`\"X=%0d`\", X);\nmodule t; int <sig>; initial begin `SHOW(<sig>) $display(\"sig\"); end /* sig */ // sig\nendmodule")
case("ifdef_off_use", "data", a__sv="module t; int <data>; initial begin\n`ifdef NOPE\n data = 3;\n`else\n <data> = 4;\n`endif\n end endmodule")
case("ifdef_off_decl", "w", a__sv="module t;\n`ifdef FOO\n logic [3:0] w;\n`else\n logic [7:0] <w>;\n`endif\n assign <w> = 1; endmodule")
case("named_ports", "din", a__sv="module leaf #(int W=1)(input logic [W-1:0] <din>, output logic dout); assign dout = ^<din>; endmodule", b__sv="module top; logic din, x, y; leaf #(.W(1)) u(.<din>(din), .dout(x)); leaf u2(.<din>(x), .dout(y)); other o(.din(din)); endmodule", c__sv="module other(input logic din); endmodule")
case("implicit_port_conn", "clk", a__sv="module leaf(input logic <clk>); wire q = <clk>; endmodule", b__sv="module top; logic clk; leaf u(.clk); endmodule")
case("wildcard_port_conn", "rst", a__sv="module leaf(input logic <rst>); wire q = <rst>; endmodule", b__sv="module top; logic rst; leaf u(.*); endmodule")
case("local_dotname", "clk", a__sv="module leaf(input logic clk); endmodule", b__sv="module top; logic <clk>; leaf u(.clk); leaf v(.clk(<clk>)); assign <clk> = 0; endmodule")
case("nonansi_ports", "q", a__sv="module leaf(d, <q>); input d; output <q>; reg <q>; always @(d) <q> = d; endmodule", b__sv="module top; wire q, d; leaf u(.d(d), .<q>(q)); endmodule")
case("param_named", "WIDTH", a__sv="module leaf #(parameter int <WIDTH> = 8, parameter int B = <WIDTH>*2)(input logic [<WIDTH>-1:0] a); endmodule", b__sv="module top #(parameter int WIDTH = 4); logic [WIDTH-1:0] a; leaf #(.<WIDTH>(WIDTH)) u(.a(a)); leaf #(.<WIDTH>(4)) v(.a(a)); endmodule")
case("defparam", "DEPTH", a__sv="module leaf #(parameter <DEPTH> = 8)(); endmodule module top; leaf u(); defparam u.<DEPTH> = 4; endmodule")
case("generate_blocks", "g_bit", a__sv="module t; logic [3:0] y; for (genvar i = 0; i < 4; i++) begin : <g_bit> logic a; assign a = 1; end for (genvar i = 1; i < 4; i++) begin : g_b assign y[i] = <g_bit>[i-1].a; end assign y[0] = <g_bit>[3].a; endmodule")
case("genvar_name", "i", a__sv="module t; logic [3:0] a, b; genvar i; for (genvar <i> = 0; <i> < 4; <i>++) begin : g assign a[<i>] = 1; end for (i = 0; i < 4; i++) begin : h assign b[i] = a[i]; end endmodule")
case("generate_shadow", "s", a__sv="module t; logic <s>; if (1) begin : g logic s; assign s = 1; end else begin : h assign <s> = 0; end assign <s> = 1; wire z = g.s; endmodule")
case("interface_signal", "req", a__sv="interface bus_if(input logic clk); logic <req>, gnt; modport m(output <req>, input gnt); modport s(input <req>, output gnt); clocking cb @(posedge clk); output <req>; input gnt; endclocking endinterface", b__sv="module drv(bus_if.m b); assign b.<req> = 1; endmodule module t; logic clk, req; bus_if u(clk); drv d(u); assign req = u.<req>; endmodule", c__sv="package p; class d; virtual bus_if vif; int req; task run(); vif.cb.<req> <= 1; vif.<req> = 0; req = 3; endtask endclass endpackage")
case("modport_name", "mst", a__sv="interface b_if; logic a; modport <mst>(output a); modport slv(input a); endinterface module d(b_if.<mst> p); endmodule module t; b_if u(); d x(u); d y(u.<mst>); endmodule", b__sv="package p; class c; virtual b_if.<mst> v; int mst; endclass endpackage")
case("clocking_name", "cb", a__sv="interface b_if(input logic clk); logic a; clocking <cb> @(posedge clk); output a; endclocking endinterface", b__sv="package p; class c; virtual b_if v; int cb; task t(); v.<cb>.a <= 1; @(v.<cb>); cb = 1; endtask endclass endpackage")
case("enum_value", "IDLE", a__sv="package p; typedef enum logic [1:0] {<IDLE>, BUSY} st_e; endpackage package q; typedef enum {IDLE, X} o_e; endpackage", b__sv="module t; import p::*; st_e s; always_comb case (s) <IDLE>: ; default: ; endcase initial begin s = <IDLE>; s = p::<IDLE>; end endmodule", c__sv="module u; import q::*; o_e s; initial s = IDLE; initial $display(p::<IDLE>); endmodule")
case("struct_field_same", "id", a__sv="package p; typedef struct { int <id>; } a_t; typedef struct { int id; a_t a; } b_t; endpackage", b__sv="module t; import p::*; b_t b; a_t q[$]; function automatic a_t mk(); a_t r; r.<id> = 1; return r; endfunction initial begin b.id = 1; b.a.<id> = 2; foreach (q[i]) q[i].<id> = 3; end endmodule")
case("escaped_name", "abc", a__sv="module t; logic <abc>; assign \\abc = 1; wire z = <abc>; endmodule")
case("escaped_special", "x", a__sv="module t; logic \\x+y ; logic <x>, y; assign \\x+y = <x>; assign <x> = 1; endmodule")
case("package_function", "calc", a__sv="package p; function automatic int <calc>(int a); return a; endfunction endpackage", b__sv="package q; function automatic int calc(int a); return a; endfunction class c; function int calc(int a); return p::<calc>(a); endfunction endclass endpackage", c__sv="module t; import p::*; q::c h; initial begin void'(<calc>(1)); void'(h.calc(2)); void'(q::calc(3)); end endmodule")
case("package_param", "AW", a__sv="package p; parameter int <AW> = 4; typedef logic [<AW>-1:0] a_t; endpackage", b__sv="module t import p::*; #(parameter int DW = <AW>)(input logic [<AW>-1:0] a); leaf #(.AW(<AW>)) l(); endmodule module leaf #(parameter int AW = 1)(); wire [AW-1:0] z; endmodule")
case("package_reexport", "X", a__sv="package p; parameter int <X> = 4; endpackage package q; import p::X; export p::X; endpackage", b__sv="module t; import q::*; wire [<X>:0] a; wire [q::<X>:0] b; endmodule")
case("class_named_import", "cfg", a__sv="package p; class <cfg>; int v; endclass endpackage package r; class cfg; endclass endpackage", b__sv="package q; import p::<cfg>; class u; <cfg> cfg; function new(); cfg = new; endfunction endclass endpackage", c__sv="module t; p::<cfg> c; r::cfg d; initial c = new; endmodule")
case("forward_typedef", "node", a__sv="package p; typedef class <node>; class lst; <node> h; endclass class <node>; <node> next; int v; endclass endpackage", b__sv="module t; p::<node> n; initial n = p::<node>::new; endmodule")
case("module_name", "leaf", a__sv="module <leaf>(input a); endmodule", b__sv="module top; wire a; <leaf> leaf(.a(a)); <leaf> u1(a); wire z = leaf.a; endmodule", c__sv="bind top <leaf> b_i(.a(a));")
case("module_endlabel", "blk", a__sv="module <blk>; endmodule : <blk>\nmodule t; <blk> u(); endmodule")
case("function_endlabel", "fn", a__sv="module t; function automatic int <fn>(int a); <fn> = a; endfunction : <fn>\n int x; initial x = <fn>(1); endmodule")
case("instance_name", "u_a", a__sv="module l; logic s; endmodule module t; l <u_a>(); l u_b(); wire x = <u_a>.s; endmodule", b__sv="module tb; t dut(); wire y = dut.<u_a>.s; endmodule")
case("block_label", "lp", a__sv="module t; initial begin : <lp> int k; k = 1; disable <lp>; end : <lp>\n wire lp2; endmodule")
case("local_nested", "tmp", a__sv="module t; int tmp; function automatic int f(int a); int <tmp>; <tmp> = a; begin int tmp; tmp = 2; end return <tmp>; endfunction initial tmp = f(1); endmodule")
case("formal_named_arg", "addr", a__sv="package p; class a; task wr(int <addr>, int data); int x; x = <addr>; endtask endclass class b; task wr(int addr); endtask endclass endpackage", b__sv="module t; p::a x; p::b y; int addr; initial begin x.wr(.<addr>(addr), .data(1)); y.wr(.addr(2)); end endmodule")
case("formal_override", "phase", a__sv="package p; class a; virtual task run(int <phase>); int z = <phase>; endtask endclass class b extends a; task run(int phase); super.run(phase); endtask endclass endpackage", b__sv="module t; p::a x; initial x.run(.<phase>(1)); endmodule")
case("new_arg", "nm", a__sv="package p; class a; string s; function new(string <nm> = \"\"); s = <nm>; endfunction endclass class b extends a; function new(string nm); super.new(.<nm>(nm)); endfunction endclass endpackage", b__sv="module t; p::a x; initial x = new(.<nm>(\"q\")); endmodule")
case("nonvirtual_same", "info", a__sv="package p; class a; function void <info>(); endfunction endclass class b extends a; function void other(); <info>(); endfunction endclass class c; function void info(); endfunction endclass endpackage", b__sv="module t; p::b x; p::c y; initial begin x.<info>(); y.info(); end endmodule")
case("static_prop", "count", a__sv="package p; class a; static int <count>; endclass class b extends a; static int n = <count>; endclass class c; static int count; endclass endpackage", b__sv="module t; initial begin p::a::<count> = 1; p::b::<count>++; p::c::count = 2; end endmodule")
case("class_param", "T", a__sv="package p; class fifo #(type <T> = int); <T> q[$]; function void put(<T> t); q.push_back(t); endfunction endclass class o #(type T = int); T x; endclass endpackage", b__sv="module t; p::fifo #(.<T>(byte)) f; p::o #(.T(byte)) g; endmodule")
case("rand_constraint", "len", a__sv="package p; class a; rand int <len>; constraint c { <len> > 0; } endclass class b; int len; a x; function void f(); void'(x.randomize() with { <len> == local::len; <len> < 5; }); endfunction endclass endpackage")
case("constraint_name", "c_len", a__sv="package p; class a; rand int l; constraint <c_len> { l > 0; } function void off(); <c_len>.constraint_mode(0); endfunction endclass endpackage", b__sv="module t; p::a x; initial x.<c_len>.constraint_mode(0); endmodule")
case("covergroup_name", "cg", a__sv="package p; class a; int v; covergroup <cg>; coverpoint v; endgroup function new(); <cg> = new; endfunction function void s(); <cg>.sample(); endfunction endclass endpackage")
case("method_chain", "get", a__sv="package p; class i; function int <get>(); return 1; endfunction endclass class h; i x; function i me(); return x; endfunction function int get(); return 0; endfunction endclass endpackage", b__sv="module t; p::h h; int z; initial begin z = h.me().<get>(); z = h.x.<get>(); z = h.get(); end endmodule")
case("array_elem_method", "tick", a__sv="package p; class i; int <tick>; endclass class h; i q[$]; i m[string]; int tick; function void f(); q[0].<tick> = 1; m[\"a\"].<tick> = 2; foreach (q[k]) q[k].<tick>++; tick = 0; endfunction endclass endpackage")
case("queue_with", "pri", a__sv="package p; class i; int <pri>; endclass class h; i q[$]; int pri; function void f(); i r[$]; r = q.find() with (item.<pri> == 1); r = q.find(x) with (x.<pri> == pri); q.sort with (item.<pri>); endfunction endclass endpackage")
case("type_param_member", "size", a__sv="package p; class i; int <size>; endclass class w #(type T = i); T x; function int f(); return x.<size>; endfunction endclass w #(i) k; endpackage")
case("nested_class", "in", a__sv="package p; class o; class <inn>; int v; endclass <inn> h; endclass class o2; class inn; endclass inn h; endclass endpackage")
C["nested_class"] = ("inn", C["nested_class"][1])
case("include_in_class", "beat", a__sv="package p;\nclass a;\n`include \"b.svh\"\nfunction void f(); <beat> = 1; endfunction\nendclass\nclass z; int beat; endclass\nendpackage", b__svh="int <beat>;\nfunction int g(); return <beat>; endfunction")
case("include_twice", "loc", a__sv="package pa;\n`include \"x.svh\"\nendpackage", b__sv="package pb;\n`include \"x.svh\"\nendpackage", x__svh="class xx; int <loc>; function int g(); return <loc>; endfunction endclass", c__sv="module t; pa::xx a; pb::xx b; initial begin a.<loc> = 1; b.<loc> = 2; end endmodule")
case("include_loop", "lp", a__svh="`ifndef A\n`define A\n`include \"b.svh\"\nclass ca; int <lp>; cb h; endclass\n`endif", b__svh="`ifndef B\n`define B\n`include \"a.svh\"\ntypedef class ca; class cb; ca o; function void f(); o.<lp> = 1; endfunction endclass\n`endif", p__sv="package p;\n`include \"a.svh\"\nendpackage")
case("unit_scope", "helper", a__sv="function automatic int <helper>(int a); return a; endfunction\nmodule t; int x; initial x = <helper>(1) + $unit::<helper>(2); endmodule", b__sv="module u; function automatic int helper(int a); return a; endfunction int x; initial x = helper(1); endmodule")
case("macro_name", "MAX", a__sv="`define <MAX> 5\n`define TWICE (`<MAX>*2)\nmodule t; int MAX; initial MAX = `<MAX> + `TWICE; endmodule\n`ifdef <MAX>\n`undef <MAX>\n`endif")
case("macro_header", "LIM", d__svh="`ifndef D\n`define D\n`define <LIM> 5\n`endif", a__sv="`include \"d.svh\"\nmodule t; int a = `<LIM>; endmodule", b__sv="`include \"d.svh\"\nmodule u; int LIM = `<LIM>; endmodule")
case("uvm_like_field", "mode", u__svh="`define fld(X) function void do_``X(); $display(`\"X`\", X); endfunction\n`define info(ID, MSG) $display(ID, MSG);", a__sv="`include \"u.svh\"\npackage p; class a; int <mode>; `fld(<mode>) function void f(); `info(\"mode\", $sformatf(\"mode=%0d\", <mode>)) endfunction endclass class b extends a; function void g(); `info(\"x\", $sformatf(\"%0d\", <mode>)) endfunction endclass endpackage")
case("sva_names", "a_req", a__sv="module t(input clk, input <a_req>, b); property p; @(posedge clk) <a_req> |-> b; endproperty assert property (p); sequence s; <a_req> ##1 b; endsequence cover property (@(posedge clk) s); endmodule")
case("property_name", "p_ok", a__sv="module t(input clk, a); property <p_ok>; @(posedge clk) a; endproperty x1: assert property (<p_ok>); endmodule module u(input clk, a); property p_ok; @(posedge clk) a; endproperty x1: assert property (p_ok); endmodule")
case("bind_hier", "st", a__sv="module core; logic [1:0] <st>; endmodule", b__sv="module mon(input logic [1:0] st); endmodule bind core mon m(.st(<st>)); module tb; core c(); initial $display(c.<st>); endmodule")
case("interface_class", "doit", a__sv="package p; interface class ic; pure virtual function void <doit>(); endclass class a implements ic; virtual function void <doit>(); endfunction endclass class b; virtual function void doit(); endfunction endclass endpackage", b__sv="module t; p::ic x; p::a y; initial begin x.<doit>(); y.<doit>(); end endmodule")
case("virtual_if_same_sig", "vld", a__sv="interface i1; logic <vld>; endinterface interface i2; logic vld; endinterface", b__sv="package p; class a; virtual i1 x; virtual i2 y; function void f(); x.<vld> = 1; y.vld = 0; endfunction endclass class b extends a; function void g(); x.<vld> = 1; y.vld = 1; endfunction endclass endpackage", c__sv="module m1(i1 b); assign b.<vld> = 0; endmodule module m2(i2 b); assign b.vld = 0; endmodule module t; i1 a(); i2 c(); m1 x(a); m2 y(c); endmodule")
case("generic_if_port", "dat", a__sv="interface i1; logic <dat>; endinterface", b__sv="module m1(interface b); wire q = b.<dat>; endmodule module t; i1 a(); m1 x(a); endmodule")
case("if_port_param_array", "sig", a__sv="interface i1; logic <sig>; endinterface module m(i1 b[2]); wire q = b[0].<sig>; wire r = b[1].<sig>; endmodule module t; i1 a[2](); m x(a); wire s = a[1].<sig>; endmodule")
case("func_local_vs_field", "v", a__sv="package p; class a; int <v>; function void s(int v); this.<v> = v; endfunction function void r(); int v; v = this.<v>; endfunction function int g(); return <v>; endfunction endclass endpackage")
case("super_field", "x", a__sv="package p; class a; int <x>; endclass class b extends a; int x; function void f(); super.<x> = x; this.x = 1; endfunction endclass class c extends a; function void f(); <x> = 1; endfunction endclass endpackage", b__sv="module t; p::a a; p::b b; p::c c; initial begin a.<x> = 1; b.x = 1; c.<x> = 2; end endmodule")
case("foreach_var", "k", a__sv="module t; int a[4]; int k; initial begin foreach (a[<k>]) a[<k>] = <k>; k = 1; for (int k = 0; k < 4; k++) a[k] = 0; end endmodule")
case("streaming_cast", "w_t", a__sv="package p; typedef logic [7:0] <w_t>; endpackage", b__sv="module t; import p::*; <w_t> a; int b; initial begin a = <w_t>'(b); b = $bits(<w_t>); b = $bits(p::<w_t>); a = {<<8{b}}; end endmodule")
case("dpi_import", "c_add", a__sv="package p; import \"DPI-C\" function int <c_add>(int a); endpackage", b__sv="module t; import p::*; int z; initial z = <c_add>(1); endmodule")
case("checker_udp", "f_in", a__sv="module t(input logic <f_in>, output logic o); always_comb begin o = 0; if (<f_in>) o = 1; end wire [1:0] c = {<f_in>, ~<f_in>}; endmodule")
case("array_param_type", "cfg_t", a__sv="package p; typedef struct packed { logic a; } <cfg_t>; endpackage", b__sv="module l #(parameter type T = logic, parameter p::<cfg_t> C = '0)(); endmodule module t; l #(.T(p::<cfg_t>), .C(p::<cfg_t>'(1))) u(); endmodule")
# broken and half typed
case("broken_half_typed", "sum", a__sv="module t; int <sum>; initial begin <sum> = 1; x. ; end\nfunction int f(\nendmodule", b__sv="module q; int sum; initial sum = 1; endmodule")
case("broken_other_file", "tot", a__sv="package p; class a; int <tot>; endclass endpackage", b__sv="package q; class b; p::a h; function void f(); h.<tot> = 1; h.\nendfunction endclass endpackage", c__sv="package r; class c; p::a h; function void f( ; h.<tot> = 1; endfunction endclass endpackage")
case("comment_string", "nam", a__sv="module t; // nam is here\n string s = \"nam\"; int <nam>; /* nam */ initial <nam> = 1; // nam.\nassign z = <nam>; wire z; endmodule")
case("missing_include", "bb", a__sv="`include \"nowhere.svh\"\npackage p; class a extends lib_base; int <bb>; function void f(); <bb> = 1; endfunction endclass endpackage", b__sv="module t; p::a x; initial x.<bb> = 1; endmodule")
case("crlf_utf8", "dd", a__sv="module t; int <dd>; string s = \"\u00e9\u00e9\U0001F600\"; initial begin s = \"\U0001F600\"; <dd> = 1; end /* \U0001F600 */ wire q = <dd>; endmodule".replace(" initial", "\r\n initial"))
case("factory_strings", "drv", a__sv="package p; class reg_c #(type T=int, string N=\"\"); static function T create(string n); T t; return t; endfunction endclass\nclass <drv>; typedef reg_c #(<drv>, \"drv\") type_id; endclass class env; <drv> drv; function void b(); drv = <drv>::type_id::create(\"drv\"); endfunction endclass endpackage")
case("same_field_in_child_of_other", "st", a__sv="package p; class a; int <st>; endclass class b; a st; function void f(); st.<st> = 1; endfunction endclass endpackage")
case("func_in_iface", "wait_n", a__sv="interface i1(input clk); task <wait_n>(int n); repeat (n) @(posedge clk); endtask endinterface interface i2(input clk); task wait_n(int n); endtask endinterface", b__sv="package p; class a; virtual i1 v; virtual i2 w; task r(); v.<wait_n>(1); w.wait_n(2); endtask endclass endpackage", c__sv="module t; logic clk; i1 a(clk); initial a.<wait_n>(3); endmodule")
case("cover_bins", "op", a__sv="package p; class a; int <op>; covergroup cg; op: coverpoint <op> { bins op1 = {1}; } x: cross op, op; endgroup function new(); cg = new; endfunction endclass endpackage")
def parse(sym, files):
    out = {}
    for n, t in files.items():
        pos = []; s = ""; m = "<%s>" % sym; i = 0
        while i < len(t):
            if t.startswith(m, i): pos.append(len(s)); s += sym; i += len(m)
            else: s += t[i]; i += 1
        out[n] = (s, pos)
    return out
def lc(s, o): a = s.rfind("\n", 0, o) + 1; return s.count("\n", 0, o), len(s[a:o].encode("utf-16-le"))//2
def off(s, l, c):
    a = 0
    for _ in range(l): a = s.index("\n", a) + 1
    e = s[a:].encode("utf-16-le")[:2*c].decode("utf-16-le"); return a + len(e)
def slang(files):
    d = pathlib.Path("/tmp/h/slang"); shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    for n, t in files.items(): (d/n).write_text(t, newline="")
    (d/"f").write_text("+incdir+%s\n" % d + "\n".join(str(d/n) for n in files if n.endswith(".sv")) + "\n")
    p = subprocess.run([PY, HERE+"/truth.py", "-", str(d/"e"), str(d/"f")], capture_output=True, text=True); return json.load(open(d/"e")) if p.returncode == 0 else ["CRASH " + p.stderr[-300:]]
def run(b, sym, P, all_open):
    d = pathlib.Path("/tmp/h/run"); shutil.rmtree(d, ignore_errors=True); d.mkdir(parents=True)
    for n, (t, _) in P.items(): (d/n).write_text(t, newline="")
    (d/"lazyverilog.toml").write_text('[design]\nvcode = "p.f"\n'); (d/"p.f").write_text("+incdir+%s\n" % d + "\n".join(str(d/n) for n in P if n.endswith(".sv")) + "\n")
    c = Client(["/bin/sh", "-c", "XDG_CACHE_HOME=/tmp/h/x HOME=/tmp/h/x exec %s 2>/tmp/h/log" % os.path.abspath(b)], str(d), keep_notifications=False); s = srv.S.__new__(srv.S); s.c = c; s.open = set(); s.ver = 1; srv._T.clear()
    c.request("initialize", {"processId": None, "rootUri": d.as_uri(), "capabilities": {}}); c.notify("initialized", {}); s.idle(.4); R = []
    for n, (t, pos) in P.items():
        for o in pos:
            for m in ([n] + [x for x in P if x != n]) if all_open else [n]: s.do_open(d/m)
            s.idle(.25); l, k = lc(t, o)
            try:
                for _ in range(4):
                    _, e, err = s.rename(d/n, l, k, timeout=30)
                    if "still being read" not in err: break
                    time.sleep(.5)
            except Exception as x: R.append((n, l, k, None, repr(x))); return R
            R.append((n, l, k, {(os.path.basename(f), off(P[os.path.basename(f)][0], a, b1)) for f, a, b1, _ in e}, err)); s.close_all()
    s.kill(); return R
if __name__ == "__main__":
    B = [a.split("=") for a in sys.argv[1:] if "=" in a]; only = [a for a in sys.argv[1:] if "=" not in a]; tot = collections.defaultdict(collections.Counter)
    for name, (sym, files) in C.items():
        if only and name not in only: continue
        P = parse(sym, files); want = {(n, o) for n, (_, pos) in P.items() for o in pos}
        def app(ed):
            r = {}
            for n, (t, _) in P.items():
                for o in sorted((o for f, o in ed if f == n), reverse=True): t = t[:o] + "zz_new" + t[o+len(sym):]
                r[n] = t
            return r
        b0 = slang(app(())); b1 = slang(app(want)); key = lambda e: {tuple(x) if isinstance(x, list) else x for x in e}
        chk = "" if key(b1) <= key(b0) else " !!MARKS " + str(b1[:3]); chk += " (base errors %d)" % len(b0) if b0 else ""; line = []; det = []
        for lab, b in B:
            c = collections.Counter()
            for ao in (False, True):
                for n, l, k, got, err in run(b, sym, P, ao):
                    if got is None: r = "DEAD"
                    elif not got: r = "refused" if err else "nothing"
                    else: r = "complete" if got == want else "+".join(x for x, y in (("WRONG", got - want), ("PARTIAL", want - got)) if y)
                    c[r] += 1; d = "%s %s %s:%d:%d %s %s" % (lab, r, n, l+1, k+1, "all" if ao else "alone", err if not got else "extra %s missed %s" % ([(f, *[x+1 for x in lc(P[f][0], o)]) for f, o in sorted(got-want)][:4], [(f, *[x+1 for x in lc(P[f][0], o)]) for f, o in sorted(want-got)][:4]) if got != want else "")
                    if r != "complete": det.append(d)
            line.append("%s %s" % (lab, dict(c))); tot[lab].update(c)
        print("CASE", name, "|", " | ".join(line) + chk, flush=True)
        seen = set()
        for d in det:
            k = re.sub(r"\S+:\d+:\d+ (all|alone)", "", d)
            if k not in seen and not d.startswith("main"): seen.add(k); print("     ", d[:330])
    print("TOTAL", {k: dict(v) for k, v in tot.items()})
