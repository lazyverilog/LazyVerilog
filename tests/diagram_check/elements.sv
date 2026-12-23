// Elements of arrays that logic uses by name: lazyverilog-diagram-check must
// find the picture of each module equal to the design.
interface bus_if (input logic clk);
  logic [7:0] d;
  logic v;
  modport m (output d, v, input clk);
  modport s (input d, v, clk);
endinterface

module drv (bus_if.m b, input go);
  assign b.d = {8{go}};
  assign b.v = go;
endmodule

module gate (input clk, input a, output y);
  assign y = a & clk;
endmodule

module interface_member (input clk, input go, output t);
  bus_if arr [2] (.clk(clk));
  drv d (.b(arr[0].m), .go(go));
  assign t = arr[0].v;
  always_comb arr[1].v = arr[0].v;
endmodule

module instance_member (input clk, input [1:0] a, output o0, output o1);
  wire [1:0] y;
  gate u [2] (.clk(clk), .a(a), .y(y));
  assign o0 = u[0].y;
  assign o1 = u[1].y;
endmodule

module in_a_loop (input clk, input [1:0] a, output [1:0] o);
  for (genvar i = 0; i < 2; i++) begin : g
    wire [1:0] y;
    gate u [2] (.clk(clk), .a(a), .y(y));
    assign o[i] = u[1].y;
  end
endmodule
