CASES = {}
def case(name, files, open=None, edit=None): CASES[name] = dict(open=open, edit=edit, files=files)
SEQ = "class seq_base; extern virtual function bit\n/*D1*/is_relevant(); endclass\nfunction bit seq_base::is_relevant(); return 1; endfunction\n"
SEQ2 = "class seq_base; virtual function bit\n/*D1*/is_relevant(); return 1; endfunction endclass\n"
for en, sq in (("extern", SEQ), ("inline", SEQ2)):
  for bn, (fn, end) in {"inline body": ("", ""), "out-of-block body": ("OOB", "")}.items():
    use = "   if (q[i].sp.\n/*d1*/is_relevant() == 1) return;\n"
    req = "class request; int id; seq_base sp; endclass\n"
    if fn: t = "typedef class request;\nclass sqr; protected request q[$]; extern function void f(int i); endclass\nfunction void sqr::f(int i);\n" + use + "endfunction\n" + req
    else: t = "typedef class request;\nclass sqr; protected request q[$];\n function void f(int i);\n" + use + " endfunction\nendclass\n" + req
    case(f"q[i].sp.m(), {en}, {bn}", {"seq.sv": sq, "tb.sv": t}, ["tb.sv"])
    case(f"q[i].sp.m() under foreach, {en}, {bn}", {"seq.sv": sq, "tb.sv": t.replace("   if (q", "   foreach (q[i]) if (q")}, ["tb.sv"])
for w in ("inline", "oob"):
    f = "   foreach (mems[k]) begin\n    void'(mems[k].\n/*d1*/set_cov(1));\n   end\n"
    pre = "class blk; local mem mems[int unsigned]; "
    t = pre + "function void go();\n" + f + "endfunction virtual function int set_cov(int a); endfunction endclass\n" if w == "inline" else pre + "extern function void go(); extern virtual function int set_cov(int a); endclass\nfunction void blk::go();\n" + f + "endfunction\nfunction int blk::set_cov(int a); endfunction\n"
    M = "class mem; function int\n/*D1*/set_cov(int m_arg); endfunction endclass\n"
    case(f"foreach (mems[k]) mems[k].m(), the caller's class has m too, {w}", {"mem.sv": M, "tb.sv": t}, ["tb.sv"])
    case(f"same, one file, {w}", {"tb.sv": M + t})
    case(f"same, caller's class without m, {w}", {"mem.sv": M, "tb.sv": t.replace("virtual function int set_cov(int a);", "virtual function int other(int a);").replace("blk::set_cov", "blk::other")}, ["tb.sv"])
    r = (M + t).replace("/*D1*/", "/*=1*/").replace("/*d1*/", "/*r1*/")
    case(f"rename it, one file, {w}", {"tb.sv": r})
