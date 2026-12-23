// Markers are read by tools/signature_help_smoke.py; see its docstring.
import lib_pkg::*;

class item_c extends object_c;
  function new(int id);
    super.new(/*@0|new(string name = "")*/"item");
  endfunction
endclass

class my_driver_c extends driver_c #(item_c);
  typedef registry_c #(my_driver_c) type_id;
  port_c #(item_c, my_driver_c) put_export;
  item_c pending[$];

  function new(string name, component_c parent);
    super.new(name, /*@1|new(string name, component_c parent)*/parent);
    put_export = new(/*@0|new(string name, IMP imp)*/"put_export", this);
    req = new(/*@0|new(int id)*/1);
    pending[0] = new(/*@0|new(int id)*/2);
    unknown = new(/*@none*/3);
  endfunction
endclass

module tb;
  my_driver_c drv;
  initial begin
    drv = my_driver_c::type_id::create(
        "drv, (the only one)",
        /*@1|function T create(string name, component_c parent, string context_name = "")*/null);
    drv.req.print(1, /*@1|print(int depth = 0, bit verbose = 1)*/0);
    missing.print(/*@none*/1);
  end
endmodule
