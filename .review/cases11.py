CASES = {}
def case(name, files, open=None, edit=None): CASES[name] = dict(open=open, edit=edit, files=files)
L = """class sl; int path; endclass
class concat;
 int /*%s*/slices[];
 function void set(int t[]); slices = t; endfunction
 function void add(int s); /*=1*/slices = new[/*=1*/slices.size() + 1] (/*=1*/slices); /*=1*/slices[0] = s; endfunction
 function void path(); foreach (/*=1*/slices[i]) $display(/*=1*/slices[i]); this./*=1*/slices[0] = 1; endfunction
endclass
""".replace("slices = t", "/*=1*/slices = t")
case("dynamic array field, from the declaration", {"l.sv": L % "r1", "u.sv": "class u; concat p[$];\n function void f(concat h); h./*=1*/slices[0] = 1; foreach (p[i]) begin concat c = p[i]; foreach (c./*=1*/slices[j]) $display(c./*=1*/slices[j]); end endfunction\nendclass\n"})
case("dynamic array field, from a use", {"l.sv": L % "=1", "u.sv": "class u; concat p[$];\n function void f(concat h); h./*r1*/slices[0] = 1; foreach (p[i]) begin concat c = p[i]; foreach (c./*=1*/slices[j]) $display(c./*=1*/slices[j]); end endfunction\nendclass\n"})
case("dynamic array field, one file", {"l.sv": (L % "r1") + "class u; concat p[$];\n function void f(concat h); h./*=1*/slices[0] = 1; foreach (p[i]) begin concat c = p[i]; foreach (c./*=1*/slices[j]) $display(c./*=1*/slices[j]); end endfunction\nendclass\n"})
