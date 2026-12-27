import subprocess,os
B='/tmp/claude-0/s/766661785213/scratchpad/partA/wt-ansi/build/lazyverilog-fmt'
Z="""[format.port_declaration]
align=true
align_adaptive=%s
section1_min_width=%d
section2_min_width=%d
section3_min_width=%d
section4_min_width=%d
section5_min_width=%d
[format.statement]
align=true
align_adaptive=%s
lhs_min_width=0
[format.var_declaration]
align=true
align_adaptive=%s
section1_min_width=%d
section2_min_width=%d
section3_min_width=%d
section4_min_width=%d
[format.instance]
align=true
align_adaptive=%s
instance_port_name_width=%d
instance_port_between_paren_width=%d
[format.enum_declaration]
align=true
align_adaptive=%s
enum_name_min_width=%d
enum_value_min_width=%d
[format.modport]
align=true
align_adaptive=%s
direction_min_width=%d
signal_min_width=%d
"""
def cfg(ad,m,top=''):
    a='true' if ad else 'false'
    return top+Z%((a,)+(m,)*5+(a,a)+(m,)*4+(a,m,m,a,m,m,a,m,m))
def go(name,src,ad=False,m=0,top=''):
    d=name; os.makedirs(d,exist_ok=True)
    open(d+'/lazyverilog.toml','w').write(cfg(ad,m,top)); open(d+'/a.sv','w').write(src)
    r=subprocess.run([B,d+'/a.sv'],capture_output=True,text=True); print('##',name,r.returncode,r.stderr[:200]); print(r.stdout)
go('1label',"module m;\nlogic x;\n(* keep *) logic a;\nmy_long_type_t [3:0] bb;\nendmodule\ntypedef enum {\nA=1,\n/* c */ BBBBB=2,\nC=3\n} t;\n")
go('2gap',"module m(\ninput logic aaaa,\ninput logic b [2]);\nint aaaa;\nint b=1;\nendmodule\n")
go('4fixed',"module m(\ninput logic a,\ninput long_type_t b,\ninput logic c);\nsub u(.a(x),.long_name_x(y),.b(z));\nendmodule\n",True,6)
go('5nodir',"module n(my_t x, my_t yy);endmodule\n",False,0)
go('8names',"module m(a,b);\ninput logic a, bbb;\noutput logic cc;\nlogic a, bbb;\nlogic cc;\nendmodule\nmodule k(input logic a, bbb,\noutput logic cc);endmodule\n")
go('9last',"module m(\ninput logic a, // a\ninput logic bb // b\n);\nsub u(.a(x), // a\n.bb(yy) // b\n);\nendmodule\n")
go('10region',"module m;\nassign a = 1;\n// verilog_format: off\nassign   q=1;\n// verilog_format: on\nassign bbbbbb = 2;\nint c = x +\n y;\nint dddddd = 2;\nendmodule\n")
go('11name',"module m;\nlogic a `KEEP;\nlogic bbbb;\nlogic c;\nendmodule\n")
go('12modport',"interface i;\nmodport p(\ninput a, // x\nc, // y\noutput ddd);\nendinterface\n")
go('13esc',"typedef enum {\n\\esc , bbbb } t;\ntypedef enum {\n\\esc , bbbb=1, c } t2;\n")
go('14default',"module m(\noutput reg q=1,\noutput reg abc,\noutput reg [3:0] dd = 4'b1010);\nendmodule\n")
go('7alone',"module m;\nassign a = 1;\nassign bb = 2;\n\nassign ccc = 3;\nint a = 1;\nendmodule\n",False,0,"[format]\ntab_align=true\n")
go('19',"module m;\nlogic a_longer_name;\nbus_t a;\nmuch_longer_type_t a;\nendmodule\n",False,0,"[format]\ncolumn_limit=30\n")
