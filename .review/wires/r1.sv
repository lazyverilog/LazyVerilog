// two interfaces of an array, each its own wire
module r1 (input logic clk, go0, go1, output logic s0, s1);
  bus_if arr [2] (.clk(clk));
  drv d0 (.b(arr[0]), .go(go0));
  drv d1 (.b(arr[1]), .go(go1));
  mon m0 (.b(arr[0]), .seen(s0));
  mon m1 (.b(arr[1]), .seen(s1));
endmodule
module r1b (bus_if.s in [2], input clk, output logic a, b); mon m0 (.b(in[0]), .seen(a)); mon m1 (.b(in[1]), .seen(b)); endmodule
module r1c (input clk, input [7:0] a, output [7:0] y); wire [7:0] n [0:1]; sub u0 (.ck(clk), .d(a), .q(n[0])); sub u1 (.ck(clk), .d(n[1]), .q(y)); endmodule
module r1d (input clk, input [7:0] a, output [7:0] y); wire [15:0] n; sub u0 (.ck(clk), .d(a), .q(n[7:0])); sub u1 (.ck(clk), .d(n[15:8]), .q(y)); endmodule
module neg (input ck, d, output reg q); always @(negedge ck) q <= d; endmodule
module pos (input ck, d, output reg q); always @(posedge ck) q <= d; endmodule
module r1e (input clk, a, output x, y, z); pos p1 (.ck(clk), .d(a), .q(x)); pos p2 (.ck(clk), .d(x), .q(y)); neg n1 (.ck(clk), .d(y), .q(z)); endmodule
module kid (input ck, input [7:0] d, output [7:0] q, output busy); fifo_ok f (.clk(ck), .wr(1'b1), .rd(1'b1), .d(d), .q(q), .full(busy), .empty()); endmodule
module fifo_ok (input clk, wr, rd, input [7:0] d, output [7:0] q, output full, empty); reg [7:0] m [0:7]; reg [3:0] w, r; always @(posedge clk) begin if (wr & !full) begin m[w[2:0]] <= d; w <= w + 1; end if (rd & !empty) r <= r + 1; end assign q = m[r[2:0]]; assign empty = w == r; assign full = w[3] != r[3] && w[2:0] == r[2:0]; endmodule
module uart (input clk, rx, wr, rd, input [7:0] d, output reg tx, output [7:0] q, output irq); reg [7:0] m [0:7]; reg [3:0] w, r; reg [7:0] baud, sh; reg [3:0] st; always @(posedge clk) begin baud <= baud + 1; if (baud == 0) begin sh <= {rx, sh[7:1]}; st <= st + 1; tx <= sh[0]; end if (wr) begin m[w[2:0]] <= d; w <= w + 1; end if (rd) r <= r + 1; end assign q = m[r[2:0]]; assign irq = w == r; endmodule
module soc (input clk, rx, wr, rd, input [7:0] d, output tx, output [7:0] q, output irq); uart u_uart (.*); endmodule
