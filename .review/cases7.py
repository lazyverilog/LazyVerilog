CASES = {}
def case(name, files, open=None, edit=None): CASES[name] = dict(open=open, edit=edit, files=files)
LIB = "class sub; function void\n/*D3*/kick(int k); endfunction endclass\nclass mem; sub s; int\n/*D2*/n; function void\n/*D1*/lock(int l_arg); endfunction endclass\nclass decoy; int n; function void lock(int dec); endfunction function void kick(int dec); endfunction endclass\nclass phase; int id; function void lock(int ph); endfunction endclass\n"
DIM = {"int unsigned": "int unsigned", "queue": "$", "fixed": "4", "string": "string", "class": "phase", "int": "int"}
def body(pre, post, idx="i"):
    a = f"m[{idx}]."
    return f"{pre}\n   {a}\n/*d1*/lock(/*s:l_arg|0*/1);\n   {a}\n/*d2*/n = 1;\n   {a}s.\n/*d3*/kick(/*s:int k|0*/1);\n{post}"
for dn, d in DIM.items():
    for loop, (a, b) in {"foreach": ("  foreach (m[i]) begin", "  end"), "plain index": ("  begin", "  end")}.items():
        idxdecl = "" if loop == "foreach" else f" {'int' if dn in ('queue','fixed') else d} i;"
        for where in ("other file closed", "same file"):
            use = f"class user; mem m[{d}];\n function void f();{idxdecl}\n{body(a, b)}\n endfunction\nendclass\n"
            if where == "same file": case(f"{loop} over [{dn}], {where}", {"tb.sv": LIB + use})
            else: case(f"{loop} over [{dn}], {where}", {"lib.sv": LIB, "tb.sv": use}, ["tb.sv"])
RL = "class sub; function void kick(int k); endfunction endclass\nclass mem; sub s; int /*=1*/n; endclass\nclass decoy; int n; endclass\nclass phase; int n; endclass\n"
for dn, d in DIM.items():
    u = f"class user; mem m[{d}];\n function void f(mem p);\n  p./*r1*/n = 0;\n  foreach (m[i]) m[i]./*=1*/n = 1;\n  foreach (m[i]) begin m[i]./*=1*/n = 2; this.m[i]./*=1*/n = 3; end\n endfunction\nendclass\n"
    case(f"rename field used via foreach over [{dn}], same file", {"tb.sv": RL + u})
    case(f"rename field used via foreach over [{dn}], two open files", {"lib.sv": RL, "tb.sv": u})
