module sub (input ck, input [7:0] d, output [7:0] q); assign q = d; endmodule
module bit1 (input a, output y); assign y = ~a; endmodule
module nonansi (a, b, .ext(inner), y); input a, b; input [3:0] inner; output y; reg y; always @* y = a & b & |inner; endmodule
module cat (.bus({hi, lo}), o); input [3:0] hi, lo; output o; assign o = ^{hi,lo}; endmodule
interface bus_if (input logic clk); logic [7:0] data; logic v; modport m (output data, v, input clk); modport s (input data, v, clk); endinterface
module drv (bus_if.m b, input go); assign b.v = go; endmodule
module mon (bus_if.s b, output logic seen); always_ff @(posedge b.clk) seen <= b.v; endmodule
module par #(parameter W = 4, type T = logic [W-1:0]) (input T i, output T o); assign o = i; endmodule
