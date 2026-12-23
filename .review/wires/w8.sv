// procedural: functions, blocking, streaming, struct members, latches, initial, tasks
package pk; typedef struct packed {logic [3:0] a, b;} s_t; localparam K = 3; logic glob; function automatic logic f(input logic x); return x; endfunction endpackage
module w8 import pk::*; (input clk, rst_n, input s_t i, output s_t o, output logic l, t1, output logic [7:0] st, output logic g);
  s_t r; logic e;
  function logic peek(input logic z); return z & e; endfunction
  task set(output logic q, input logic v); q = v & r.a[0]; endtask
  always_ff @(posedge clk or negedge rst_n) if (!rst_n) r <= '0; else begin r.a <= i.b; r.b <= i.a + K; end
  always_comb begin o = r; e = f(i.a[1]); end
  always_latch if (e) l = peek(i.b[0]);
  always @* set(t1, i.a[0]);
  assign {<<{st}} = {i};
  assign g = glob;
  initial $monitor("%d", r);
endmodule
module alias1 (input a, output y, z); wire w; assign w = a; assign y = w; assign z = w; endmodule
module alias2 (output y, z, input a); wire w; bit1 u (.a(a), .y(w)); assign y = w; assign z = w; endmodule
module widths (input [7:0] a, input [0:7] r, output [7:0] y, output [7:0] s); assign y = a; assign s = r; endmodule
