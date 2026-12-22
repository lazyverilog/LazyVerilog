CASES = {}
def case(name, open=None, edit=None, **files):
    CASES[name] = dict(open=open, edit=edit, files={k.replace("_DOT_", "."): v for k, v in files.items()})
MAC = """`ifndef M_SVH
`define M_SVH
`define object_new \\
    function new (string name=""); \\
      super.new(name); \\
    endfunction : new
`endif
"""
ROOT = "class obj; function new(string root_name); endfunction virtual task pre_start(); endtask endclass\n"
for tag, pkgincl in (("standalone files", False), ("files included by a package", True)):
    F = {"m_DOT_svh": MAC, "root_DOT_sv": ROOT}
    B = "class base_vseq extends obj;\n  `object_new\n  virtual task pre_start(); super.pre_start(); endtask\n virtual task go(int g); endtask\nendclass\n"
    D = "class d_vseq extends base_vseq;\n  `object_new\n  virtual task pre_start();\n    super.pre_start(/*s:pre_start|0*/);\n super.go(/*s:int g|0*/1); endtask\nendclass\n"
    D2 = "class e_vseq extends base_vseq;\n  function new(string n); super.new(/*s:string name|0*/n); endfunction\n  virtual task pre_start();\n    super.pre_start(/*s:pre_start|0*/);\n  endtask\nendclass\n"
    if pkgincl:
        F["p_DOT_sv"] = "`include \"m.svh\"\npackage p;\n`include \"base.svh\"\n`include \"d.svh\"\n`include \"e.svh\"\nendpackage\n"
        case(tag, open=["d.svh", "e.svh"], **F, base_DOT_svh=B, d_DOT_svh=D, e_DOT_svh=D2)
    else:
        inc = '`include "m.svh"\n'
        case(tag, open=["d.sv", "e.sv"], **F, base_DOT_sv=inc+B, d_DOT_sv=inc+D, e_DOT_sv=inc+D2)
