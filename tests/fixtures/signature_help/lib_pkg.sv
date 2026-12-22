// The closed library of signature_help/tb.sv: indexed, never opened.
package lib_pkg;
  class object_c;
    extern function new(string name = "");
    virtual function void print(int depth = 0, bit verbose = 1);
    endfunction
  endclass

  function object_c::new(string name = "");
  endfunction

  class component_c extends object_c;
    function new(string name, component_c parent);
      super.new(name);
    endfunction
  endclass

  class port_c #(type T = int, type IMP = int) extends component_c;
    `define PORT_COMMON(TYPE_NAME) \
      function new(string name, IMP imp); super.new(name, null); endfunction \
      virtual function string get_type_name(); return TYPE_NAME; endfunction
    `PORT_COMMON("port_c")
  endclass

  class registry_c #(type T = component_c);
    static function T create(string name, component_c parent, string context_name = "");
      T obj = new(name, parent);
      return obj;
    endfunction
  endclass

  class driver_c #(type REQ = object_c) extends component_c;
    REQ req;
    function new(string name, component_c parent);
      super.new(name, parent);
    endfunction
  endclass
endpackage
