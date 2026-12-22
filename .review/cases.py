"""Hand-made cases.  Markers (removed before use):
 /*s:LABELPART|n*/ signature at this point: label contains LABELPART, active n;  /*s:none*/ nothing
 /*dN*/ident  go-to-definition from here      /*DN*/ident  must land here (N letter/digit); /*D-N*/ none
 /*rN*/ident  rename asked here               /*=N*/ident  every other place it must edit
 files opened: those named in 'open' (default all but closed)."""
CASES = {}
def case(name, open=None, edit=None, **files):
    CASES[name] = dict(open=open, edit=edit, files={k.replace("_DOT_", "."): v for k, v in files.items()})

# --- same-named classes -------------------------------------------------
case("two packages in one file, same class name", tb_DOT_sv="""
package pa; class base_a; function new(string a_name); endfunction function void go(int a_go); endfunction endclass
class agent extends base_a; function new(); super.new(/*s:a_name|0*/"x"); endfunction endclass
endpackage
package pb;
class base_b; function new(int b_id); endfunction
 function void go(int b_go); endfunction endclass
class agent extends base_b; function new();
 super.new(/*s:b_id|0*/3); super.go(/*s:b_go|0*/1); this.go(/*s:b_go|0*/2); endfunction endclass
endpackage
""")
case("two packages in one file, same class: fields", tb_DOT_sv="""
class xa; function void go(int a_go); endfunction endclass
class xb;
 function void /*D1*//*=1*/go(int b_go); endfunction endclass
package pa;
class cfg;
 xa h;
endclass
endpackage
package pb;
class cfg;
 xb h;
 function void f(); h./*r1*/go(/*s:b_go|0*/1); this.h.go(/*s:b_go|0*/1); endfunction
endclass
class user;
 cfg c;
 function void f();
  c.h.
/*d1*/go(/*s:b_go|0*/1);
 endfunction
endclass
endpackage
""".replace("""/*D1*//*=1*/go(int b_go)""", "/*D1*/go(int b_go)").replace("/*r1*/", ""))
case("same class name in two closed packages, field via import", open=["tb.sv"],
 pa_pkg_DOT_sv="""package pa_pkg;
class drv; function void go(int a_go); endfunction endclass
class cfg; drv h; function new(string a_new); endfunction endclass
endpackage
""", pb_pkg_DOT_sv="""package pb_pkg;
class drv; function void go(int b_go); endfunction endclass
class cfg; drv h; function new(int b_new); endfunction endclass
endpackage
""", tb_DOT_sv="""module tb; import pb_pkg::*;
 cfg c;
 initial begin
  c = new(/*s:b_new|0*/1);
  c.h.go(/*s:b_go|0*/1);
 end
endmodule
""")
case("derived class with its base's name in another package", tb_DOT_sv="""
class seqr; function void start(int seqr_arg); endfunction endclass
package base_pkg;
class agent;
 seqr sqr;
 function new(string base_name); endfunction
 function void build(int base_build); endfunction
endclass
endpackage
package my_pkg;
class agent extends base_pkg::agent;
 function new();
  super.new(/*s:base_name|0*/"x");
  super.build(/*s:base_build|0*/1);
  sqr.start(/*s:seqr_arg|0*/1);
 endfunction
endclass
endpackage
""")
case("derived class with its base's name, closed base", open=["my_pkg.sv"],
 base_pkg_DOT_sv="""package base_pkg;
class seqr; function void start(int seqr_arg); endfunction endclass
class agent;
 seqr sqr;
 function new(string base_name); endfunction
 function void build(int base_build); endfunction
endclass
endpackage
""", my_pkg_DOT_sv="""package my_pkg;
class agent extends base_pkg::agent;
 function new();
  super.new(/*s:base_name|0*/"x");
  super.build(/*s:base_build|0*/1);
  sqr.start(/*s:seqr_arg|0*/1);
 endfunction
endclass
endpackage
""")
# --- declarations -------------------------------------------------------
case("formal inherits the previous type", tb_DOT_sv="""
class A; function bit cmp(int a_arg); endfunction endclass
class B; function bit cmp(int b_arg); endfunction endclass
class C;
 A rhs;
 function void f(B lhs, rhs);
  rhs.cmp(/*s:b_arg|0*/1);
 endfunction
endclass
""")
case("old-style task ports", tb_DOT_sv="""
class A; function void go(int a_arg); endfunction endclass
class B; function void go(int b_arg); endfunction endclass
module t; A h;
 task run;
  input B h;
  begin h.go(/*s:b_arg|0*/1); end
 endtask
endmodule
""")
case("builtin-typed local hides a field", tb_DOT_sv="""
class A; function int size(int a_arg); endfunction function void put(int a_put); endfunction endclass
class C;
 A q; A mb; A s;
 function void f();
  int q[$]; mailbox mb; string s;
  q.size(/*s:none*/);
  mb.put(/*s:none*/1);
  s.put(/*s:none*/1);
 endfunction
endclass
""")
case("nested block shadows, sibling blocks", tb_DOT_sv="""
class A; function void go(int a_arg); endfunction endclass
class B; function void go(int b_arg); endfunction endclass
class C;
 A h;
 task t();
  begin
   B h;
   h.go(/*s:b_arg|0*/1);
  end
  h.go(/*s:a_arg|0*/1);
  if (1) begin : x B h; h = new; h.go(/*s:b_arg|0*/1); end
  fork begin B h; h.go(/*s:b_arg|0*/1); end join_none
  foreach (h[i]) h.go(/*s:a_arg|0*/1);
 endtask
endclass
""")
case("one-line functions side by side", tb_DOT_sv="""
class A; function void go(int a_arg); endfunction endclass
class B; function void go(int b_arg); endfunction endclass
class C;
 function void f(A h); h.go(/*s:a_arg|0*/1); endfunction function void g(B h); h.go(/*s:b_arg|0*/1); endfunction
endclass
""")
case("generate blocks", tb_DOT_sv="""
class A; function void go(int a_arg); endfunction endclass
class B; function void go(int b_arg); endfunction endclass
module t;
 if (1) begin : g0
  A h = new;
  initial h.go(/*s:a_arg|0*/1);
 end
 if (1) begin : g1
  B h = new;
  initial h.go(/*s:b_arg|0*/1);
 end
endmodule
""")
case("out-of-block methods, two classes", tb_DOT_sv="""
class A; function void go(int a_arg); endfunction endclass
class B; function void go(int b_arg); endfunction endclass
class P; A h; extern task run(); extern function new(string p); endclass
class Q; B h; extern task run(); extern function new(int q); endclass
task P::run(); h.go(/*s:a_arg|0*/1); endtask
task Q::run(); h.go(/*s:b_arg|0*/1); endtask
function P::new(string p); endfunction
function Q::new(int q); endfunction
module t; P p; Q q; initial begin p = new(/*s:string p|0*/""); q = new(/*s:int q|0*/1); end endmodule
""")
# --- interfaces / param types (navigation used to resolve these) --------
case("interface parameter type in a closed file: definition", open=["tb.sv"],
 p_DOT_sv="""package p;
typedef struct { logic [7:0]
/*D1*/addr; } pkt_t;
endpackage
""", bif_DOT_sv="""interface bus_if #(parameter type T = p::pkt_t) (input clk);
 T payload;
endinterface
""", tb_DOT_sv="""module tb; logic clk; bus_if u_if(clk);
 assign x = u_if.payload.
/*d1*/addr;
endmodule
""")
case("class parameter type in a module port", open=["tb.sv"],
 p_DOT_sv="""package p;
typedef struct { logic [7:0]
/*D1*/addr; } pkt_t;
endpackage
""", tb_DOT_sv="""module tb import p::*; #(parameter type T = pkt_t) (input T i);
 T x;
 assign x.
/*d1*/addr = 0;
endmodule
""")
case("typedef in class used outside unqualified type", tb_DOT_sv="""
class A; function void go(int a_arg); endfunction endclass
class B; function void go(int b_arg); endfunction endclass
class P; typedef A item_t; item_t x; endclass
class Q; typedef B item_t; item_t x; endclass
module t; P p; Q q; P::item_t i; Q::item_t j;
 initial begin p.x.go(/*s:a_arg|0*/1); q.x.go(/*s:b_arg|0*/1); i.go(/*s:a_arg|0*/1); j.go(/*s:b_arg|0*/1); end
endmodule
""")
# --- text ---------------------------------------------------------------
case("ifdef branches, both constructors", tb_DOT_sv="""
class A;
`ifdef USE_X
 function new(int x_arg);
`else
 function new(string y_arg);
`endif
 endfunction
endclass
module t; A a; initial begin
`ifdef USE_X
 a = new(3);
`else
 a = new(/*s:y_arg|0*/"s");
`endif
end endmodule
""")
case("string continued over lines", tb_DOT_sv="""
class A; function void go(string s, int b_arg); endfunction endclass
module t; A a; initial begin a.go("one, (two, \\
 three, (four", /*s:b_arg|1*/1); end endmodule
""")
case("macros in the arguments", tb_DOT_sv="""
`define STR(x) `"x, y`"
`define NEW(h, n) h = new(n);
class A; function void go(string s, int b_arg); endfunction function new(int n_arg); endfunction endclass
module t; A a; initial begin a.go(`STR(q), /*s:b_arg|1*/1); a.go({"a,", "b"}, /*s:b_arg|1*/1);
 a.go($sformatf("%0d,%s", 1, "z"), /*s:b_arg|1*/2);
 a = new(/*s:n_arg|0*/1); end endmodule
""")
case("typing with nothing after", tb_DOT_sv="""
class A; function new(int n_arg, int m_arg); endfunction function void go(int g_arg); endfunction endclass
class B extends A;
 A kid;
 function new();
  super.new(1, /*s:m_arg|1*/
 endfunction
 function void f();
  kid = new(/*s:n_arg|0*/
  if (kid == null) return;
 endfunction
 function void g();
  if (kid != null) kid.go(/*s:g_arg|0*/
 endfunction
endclass
""")
# --- others -------------------------------------------------------------
case("a covergroup and a class of one name; new of a covergroup", tb_DOT_sv="""
class base; base cg; function new(string base_arg); endfunction endclass
class C extends base;
 covergroup cg (int w); endgroup
 function new(); super.new(/*s:base_arg|0*/""); cg = new(/*s:none*/3); endfunction
endclass
""")
case("interface class and virtual interface method", tb_DOT_sv="""
interface bus_if; task drive(int if_arg); endtask endinterface
interface class ic; pure virtual function void put(int ic_arg); endclass
class C implements ic; virtual bus_if vif; ic i;
 virtual function void put(int c_arg); endfunction
 task t(); vif.drive(/*s:if_arg|0*/1); i.put(/*s:ic_arg|0*/1); endtask endclass
""")
case("chained parameters REQ/RSP like uvm_driver", open=["tb.sv"],
 lib_DOT_sv="""package lib;
class port #(type REQ = int, type RSP = REQ); task get_next(output REQ req_arg); endtask endclass
class driver #(type REQ = int, type RSP = REQ); port #(REQ, RSP) sip; REQ req; RSP rsp; endclass
endpackage
""", tb_DOT_sv="""package tbp; import lib::*;
class item; function void show(int item_arg); endfunction endclass
class wrong; function void show(int wrong_arg); endfunction endclass
class d extends driver #(item);
 task run(); sip.get_next(/*s:req_arg|0*/req); req.show(/*s:item_arg|0*/1); rsp.show(/*s:item_arg|0*/1); endtask
endclass
class e extends driver #(.RSP(wrong), .REQ(item));
 task run(); req.show(/*s:item_arg|0*/1); rsp.show(/*s:wrong_arg|0*/1); endtask
endclass
endpackage
""")
case("static singleton and chained result", tb_DOT_sv="""
class A; static A inst; static function A get(); return inst; endfunction function void go(int a_arg); endfunction endclass
class B; function void go(int b_arg); endfunction endclass
class C; B go_h; function void f(); A::get().go(/*s:none*/1); A::inst.go(/*s:a_arg|0*/1); endfunction endclass
""")
case("array-method item and with", tb_DOT_sv="""
class A; function int id(int a_arg); endfunction endclass
class B; function int id(int b_arg); endfunction endclass
class C; A item; B q[$]; function void f(); B r[$]; r = q.find(x) with (x.id(/*s:none*/1) == 1);
 q[0].id(/*s:b_arg|0*/1); r[$].id(/*s:b_arg|0*/1); q[q.size()-1].id(/*s:b_arg|0*/1); endfunction endclass
""")
# --- several open files, unsaved ---------------------------------------
case("unsaved: a field's type changes in another open file", edit={"lib.sv": ("A h;", "B h;")},
 lib_DOT_sv="""package lib;
class A; function void go(int a_arg); endfunction endclass
class B; function void go(int b_arg); endfunction endclass
class cfg; A h; endclass
endpackage
""", tb_DOT_sv="""module tb; import lib::*; cfg c; initial c.h.go(/*s:b_arg|0*/1); endmodule
""")
case("unsaved: base class changes in another open file", edit={"lib.sv": ("extends A", "extends B")},
 lib_DOT_sv="""package lib;
class A; function new(int a_arg); endfunction function void go(int a_arg); endfunction endclass
class B; function new(int b_arg); endfunction function void go(int b_arg); endfunction endclass
class mid extends A; function new(int mid_arg); super.new(1); endfunction endclass
typedef A al;
endpackage
""", tb_DOT_sv="""class u extends lib::mid; function new(); super.new(/*s:mid_arg|0*/1); super.go(/*s:b_arg|0*/1); endfunction endclass
""")
# --- rename ------------------------------------------------------------
case("rename: a method, receivers of every shape", tb_DOT_sv="""
class A; function void
/*=1*/go(int a); endfunction endclass
class B; function void go(int b); endfunction endclass
class C;
 A h; A arr[4]; B b;
 task t(A p, B q);
  B h2;
  h./*r1*/go(1); arr[2]./*=1*/go(1); this.h./*=1*/go(1); p./*=1*/go(1); q.go(1); b.go(1); h2.go(1);
  begin B h; h.go(1); end
  foreach (arr[i]) arr[i]./*=1*/go(1);
 endtask
endclass
""")
case("rename: a field reached through locals of the same name", tb_DOT_sv="""
class A; int
/*=1*/len; endclass
class B; int len; endclass
class C;
 task t1(); A it; it./*r1*/len = 1; endtask
 task t2(); B it; it.len = 2; endtask
 task t3(A it); it./*=1*/len = 3; endtask
 task t4(B it); it.len = 4; endtask
endclass
""")
case("rename: a local shadowing a class field", tb_DOT_sv="""
class A; int v; endclass
class C;
 A it;
 task t1(); A /*r1*/it; /*=1*/it.v = 1; /*=1*/it = new; endtask
 task t2(); it.v = 2; endtask
endclass
""")
case("rename: same-named classes in two packages", tb_DOT_sv="""
package pa; class drv; int
/*=1*/n; endclass
class u; drv d; task t(); d./*r1*/n = 1; endtask endclass endpackage
package pb; class drv; int n; endclass
class u; drv d; task t(); d.n = 1; endtask endclass endpackage
module m; pa::drv x; pb::drv y; initial begin x./*=1*/n = 1; y.n = 2; end endmodule
""")
case("rename: field across two open files with same-named classes",
 pa_DOT_sv="""package pa; class drv; int /*=1*/n; endclass endpackage
""", pb_DOT_sv="""package pb; class drv; int n; endclass endpackage
""", ua_DOT_sv="""module ua; import pa::*; drv d; initial d./*r1*/n = 1; endmodule
""", ub_DOT_sv="""module ub; import pb::*; drv d; initial d.n = 1; endmodule
""")
case("rename: generate-scoped handles", tb_DOT_sv="""
class A; int /*=1*/n; endclass
class B; int n; endclass
module t;
 if (1) begin : g0
  A h = new;
  initial h./*r1*/n = 1;
 end
 if (1) begin : g1
  B h = new;
  initial h.n = 1;
 end
endmodule
""")
case("rename: struct field through a parameter type", tb_DOT_sv="""
package p; typedef struct { int /*=1*/addr; } t1; typedef struct { int addr; } t2; endpackage
module m1 #(parameter type T = p::t1); T x; assign x./*r1*/addr = 1; endmodule
module m2 #(parameter type T = p::t2); T x; assign x.addr = 1; endmodule
""")
case("rename: inherited field, derived class of the same name", tb_DOT_sv="""
package bp; class agent; int /*=1*/cnt; endclass endpackage
package mp; class agent extends bp::agent; task t(); this./*r1*/cnt = 1; endtask endclass
class u; agent a; task t(); a./*=1*/cnt = 2; endtask endclass endpackage
class other; int cnt; endclass
""")
case("rename: field by a formal that inherits its type", tb_DOT_sv="""
class A; int n; endclass
class B; int
/*=1*/n; endclass
class C; A r; task t(B l, r); l./*r1*/n = r./*=1*/n; endtask endclass
""")
