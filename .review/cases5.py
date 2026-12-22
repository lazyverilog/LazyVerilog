CASES = {}
def case(name, open=None, edit=None, **files):
    CASES[name] = dict(open=open, edit=edit, files={k.replace("_DOT_", "."): v for k, v in files.items()})
LIB = "class xa; function void go(int a_go); endfunction endclass\nclass xb; function void go(int b_go); endfunction endclass\n"
PA = "package a_pkg;\nclass cfg; xa h; function new(string a_new); endfunction endclass\nclass env; cfg c; endclass\nendpackage\n"
PB = "package b_pkg;\nclass cfg; xb h; function new(int b_new); endfunction endclass\nclass env; cfg c; endclass\nendpackage\n"
TB = "module tb; import b_pkg::*;\n cfg c; env e;\n initial begin\n  c = new(/*s:b_new|0*/1);\n  c.h.go(/*s:b_go|0*/1);\n  e.c.h.go(/*s:b_go|0*/1);\n  e.c = new(/*s:b_new|0*/1);\n end\nendmodule\n"
for o in (["tb.sv"], ["tb.sv", "a_pkg.sv", "b_pkg.sv"]):
    case("cfg in two packages, import b, open=" + str(len(o)), open=o, lib_DOT_sv=LIB, a_pkg_DOT_sv=PA, b_pkg_DOT_sv=PB, tb_DOT_sv=TB)
case("cfg in two packages, used inside b's own class", open=["b_env.svh"], lib_DOT_sv=LIB, a_pkg_DOT_sv=PA,
 b_pkg_DOT_sv='package b_pkg;\n`include "b_cfg.svh"\n`include "b_env.svh"\nendpackage\n',
 b_cfg_DOT_svh="class cfg; xb h; function new(int b_new); endfunction endclass\n",
 b_env_DOT_svh="class env; cfg c;\n function new();\n  c = new(/*s:b_new|0*/1);\n  c.h.go(/*s:b_go|0*/1);\n endfunction\nendclass\n")
case("cfg in two packages: definition", open=["tb.sv"], lib_DOT_sv="class xa; function void go(int a_go); endfunction endclass\nclass xb; function void\n/*D1*/go(int b_go); endfunction endclass\n",
 a_pkg_DOT_sv=PA, b_pkg_DOT_sv=PB, tb_DOT_sv="module tb; import b_pkg::*;\n cfg c;\n initial c.h.\n/*d1*/go(1);\nendmodule\n")
case("cfg in two packages: rename a method through the field", lib_DOT_sv="class xa; function void go(int a_go); endfunction endclass\nclass xb; function void /*=1*/go(int b_go); endfunction endclass\n",
 a_pkg_DOT_sv=PA, b_pkg_DOT_sv=PB, ta_DOT_sv="module ta; import a_pkg::*; cfg c; initial c.h.go(1); endmodule\n", tb_DOT_sv="module tb; import b_pkg::*; cfg c; initial c.h./*r1*/go(1); endmodule\n")
case("agent extends base_pkg::agent: inherited field, definition", open=["my.sv"],
 base_DOT_sv="package base_pkg;\nclass seqr; function void\n/*D1*/start(int s); endfunction endclass\nclass agent;\n seqr sqr;\nendclass\nendpackage\n",
 my_DOT_sv="package my_pkg;\nclass agent extends base_pkg::agent;\n function void f();\n  sqr.\n/*d1*/start(1);\n endfunction\nendclass\nendpackage\n")
case("agent extends base_pkg::agent: rename a field's method",
 base_DOT_sv="package base_pkg;\nclass seqr; function void /*=1*/start(int s); endfunction endclass\nclass agent;\n seqr sqr;\nendclass\nendpackage\n",
 my_DOT_sv="package my_pkg;\nclass agent extends base_pkg::agent;\n function void f();\n  sqr./*r1*/start(1); this.sqr./*=1*/start(2);\n endfunction\nendclass\nclass dec; function void start(); endfunction endclass\nendpackage\n")
case("agent extends base_pkg::agent: rename a field",
 base_DOT_sv="package base_pkg;\nclass seqr; int /*=1*/n; endclass\nclass agent;\n seqr sqr;\nendclass\nendpackage\n",
 my_DOT_sv="package my_pkg;\nclass agent extends base_pkg::agent;\n function void f();\n  sqr./*r1*/n = 1; this.sqr./*=1*/n = 2;\n endfunction\nendclass\nclass dec; int n; endclass\nendpackage\n")
case("rename from the declaration of a field used via locals", 
 a_DOT_sv="class A; int /*r1*/len; endclass\nclass B; int len; endclass\n",
 u_DOT_sv="class U; A x; B y;\n task t(A p, B q); A l; B m; p./*=1*/len = q.len; l./*=1*/len = m.len; x./*=1*/len = y.len; foreach (q.len[i]) ; endtask\n task u(B x); x.len = 1; this.x./*=1*/len = 2; endtask\nendclass\n")
case("rename a formal, and a same-named field", tb_DOT_sv="""class A; int v; endclass
class C; A it;
 function void f(A /*r1*/it); /*=1*/it.v = 1; this.it.v = /*=1*/it.v; endfunction
 function void g(); it.v = 2; endfunction
endclass
""")
case("rename a class property, shadowed elsewhere", tb_DOT_sv="""class A; int v; endclass
class C; A /*r1*/it;
 function void f(A it); it.v = 1; this./*=1*/it.v = it.v; endfunction
 function void g(); /*=1*/it.v = 2; endfunction
 function void h(); A it; it.v = 2; endfunction
endclass
class D extends C; function void k(); /*=1*/it.v = 3; endfunction endclass
""")
case("rename a class property, out-of-block bodies", tb_DOT_sv="""class A; int /*=1*/v; endclass
class B; int v; endclass
class C; A it; extern function void g(); endclass
class E; B it; extern function void g(); endclass
function void C::g(); it./*r1*/v = 2; endfunction
function void E::g(); it.v = 2; endfunction
""")
case("rename through a typedef", tb_DOT_sv="""class A; int /*=1*/v; endclass
class B; int v; endclass
class P; typedef A t; t h; function void f(); h./*r1*/v = 1; endfunction endclass
class Q; typedef B t; t h; function void f(); h.v = 1; endfunction endclass
""")
case("rename through a type parameter", tb_DOT_sv="""class A; int /*=1*/v; endclass
class B; int v; endclass
class drv #(type REQ = int); REQ req; endclass
class da extends drv #(A); function void f(); req./*r1*/v = 1; endfunction endclass
class db extends drv #(B); function void f(); req.v = 1; endfunction endclass
""")
