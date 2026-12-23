module w7 (input clk, input [7:0] a, output [7:0] y);
  wire [7:0] n, k;
  sub u1 (.ck(clk), .d(a), .q(n));
  sub u2 (.ck(clk), .d(
  sub u3 (.ck(clk), .d(n), .q(k));
  assign y = k;
endmodule
module w7b (input clk, input [7:0] a, output [7:0] y);
  wire [7:0] n
  sub u1 (.ck(clk), .d(a), .q(n));
  always @(posedge clk begin y <= n; end
  sub u3 (.ck(clk) .d(n), .q(y));
endmodule
module w7c (input clk, input [7:0] a, output [7:0] y);
  sub u1 (.ck(clk), .d(a), .q(y));
  if (a) begin
endmodule
