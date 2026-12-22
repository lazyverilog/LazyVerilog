CASES = {}
def case(name, files, open=None, edit=None): CASES[name] = dict(open=open, edit=edit, files=files)
M = "class mem; function int\n%sset_cov(int m_arg); endfunction endclass\n"
def blk(mark, other, own=True): return ("class blk; mem mems[int unsigned];\n" + (" virtual function int set_cov(int b_arg); endfunction\n" if own else "") + other +
 f" function void go();\n  foreach (mems[mem_]) void'(mems[mem_].{mark}set_cov(/*s:m_arg|0*/1));\n endfunction\nendclass\n")
O1 = " function void show();\n  foreach (mems[mem_]) begin mem mem_i = mems[mem_]; end\n endfunction\n"
O2 = " function void add(mem mem_); endfunction\n"
O3 = " function void add(); mem mem_ = null; endfunction\n"
for n, o in (("none", ""), ("a formal `mem mem_` elsewhere", O2), ("a local `mem mem_` elsewhere", O3)):
    for own in (True, False):
        k = f"[{n}] own={own}"
        case("def, closed " + k, {"mem.sv": M % "/*D1*/", "blk.sv": blk("\n/*d1*/", o, own)}, ["blk.sv"])
        case("def, one file " + k, {"blk.sv": M % "/*D1*/" + blk("\n/*d1*/", o, own)})
        case("rename, both open " + k, {"mem.sv": M % "/*=1*/", "blk.sv": blk("/*r1*/", o, own)})
        case("rename, one file " + k, {"blk.sv": M % "/*=1*/" + blk("/*r1*/", o, own)})
SQ = "class sb; virtual function bit\n%srel(int r_arg); endfunction endclass\n"
for n, o in (("no namesake", ""), ("formal sp elsewhere", " function void add(sb sp); endfunction\n")):
    t = "class req; sb sp; endclass\nclass sqr; req q[$];\n" + o + " function void f(int i);\n  if (q[i].sp.%srel(/*s:r_arg|0*/1)) return;\n endfunction\nendclass\n"
    case(f"q[i].sp.rel def [{n}]", {"sb.sv": SQ % "/*D1*/", "t.sv": t % "\n/*d1*/"}, ["t.sv"])
    case(f"q[i].sp.rel rename [{n}]", {"sb.sv": SQ % "/*=1*/", "t.sv": t % "/*r1*/"})
