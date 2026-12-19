// More syntax shapes the external corpus has and the rest of this corpus
// lacked (tests/test_formatter_syntax_coverage.cpp): programs, interfaces
// with behaviour, force/release, waits, dist weights and cross selections.

`timescale 1ns / 1ps

package z_pkg_dummy;
  localparam int Z_ONE = 1;
endpackage

typedef class z_item;
typedef bit [11:0] z_csr_t;
typedef int unsigned z_perm_t [2][4];

interface z_if
  import z_pkg_dummy::*;
#(
  parameter int DATA_WIDTH = 32
) (
  input logic clk
);
  localparam STRB_WIDTH = DATA_WIDTH / 8;
  import z_pkg_dummy::*;
  logic [STRB_WIDTH-1:0] strb;
  logic ready;
  always_comb begin
    ready = |strb;
  end
  always begin
    #1 strb = '0;
  end
  initial begin
    strb = '1;
  end
endinterface : z_if

program z_prog
  import z_pkg_dummy::*;
#(
  parameter string PortName = "port 0",
  parameter longint unsigned DramBase = 'h8000_0000
) (
  input logic clk_i
);
  timeunit 1ps;
  timeprecision 1ps;
  logic seq_end, prog_end;
  assign prog_end = seq_end;
  task automatic z_apply();
    unique case (seq_end)
      1'b0: ;
      default: ;
    endcase
    assert (seq_end) else $error("not ended");
    assert (DramBase > 0);
  endtask
endprogram

class z_item;
  rand bit [3:0] rs1, rs2;
  rand bit delay;
  int pct = 10;
  constraint c_unique { unique {rs1, rs2}; }
  constraint c_dist { delay dist {1 :/ pct, 0 :/ 100 - pct}; }
  constraint c_if {
    if (rs1 > 0) {
      rs2 < rs1;
    }
    if (!(rs1 inside {[1:2]}) || rs2 == 0) rs1 != 3;
  }
  constraint c_solve { solve this.rs1 before rs2; }
  function void post();
    this.pct++;
  endfunction
endclass

module z_tb_shapes;
  timeunit 1ns; timeprecision 1ps;
  (* keep *)
  logic clk, rst_n, d, q;
  logic [3:0] mem [8];
  wire #0.1 d_late = d;
  assign #0.01 q = d;
  assign (pull0, pull1) d = rst_n ? 1'b1 : 1'b0;
  default disable iff (!rst_n);
  struct {
    logic a;
    int b;
  } pair;
  enum int unsigned {
    Z_A,
    Z_B
  } z_state;
  typedef enum integer {
    Z_C,
    Z_D
  } z_int_e;
  z_item it, it2;
  real ratio;
  string name;

  function automatic [3:0] z_mix(input [3:0] x, shortint unsigned n);
    return x;
  endfunction

  task automatic z_write(input integer addr, logic [7:0] val);
    mem[addr] = val[3:0];
  endtask

  ;

  initial begin
    it = new;
    it2 = new it;
    ratio = real'(mem[0]) / 2.0;
    if (name inside {"zero", "x0"}) name = "";
    while (z_mix(4'd1, 16'd2) != 0) break;
    while (~rst_n) @(posedge clk);
    wait (it.rs1 > 0);
    wait (!rst_n);
    wait (d && (q != 0));
    wait (d || q);
    force z_tb_shapes.d = 1'b0;
    release z_tb_shapes.d;
    do begin
      d = ~d;
    end while (d != 1'b0);
    do d = 1'b1; while (q == 1'b0);
    for (integer i = 0; i < 2; i++) d = q;
    repeat (2) @(posedge clk);
    fork
      forever begin
        @(posedge clk);
      end
      wait (q === 1'b1);
      if (d) d = 1'b0;
    join_any
    if (d) void'(it.randomize() with { rs1 >= 2; });
    if (!std::randomize(d) with { d == 1'b1; }) $display("%t: failed", $time);
  end

  always @(*) q = d;
  always_latch begin
    if (clk) q = d;
  end

  initial assert (mem[0] == 0);
  chk_start : assume (rst_n) else $error("reset");

  for (genvar i = 0; i <= 3; i++) begin : gen_le
    assign mem[i][0] = d;
  end
  for (genvar i = 0; i < 4; ++i) begin : gen_pre
    initial begin
      mem[i] = '0;
    end
    function automatic int z_key();
      return i;
    endfunction
    if (i == 9) begin : gen_bad
      $fatal(1, "bad i");
    end
    default disable iff rst_n;
  end
  if (1) assign d = q;

  covergroup z_cg @(posedge clk);
    cp_d : coverpoint d {
      bins hit = {1} iff (it.delay);
      bins wrap = ([4'hE:$] => [0:1]);
      bins odd[2] = {[0:$]} with (item != 7'b0110011);
    }
    cp_m : coverpoint z_mix(mem[0], 16'd0);
    x_dq : cross cp_d, cp_m {
      ignore_bins ign = binsof(cp_d) intersect {3} iff (rst_n == 1'b0);
      ignore_bins ign2 = (!binsof(cp_d) intersect {1, 2}) && binsof(cp_m);
      ignore_bins ign3 = (binsof(cp_d) intersect {0}) with (cp_d > 0);
    }
  endgroup
endmodule
