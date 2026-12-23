// multi driver, tri, inout, hierarchical, force, defparam, undriven, unread
module pad (inout p, input oe, input o, output i); assign p = oe ? o : 1'bz; assign i = p; endmodule
module w5 (inout [1:0] io, input oe, a, output i0, i1, nodrv, output reg r, output [7:0] h);
  pad p0 (io[0], oe, a, i0);
  pad p1 (.p(io[1]), .oe(oe), .o(undecl), .i(i1));
  wire unread, undriven, multi;
  assign unread = a;
  assign multi = a; assign multi = oe;
  sub u_h (.ck(a), .d({8{undriven}}), .q());
  assign h = u_h.d;
  always @(multi) r = multi;
  bit1 u_z (.a(undecl), .y());
  bit1 u_w (.a(a), .y(unread2));
  bit1 u_1 (.a(a), .y(multi), .nope(oe));
endmodule
module top_none; endmodule
module w5b (input a, output b); assign b = a; endmodule
module w5c (input [3:0] a, output [7:0] b, c, output d); assign b = a; assign c = b; assign d = c; endmodule
