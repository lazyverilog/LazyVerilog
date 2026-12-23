// concat, part select, constants, open
module w1 (input clk, input [7:0] a, output [7:0] y, output z, output [3:0] w);
  wire [7:0] n, m; wire c; wire [1:0] sel;
  sub u0 (.ck(clk), .d({a[3:0], 4'h5}), .q({n[3:0], m[7:4]}));
  sub u1 (clk, n, m);
  sub u2 (.ck(1'b0), .d(8'hff), .q());
  sub u3 (.ck(clk), .d(), .q(y));
  bit1 u4 (.a(n[sel]), .y(z));
  bit1 u5 (.a(sel == 2'd1), .y(sel[0]));
  sub u6 (.ck(clk), .d(a[sel +: 2] | {8{c}}), .q({w, n[7:4]}));
  nonansi u7 (.a(clk), .b(c), .ext(n[3:0]), .y(c));
  cat u8 (.bus(n), .o(sel[1]));
endmodule
