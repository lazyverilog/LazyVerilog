CASES = {}
def case(name, files, open=None, edit=None): CASES[name] = dict(open=open, edit=edit, files=files)
BASE = "package base_pkg;\nclass seqr; int\n/*D1*/n; function void\n/*D2*/start(int s_arg); endfunction endclass\nclass agent;\n seqr sqr;\nendclass\nendpackage\n"
MY = "package my_pkg;\nclass agent extends base_pkg::agent;\n function void f();\n  sqr.\n/*d2*/start(/*s:s_arg|0*/1);\n  sqr.\n/*d1*/n = 1;\n  this.sqr.\n/*d2*/start(/*s:s_arg|0*/1);\n endfunction\nendclass\n%sendpackage\n"
DEC = "class dec; int n; function void start(int dec_arg); endfunction endclass\n"
case("A same-name base, no decoy", {"base.sv": BASE, "my.sv": MY % ""}, ["my.sv"])
case("A same-name base, decoy class in the file", {"base.sv": BASE, "my.sv": MY % DEC}, ["my.sv"])
case("A same-name base, both open", {"base.sv": BASE, "my.sv": MY % DEC})
case("A same-name base via import and different name (control)", {"base.sv": BASE.replace("class agent", "class agent_base"), "my.sv": (MY % DEC).replace("base_pkg::agent", "base_pkg::agent_base")}, ["my.sv"])
case("A user of the derived class outside", {"base.sv": BASE, "my.sv": "package my_pkg;\nclass agent extends base_pkg::agent; endclass\nendpackage\n",
 "tb.sv": "module tb; import my_pkg::*; agent a; initial begin a.sqr.\n/*d2*/start(/*s:s_arg|0*/1);\n end endmodule\n" + DEC}, ["tb.sv"])
RB = "package base_pkg;\nclass seqr; int /*=1*/n; endclass\nclass agent;\n seqr sqr;\nendclass\nendpackage\n"
RM = "package my_pkg;\nclass agent extends base_pkg::agent;\n function void f();\n  sqr./*r1*/n = 1; this.sqr./*=1*/n = 2;\n endfunction\nendclass\n%sendpackage\n"
case("R rename, base closed, decoy", {"base.sv": RB, "my.sv": RM % DEC}, ["my.sv"])
case("R rename, both open, decoy", {"base.sv": RB, "my.sv": RM % DEC})
case("R rename, both open, no decoy", {"base.sv": RB, "my.sv": RM % ""})
case("R rename from the declaration, both open, decoy", {"base.sv": RB.replace("=1", "r1"), "my.sv": (RM % DEC).replace("r1", "=1")})
case("R rename, different name (control)", {"base.sv": RB.replace("class agent", "class agent_base"), "my.sv": (RM % DEC).replace("base_pkg::agent", "base_pkg::agent_base")})
# realistic directories
LIB = "class xa; function void go(int a_go); endfunction endclass\nclass xb; function void go(int b_go); endfunction endclass\n"
cfg = lambda x, t: f"class cfg; x{x} h; function new({t} {x}_new); endfunction endclass\n"
env = lambda x, y, m: f"class env; cfg c;\n function new();\n  c = new({m('s:'+x+'_new|0')}1);\n  c.h.go({m('s:'+x+'_go|0')}1);\n endfunction\nendclass\n"
mk = lambda s: "/*" + s + "*/"; no = lambda s: ""
D = {"lib.sv": LIB,
 "a/a_pkg.sv": 'package a_pkg;\n`include "a_cfg.svh"\n`include "a_env.svh"\nendpackage\n', "a/a_cfg.svh": cfg("a", "string"), "a/a_env.svh": env("a", 0, no),
 "b/b_pkg.sv": 'package b_pkg;\n`include "b_cfg.svh"\n`include "b_env.svh"\nendpackage\n', "b/b_cfg.svh": cfg("b", "int"), "b/b_env.svh": env("b", 0, mk)}
case("D directories: inside b", D, ["b/b_env.svh"])
case("D directories: test importing b", {**D, "b/b_env.svh": env("b", 0, no), "tb/tb.sv": "module tb; import b_pkg::*;\n cfg c; b_pkg::cfg d; env e; initial begin c = new(/*s:b_new|0*/1); c.h.go(/*s:b_go|0*/1);\n d.h.go(/*s:b_go|0*/1); e.c.h.go(/*s:b_go|0*/1); end\nendmodule\n"}, ["tb/tb.sv"])
# stale edits: how long, and is it bounded
UL = "package lib;\nclass A; function void go(int a_arg); endfunction endclass\nclass B; function void go(int b_arg); endfunction endclass\nclass cfg; A h; endclass\nendpackage\n"
case("U unsaved field type in another open file", {"lib.sv": UL, "tb.sv": "module tb; import lib::*; cfg c; initial c.h.go(/*s:b_arg|0*/1); endmodule\n"}, edit={"lib.sv": ("A h;", "B h;")})
