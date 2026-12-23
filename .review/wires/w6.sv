module w6 (input clk,
  input [7:0] a, // x
  output [7:0] y);
  wire [7:0] n;
  sub u1 (.ck(clk),
    .d(a), .q(n));
  sub u2 (.ck(clk), .d(n), .q(y)
  );
endmodule
