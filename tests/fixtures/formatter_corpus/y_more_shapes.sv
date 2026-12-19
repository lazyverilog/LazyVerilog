// Syntax shapes the external corpus has and the rest of this corpus lacked
// (tests/test_formatter_syntax_coverage.cpp), written for the corpus: DPI
// imports, testbench statements, constraints, covergroups and assertions.

import "DPI-C" function void y_read_elf(input string filename);
import "DPI-C" context function void y_read_section(input longint address, inout byte buffer [],
                                                     input chandle handle);

covergroup y_cu_cg (string name);
  option.name = name;
endgroup : y_cu_cg

package y_pkg;
  time Y_CLK_HI = 5ns;  // clock high time
  parameter time Y_TA = 0ps;
  localparam int Y_MAX = 15;
  import "DPI-C" function int y_time (inout int tloc [4]);

  task automatic y_wait_none();
  endtask

  class y_box #(type T = int);
    T value;
  endclass

  class y_item;
    localparam int unsigned NUM_CHECKS = 32'd3;
    rand bit [3:0] rs1;
    rand bit [3:0] lst [4];
    constraint c_dist { rs1 dist { [0:9] := 10, 10 := 2, Y_MAX := 3 }; }
    constraint c_loop {
      foreach (lst[i]) {
        lst[i] < 8;
      }
    }
    constraint c_cond { if (!(rs1 inside {[1:2]})) rs1 > 3; }
  endclass
endpackage

interface y_if (input logic clk);
  wire reset;
  logic [1:0] q, d;
  assign q = d + 2'd1;
  function automatic logic y_tag_err();
    return 1'b0;
  endfunction
endinterface

interface y_pif #(parameter int W = 1) ();
  logic [W-1:0] data;
endinterface

module y_sub #(
  parameter type TagType = int,
  parameter type CfgT = int
) ();
endmodule

module y_more_shapes (
  input logic clk_i,
  input logic rst_ni
);
  import y_pkg::*;

  (* no_ungroup *)
  logic [3:0] a, b;
  integer cycles;
  byte buffer [];
  event e_done;
  enum logic [1:0] {
    Y_A,
    Y_B
  } y_state;
  virtual y_if vif;
  virtual y_pif #(
    .W(2)
  ) vpif;
  bit [11:0] csr_q [] = {};
  typedef struct packed {
    logic [1:0] lo;
    logic [1:0] hi;
  } pair_t;
  pair_t [1:0] pairs = '{0: '{lo: 2'd1, hi: 2'd2}, default: '0};

  y_sub #(
    .TagType(logic),
    .CfgT   (y_box#(int))
  ) u_sub ();

  function automatic int y_count(input longint divisor, input byte step);
    int n = 0;
    while (n < 4) n++;
    ;
    assert (divisor > 0);
    if (step == 0) return 0;
    else return n;
  endfunction

  function automatic int y_args(int x = 1, int y = 2, int z = 3);
    return x + y + z;
  endfunction

  task automatic y_drive();
    wait (a == 4'd1);
    for (int k = 0; k < 2; k++) b[k] = 1'b0;
    foreach (buffer[i]) buffer[i] = 8'd0;
    void'(y_args(1, , 3));
    ;
  endtask

  initial begin
    automatic y_item it = new();
    int ok;
    ->e_done;
    wait (a == 4'd1);
    wait (b === 4'd0);
    for (cycles = 0; cycles < 4; cycles++) a <= a + 4'd1;
    for (int i = 0; i <= 3; i++) if (a[i]) b[i] = 1'b1;
    for (int i = 3; i >= 0; i--) b[i] = 1'b0;
    for (int unsigned i = 0; i < 4; ++i) a[i] = 1'b0;
    for (logic [3:0] k = 0; k < 4'd8; k += 4'd2) b = k;
    while (a != 0) a--;
    while (!(a == 0 && b == 0)) a = '0;
    while (y_count(64'd1, 8'd1) > 9) a = '0;
    if (a[0]) if (b[0]) a = '0;
    if (a[1]) ;
    else ;
    buffer = new[cycles];
    ok = it.randomize() with { rs1 > 2; };
    foreach (it.lst[i]) b = it.lst[i];
    chk_a : assert (a == a);
    void'($urandom(3));
    fork
      y_drive();
    join_none
    disable fork;
  end

  assert final ($onehot0(a));

  lock_req : assume property (@(posedge clk_i) disable iff (~rst_ni) a[0] |-> b[0] |-> a[1]);

  always @(posedge clk_i && a[0]) b <= a;

  for (genvar g = 0; g < 2; g++) begin : gen_y
    ;
    typedef enum logic [1:0] {
      S_IDLE,
      S_BUSY
    } state_e;
    state_e st;
  end

  covergroup y_cg (int lo) @(posedge clk_i);
    cp_a : coverpoint (a) {
      bins one = {1} iff (b == 4'd0);
      bins scoped = {2} iff (y_pkg::Y_MAX == 15);
      ignore_bins ign = {3} iff (!a[0] && !b[0]);
      bins ok[] = {[0:15]} with (item > 1 && item < 9);
      bins rest = default;
    }
    cp_b : coverpoint b;
    x_ab : cross cp_a, cp_b iff (!rst_ni) {
      ignore_bins ign_x = !binsof(cp_a) intersect {3};
    }
  endgroup : y_cg
endmodule
