// Testbench, generate and compilation-unit shapes the other fixtures lack.
// Written for the corpus in the style of the cva6 and cv32e40p testbenches;
// nothing is copied from them.
typedef logic [7:0] x_byte_t;
x_byte_t x_cu_q;
;
wire x_cu_w;

task x_cu_wait();
  #1;
endtask

function automatic int x_cu_fn();
  return 1;
endfunction

package x_base_pkg;
  typedef enum logic [1:0] {
    X_IDLE,
    X_RUN,
    X_STOP
  } state_e;
endpackage

package x_pkg;
  import x_base_pkg::*;

  typedef class x_item;

  class x_box #(
    type T = int
  );
    static int n;
    static function int count();
      return n;
    endfunction
  endclass

  function automatic void x_note(x_item item, x_item other);
  endfunction

  class x_item;
    rand logic [7:0] len;
    rand bit         wrap;
    rand logic [3:0] kind;
    typedef x_box #(x_item) box_t;

    constraint c_len {
      wrap -> len inside {8'd1, 8'd3, 8'd7};
      (kind == 4'd2) -> (len < 8'd16);
      if (wrap) {
        len > 0;
      } else {
        len == 0;
      }
      if (kind inside {4'd1, 4'd2}) {
        len != 8'd5;
      }
    }

    function new(string name = "x_item", x_item parent = null);
    endfunction

    function x_item copy_of();
      x_item t;
      t = new();
      x_note(this, null);
      return t;
    endfunction

    function int boxed();
      return x_box#(int)::count();
    endfunction
  endclass

  class x_seq extends x_box #(x_item);
  endclass
endpackage

interface x_if (
  input logic clk
);
  typedef logic [3:0] id_t;
  logic       valid;
  logic       ready;
  logic [7:0] data;

  assert property (@(posedge clk) (valid && !ready |=> $stable(data)));
endinterface

module x_sub (
  input logic a_i
);
endmodule

module x_tb_shapes #(
  parameter integer N_IN = 2,
  parameter type req_t = x_base_pkg::state_e,
  parameter type pair_t = struct packed {
    logic a;
    logic b;
  }
) (
  input wire clk,
  input wire rst_n
);
  import x_pkg::*;
  import x_base_pkg::*;

  genvar k;
  (* dont_touch = "true" *) logic keep_q;
  typedef req_t [0:N_IN-1] req_vec_t;
  localparam type data_t = logic [7:0];
  data_t          data_q   [4];
  state_e         state;
  logic [N_IN-1:0] one_hot;
  int             buffer   [];
  x_box #(virtual x_if) vif_box;

  x_if bus (.clk(clk));
  x_sub u_sub ((* async *) .a_i(keep_q));

  assign one_hot = {{N_IN - 1{1'b0}}, 1'b1};

  generate
    for (k = 0; k < N_IN; k++) begin : g_lane
      localparam int unsigned W = k + 1;
      for (genvar j = 0; j < 2; j++) begin : g_sub
      end
      lock: assert property (@(posedge clk) keep_q |-> ##1 keep_q);
    end
  endgenerate

  if (N_IN == 1) begin : g_one
  end else if (N_IN == 2) begin : g_two
  end

  generate
    if (N_IN > 0) begin : g_region
    end
  endgenerate

  initial begin
    string            msg;
    automatic longint rem = 0;
    x_item            item;
    ;
    item = new();
    void'(item.randomize());
    void'(item.randomize() with {len < 8'd4;});
    foreach (data_q[i]) begin
      if (data_q[i] == 0) continue;
      continue;
    end
    case (state)
      X_IDLE:  if (keep_q) rem = 1;
      default: ;
    endcase
    if (state inside {x_base_pkg::X_IDLE, x_base_pkg::X_RUN}) msg = "busy";
    assume (N_IN > 0)
    else $error("no lanes");
    fork
      x_cu_wait();
    join
    @(posedge bus.clk);
    @(posedge clk or negedge rst_n or posedge keep_q);
    buffer = new[4];
  end

  task automatic x_run();
    forever begin
      @(posedge clk);
    end
  endtask : x_run

  function automatic int x_count(input logic [7:0] v[4]);
    int n = 0;
    for (int i = 0; i < 4; i++) begin
      n += v[i];
    end
    foreach (v[i]) if (v[i] === 'x) return 0;
    void'(x_cu_fn());
    return n;
  endfunction

  covergroup cg @(posedge clk);
    cp_bit: coverpoint data_q[0][7:7];
    cp_state: coverpoint state iff (rst_n) {
      bins idle = {X_IDLE};
      ignore_bins stopped = {X_STOP} iff (!keep_q);
      ignore_bins off = {[0 : $]} with (!keep_q);
      bins seq = (X_IDLE => X_RUN => X_STOP);
    }
    cp_k: coverpoint keep_q;
    cp_v: coverpoint one_hot[0];
    cx: cross cp_state, cp_k, cp_v {
      ignore_bins both = binsof (cp_state) intersect {X_IDLE} && binsof (cp_k) intersect {1'b1} &&
          binsof (cp_v) intersect {1'b0};
      ignore_bins par = (binsof (cp_state) intersect {X_RUN} && binsof (cp_k) intersect {1'b0});
    }
  endgroup
endmodule
