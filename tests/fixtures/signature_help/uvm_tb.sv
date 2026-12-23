// Signature help over a UVM testbench, against the real library in
// demo/uvm-core (scripts/fetch-corpora.sh uvm-core).
//
// tools/signature_help_smoke.py opens this file in lazyverilog-lsp and asks at
// every marker comment (its docstring has the format and the command line).

import uvm_pkg::*;
`include "uvm_macros.svh"

class lv_full_cfg extends uvm_object;
  rand int unsigned num_items = 8;
  `uvm_object_utils(lv_full_cfg)

  function new(string name = "lv_full_cfg");
    super.new(/*@0|new(string name = "")*/name);
  endfunction
endclass

class lv_full_item extends uvm_sequence_item;
  rand bit [31:0] addr;
  rand bit [31:0] data;
  `uvm_object_utils(lv_full_item)

  function new(string name = "lv_full_item");
    super.new(/*@0|new(string name = "uvm_sequence_item")*/name);
  endfunction
endclass

typedef class lv_full_driver;
typedef uvm_sequencer #(lv_full_item) lv_full_sequencer_t;
typedef uvm_analysis_port #(lv_full_item) lv_full_ap_t;

class lv_full_producer extends uvm_component;
  uvm_blocking_put_port #(lv_full_item) put_port;
  `uvm_component_utils(lv_full_producer)

  function new(string name, uvm_component parent);
    super.new(name, /*@1|new(string name, uvm_component parent)*/parent);
    put_port = new(/*@0|new(string name, uvm_component parent, int min_size = 1, int max_size = 1)*/"put_port", this);
  endfunction

  task run_phase(uvm_phase phase);
    lv_full_item item;
    phase.raise_objection(/*@0|raise_objection(uvm_object obj, string description = "", int count = 1)*/this);
    repeat (8) begin
      item = lv_full_item::type_id::create(/*@0|function T create(string name = "", uvm_component parent = null, string contxt = "")*/"item");
      put_port.put(item);
    end
    phase.drop_objection(
        this,
        /*@1|drop_objection(uvm_object obj, string description = "", int count = 1)*/"done (all items, really)");
  endtask
endclass

class lv_full_driver extends uvm_component;
  uvm_blocking_put_imp #(lv_full_item, lv_full_driver) put_export;
  uvm_analysis_port #(lv_full_item) taps[4];
  lv_full_ap_t ap;
  uvm_tlm_analysis_fifo #(lv_full_item) fifo_q[$];
  `uvm_component_utils(lv_full_driver)

  function new(string name, uvm_component parent);
    super.new(name, parent);
    put_export = new(/*@0|new(string name, IMP imp)*/"put_export", this);
    foreach (taps[i])
      taps[i] = new(/*@0|new(string name, uvm_component parent)*/$sformatf("taps[%0d]", i), this);
    this.ap = new("ap", /*@1|new(string name, uvm_component parent)*/this);
    fifo_q[0] = new(/*@0|new(string name, uvm_component parent = null)*/"fifo", this);
  endfunction

  task put(lv_full_item t);
    `uvm_info("DRV", $sformatf("addr=%0h", t.addr), UVM_LOW)
  endtask
endclass

class lv_full_env extends uvm_env;
  lv_full_cfg cfg;
  lv_full_producer producer;
  lv_full_driver driver;
  lv_full_sequencer_t sqr;
  `uvm_component_utils(lv_full_env)

  extern function new(string name, uvm_component parent);
  extern virtual function void build_phase(uvm_phase phase);

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    producer.put_port.connect(/*@0|connect(this_type provider)*/driver.put_export);
  endfunction
endclass

function lv_full_env::new(string name, uvm_component parent);
  super.new(/*@0|new(string name = "env", uvm_component parent = null)*/name, parent);
endfunction

function void lv_full_env::build_phase(uvm_phase phase);
  not_declared_c mystery;
  super.build_phase(phase);
  cfg = new(/*@0|new(string name = "lv_full_cfg")*/"cfg");
  sqr = new(/*@0|new(string name, uvm_component parent = null)*/"sqr", this);
  producer = lv_full_producer::type_id::create(/*@0|function T create(string name, uvm_component parent, string contxt = "")*/"producer", this);
  driver = lv_full_driver::type_id::create("driver", /*@1|function T create(string name, uvm_component parent, string contxt = "")*/this);
  mystery = new(/*@none*/"mystery");
  undeclared = new(/*@none*/"undeclared");
endfunction
