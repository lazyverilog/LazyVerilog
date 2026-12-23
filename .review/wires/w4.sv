`define SUB(n, i, o) sub u_``n (.ck(clk), .d(i), .q(o));
`define EN
module w4 (input clk, input [7:0] a,
`ifdef EN
  input en,
`else
  input dis,
`endif
  output [7:0] y);
  wire [7:0] s, t;
  `SUB(one, a, s)
  `SUB(two, s, t)
`ifdef EN
  assign y = en ? t : 8'h0;
`else
  assign y = dis ? 8'h0 : t;
`endif
`ifndef EN
  sub u_gone (.ck(clk), .d(a), .q(y));
`endif
endmodule
