// Hints are written in place; see tools/argument_hints_smoke.py.
import lib_pkg::*;

class item_c extends object_c;
  function new(int id, int kind = 0);
    super.new("item");
  endfunction
endclass

class my_driver_c extends driver_c #(item_c);
  typedef registry_c #(my_driver_c) type_id;
  port_c #(item_c, my_driver_c) put_export;

  function new(string name, component_c parent);
    super.new(name, parent);
    put_export = new("put_export", this);
    req.print(«depth:»1, «verbose:»0);
    req = new(«id:»1, «kind:»2);
    unknown = new(1, 2);
  endfunction

  task run();
    my_driver_c other = my_driver_c::type_id::create("other", null, «context_name:»"top");
    /* 한글 */ req.print(«depth:»3, «verbose:»1);
  endtask
endclass

module tb;
  my_driver_c drv;
  initial drv.req.print(1, 0);
endmodule
