// unnamed generate blocks with the same local names
module w2 #(parameter P = 1, N = 4) (input clk, input [7:0] a, output [7:0] y, output [N-1:0] g);
  if (P) begin wire [7:0] n; sub u_a (.ck(clk), .d(a), .q(n)); sub u_b (.ck(clk), .d(n), .q(y)); end
  else   begin wire [7:0] n; sub u_a (.ck(clk), .d(n), .q(y)); sub u_c (.ck(clk), .d(a), .q(n)); end
  genvar i;
  for (i = 0; i < N; i = i + 1) begin : lane
    wire t;
    bit1 u_x (.a(a[i]), .y(t));
    bit1 u_y (.a(t), .y(g[i]));
  end
  wire [N:0] ch; assign ch[0] = a[0];
  for (genvar j = 0; j < N; j++) begin : st  bit1 u_s (.a(ch[j]), .y(ch[j+1])); end
  wire q; assign q = lane[2].t;
  bit1 u_top (.a(q), .y());
endmodule
