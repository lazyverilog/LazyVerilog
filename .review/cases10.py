CASES = {}
def case(name, files, open=None, edit=None): CASES[name] = dict(open=open, edit=edit, files=files)
# more shapes of the same-name-base regression, and other places a cycle guard goes by bare name
case("typedef of a base with the same name, different pkg", {"v.sv": "package vend; class drv; int /*=1*/n; endclass class env; drv d; endclass endpackage\n",
 "m.sv": "package mine;\nclass env extends vend::env;\n task t(); d./*r1*/n = 1; endtask\nendclass\nclass cfg; int n; endclass\nendpackage\n"})
case("hover-equivalent: definition of the inherited field itself", {"v.sv": "package vend; class drv; int n; endclass class env; drv\n/*D1*/d; endclass endpackage\n",
 "m.sv": "package mine;\nclass env extends vend::env;\n task t();\n/*d1*/d.n = 1; endtask\nendclass\nendpackage\n"}, ["m.sv"])
case("two levels: x extends env(mine) extends vend::env", {"v.sv": "package vend; class drv; int\n/*D1*/n; endclass class env; drv d; endclass endpackage\n",
 "m.sv": "package mine;\nclass env extends vend::env; endclass\nclass x extends env;\n task t(); d.\n/*d1*/n = 1; endtask\nendclass\nclass cfg; int n; endclass\nendpackage\n"}, ["m.sv"])
case("vif of the inherited base, common driver code", {"v.sv": "interface bus_if; logic\n/*D1*/valid; endinterface\npackage vend; class driver; virtual bus_if vif; endclass endpackage\n",
 "m.sv": "package mine;\nclass driver extends vend::driver;\n task t(); vif.\n/*d1*/valid = 1; endtask\nendclass\nendpackage\n"}, ["m.sv"])
case("cfg object in inherited base", {"v.sv": "package vend; class cfg_c; bit\n/*D1*/active; endclass class agent; cfg_c cfg; endclass endpackage\n",
 "m.sv": "package mine;\nclass agent extends vend::agent;\n bit active;\n task t(); if (cfg.\n/*d1*/active) ; endtask\nendclass\nendpackage\n"}, ["m.sv"])
case("rename, cfg.active vs own active", {"v.sv": "package vend; class cfg_c; bit /*=1*/active; endclass class agent; cfg_c cfg; endclass endpackage\n",
 "m.sv": "package mine;\nclass agent extends vend::agent;\n bit active;\n task t(); if (cfg./*r1*/active) active = 1; endtask\nendclass\nendpackage\n"})
case("rename own active, cfg.active must stay", {"v.sv": "package vend; class cfg_c; bit active; endclass class agent; cfg_c cfg; endclass endpackage\n",
 "m.sv": "package mine;\nclass agent extends vend::agent;\n bit /*r1*/active;\n task t(); if (cfg.active) /*=1*/active = 1; endtask\nendclass\nendpackage\n"})
