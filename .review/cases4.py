CASES = {}
def case(name, open=None, edit=None, **files):
    CASES[name] = dict(open=open, edit=edit, files={k.replace("_DOT_", "."): v for k, v in files.items()})
BASE = """class base_vseq;
 function new(string base_name); endfunction
 virtual task pre_start(int base_arg); endtask
 int unsigned cfg_n; other o;
endclass
class other; function void go(int o_arg); endfunction endclass
"""
M = {
"utils macro, no args": "  `uvm_object_new\n",
"utils macro with args": "  `uvm_object_utils(d_vseq)\n",
"both": "  `uvm_object_utils(d_vseq)\n  `uvm_object_new\n",
"begin/end with fields": "  `uvm_object_utils_begin(d_vseq)\n    `uvm_field_int(x, UVM_ALL_ON)\n  `uvm_object_utils_end\n",
"macro then blank then constraint": "  `uvm_object_new\n\n  constraint c { x > 1; }\n",
"macro then typedef": "  `uvm_object_new\n\n  typedef int q_t[$];\n",
"no macro": "",
}
for n, m in M.items():
    case("undefined macro: " + n, open=["d.sv"], base_DOT_sv=BASE, d_DOT_sv="class d_vseq extends base_vseq;\n  rand int x; other h;\n" + m + """
  virtual task pre_start(int d_arg);
    super.pre_start(/*s:base_arg|0*/1);
    h.go(/*s:o_arg|0*/1);
    o.go(/*s:o_arg|0*/1);
    this.pre_start(/*s:d_arg|0*/1);
  endtask
  function new(string d_name);
    super.new(/*s:base_name|0*/"");
    h = new(/*s:none*/);
  endfunction
endclass
""")
case("undefined macro, out-of-block constructor", open=["d.sv"], base_DOT_sv=BASE, d_DOT_sv="""class d_vseq extends base_vseq;
  `uvm_object_utils(d_vseq)
  extern function new(string d_name);
  extern virtual task pre_start(int d_arg);
endclass
function d_vseq::new(string d_name);
  super.new(/*s:base_name|0*/d_name);
endfunction
task d_vseq::pre_start(int d_arg);
  super.pre_start(/*s:base_arg|0*/1);
endtask
""")
case("undefined macro on a parameterized base", open=["d.sv"], base_DOT_sv="""class base_vseq #(type T = int);
 function new(string base_name); endfunction
 virtual task pre_start(int base_arg); endtask
endclass
""", d_DOT_sv="""class d_vseq extends base_vseq #(.T(foo));
  `uvm_object_new
  virtual task pre_start(int d_arg);
    super.pre_start(/*s:base_arg|0*/1);
  endtask
endclass
""")
