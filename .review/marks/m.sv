// ---- edges that are not a clock / not a reset
module aload (input clk, load, d, e, output reg q); always @(posedge clk or posedge load) if (load) q <= d; else q <= e; endmodule
module twoclk (input clk_a, clk_b, d, e, output reg q); always @(posedge clk_a or posedge clk_b) if (clk_b) q <= d; else q <= e; endmodule
module wrongpol (input clk, rst, d, output reg q); always @(posedge clk or negedge rst) if (rst) q <= 0; else q <= d; endmodule
module setrst (input clk, rst_n, set_n, d, output reg q); always @(posedge clk or negedge rst_n or negedge set_n) if (!rst_n) q <= 0; else if (!set_n) q <= 1; else q <= d; endmodule
module oneboth (input clk, rst_n, en, d, output reg q); always @(posedge clk or negedge rst_n) if (!rst_n || en) q <= 0; else q <= d; endmodule
module noif (input clk, rst, d, output reg q); always @(posedge clk or posedge rst) q <= rst ? 1'b0 : d; endmodule
module strobe (input clk, start, output reg seen); always @(posedge start) seen <= 1; endmodule
module tb; reg clk; wire q; initial clk = 0; always #5 clk = ~clk; initial begin @(posedge clk); $finish; end strobe u (.clk(clk), .start(clk), .seen(q)); endmodule
module cntclk (input clk, output reg [3:0] c, output reg slow); always @(posedge clk) c <= c + 1; always @(posedge c[3]) slow <= ~slow; endmodule
module latch_gate (input clk, en, output gclk); reg l; always @(clk or en) if (!clk) l = en; assign gclk = clk & l; endmodule
module wait_edge (input clk, d, output reg q); always begin @(posedge clk); q = d; end endmodule
module syncrst (input clk, rst, d, output reg q); always @(posedge clk) if (rst) q <= 0; else q <= d; endmodule
module clkmux (input a, b, s, d, output reg q); wire c = s ? a : b; always @(posedge c) q <= d; endmodule
module outclk (output reg co, input d, output reg q); always #1 co = ~co; always @(posedge co) q <= d; endmodule
// ---- chains
module src (input clk_a, clk_b, d, output reg s2); reg r, s1; always @(posedge clk_a) r <= d; always @(posedge clk_b) begin s1 <= r; s2 <= s1; end endmodule
module bus_src (input clk_a, clk_b, input [31:0] d, output reg [31:0] s2); reg [31:0] r, s1; always @(posedge clk_a) r <= d; always @(posedge clk_b) begin s1 <= r; s2 <= s1; end endmodule
module mixed_src (input clk_a, clk_b, d, e, output reg s2); reg r, s1; wire w; always @(posedge clk_a) r <= d; assign w = r & e; always @(posedge clk_b) begin s1 <= w; s2 <= s1; end endmodule
module part_src (input clk_a, clk_b, d, e, output reg s2); reg [1:0] r; reg s1; always @(posedge clk_a) r[0] <= d; always @(posedge clk_b) r[1] <= e; always @(posedge clk_b) begin s1 <= r; s2 <= s1; end endmodule
module enchain (input clk_a, clk_b, d, en, output reg s2); reg r, s1; always @(posedge clk_a) r <= d; always @(posedge clk_b) if (en) begin s1 <= r; s2 <= s1; end endmodule
module fb (input clk_a, clk_b, d, output reg s2); reg r, s1; always @(posedge clk_a) r <= d; always @(posedge clk_b) begin s1 <= r; s2 <= s1; if (s2) s1 <= 0; end endmodule
module tap (input clk_a, clk_b, d, output reg s2, output leak); reg r, s1; always @(posedge clk_a) r <= d; always @(posedge clk_b) begin s1 <= r; s2 <= s1; end assign leak = s1; endmodule
module blk (input clk_a, clk_b, d, output reg s2); reg r, s1; always @(posedge clk_a) r <= d; always @(posedge clk_b) begin s1 = r; s2 = s1; end endmodule
module blkrev (input clk_a, clk_b, d, output reg s2); reg r, s1; always @(posedge clk_a) r <= d; always @(posedge clk_b) begin s2 = s1; s1 = r; end endmodule
module twoedge (input clk, d, output reg s2); reg r, s1; always @(posedge clk) r <= d; always @(negedge clk) begin s1 <= r; s2 <= s1; end endmodule
module halfsync (input clk_a, clk_b, d, output reg s2); reg r, s1; always @(posedge clk_a) r <= d; always @(posedge clk_b) s1 <= r; always @(negedge clk_b) s2 <= s1; endmodule
module gen2 #(parameter A = 1) (input clk_a, clk_b, d, output reg s2); reg r; reg s1; always @(posedge clk_a) r <= d; if (A) begin always @(posedge clk_b) s1 <= r; end else begin always @(posedge clk_a) s1 <= r; end always @(posedge clk_b) s2 <= s1; endmodule
module gen_byp #(parameter SYNC = 0) (input clk_a, clk_b, d, output y); reg r, s1, s2; always @(posedge clk_a) r <= d; always @(posedge clk_b) begin s1 <= r; s2 <= s1; end assign y = SYNC ? s2 : r; endmodule
module dly (input clk, d, output reg s2); reg s1; always @(posedge clk) begin s1 <= d; s2 <= s1; end endmodule
module dly_en (input clk, en, d, output reg s2); reg s1; always @(posedge clk) if (en) begin s1 <= d; s2 <= s1; end endmodule
module pipe_top (input clk_a, clk_b, d, output q, q2, q3); reg r; always @(posedge clk_a) r <= d; dly u_same (.clk(clk_a), .d(r), .s2(q)); dly u_sync (.clk(clk_b), .d(r), .s2(q2)); dly_en u_en (.clk(clk_b), .en(d), .d(r), .s2(q3)); endmodule
module inv_top (input clk, d, output q); reg r; always @(posedge clk) r <= d; wire clk_n = ~clk; dly u (.clk(clk_n), .d(r), .s2(q)); endmodule
module inv_pin (input clk, d, output q); reg r; always @(posedge clk) r <= d; dly u (.clk(~clk), .d(r), .s2(q)); endmodule
module gated_top (input clk, en, d, output q); reg r; wire g; assign g = clk & en; always @(posedge clk) r <= d; dly u (.clk(g), .d(r), .s2(q)); endmodule
module bussel (input [1:0] ck, input d, output reg s2); reg r, s1; always @(posedge ck[0]) r <= d; always @(posedge ck[0]) begin s1 <= r; s2 <= s1; end endmodule
module bussel2 (input [1:0] ck, input d, output reg s2); reg r, s1; always @(posedge ck[0]) r <= d; always @(posedge ck[1]) begin s1 <= r; s2 <= s1; end endmodule
module pipeline (input clk_core, clk_core2x, input [31:0] a, output reg [31:0] y); reg [31:0] op, st1; always @(posedge clk_core) op <= a; always @(posedge clk_core2x) st1 <= op; always @(posedge clk_core2x) y <= st1; endmodule
// ---- FIFOs
module fifo_ok (input clk, wr, rd, input [7:0] d, output [7:0] q, output full, empty); reg [7:0] m [0:7]; reg [3:0] w, r; always @(posedge clk) begin if (wr & !full) begin m[w[2:0]] <= d; w <= w + 1; end if (rd & !empty) r <= r + 1; end assign q = m[r[2:0]]; assign empty = w == r; assign full = w[3] != r[3] && w[2:0] == r[2:0]; endmodule
module lifo (input clk, push, pop, input [7:0] d, output reg [7:0] q, output empty); reg [7:0] m [0:15]; reg [3:0] sp; always @(posedge clk) if (push) begin m[sp] <= d; sp <= sp + 1; end else if (pop) begin q <= m[sp-1]; sp <= sp - 1; end assign empty = sp == 0; endmodule
module dline (input clk, en, input [7:0] d, output reg [7:0] q); reg [7:0] m [0:15]; reg [3:0] w, r; initial begin w = 5; r = 0; end always @(posedge clk) if (en) begin m[w] <= d; q <= m[r]; w <= w + 1; r <= r + 1; end endmodule
module hist (input clk, v, rdout, input [7:0] px, output reg [15:0] q, output done); reg [15:0] m [0:255]; reg [7:0] w, r; always @(posedge clk) begin if (v) begin m[w] <= m[w] + px; w <= w + 1; end if (rdout) begin q <= m[r]; r <= r + 1; end end assign done = r == 255; endmodule
module framebuf (input clk, vin, vout, input [7:0] d, output reg [7:0] q, output tear); reg [7:0] m [0:1023]; reg [9:0] wp, rp; always @(posedge clk) begin if (vin) begin m[wp] <= d; wp <= wp + 1; end if (vout) begin q <= m[rp]; rp <= rp + 1; end end assign tear = wp == rp; endmodule
module pingpong (input clk, wv, rv, input [7:0] d, output reg [7:0] q, output reg [4:0] left); reg [7:0] m [0:31]; reg [4:0] a, b; always @(posedge clk) begin if (wv) begin m[a] <= d; a <= a + 1; end if (rv) begin q <= m[b]; b <= b + 1; end left <= a - b; end endmodule
module rob (input clk, alloc, wb, ret, input [3:0] tag, input [7:0] d, output [7:0] q, output full); reg [7:0] m [0:15]; reg [3:0] h, t; always @(posedge clk) begin if (alloc) t <= t + 1; if (wb) m[tag] <= d; if (ret) h <= h + 1; end assign q = m[h]; assign full = t + 1 == h; endmodule
module two_mem (input clk, a, b, input [7:0] d, output [7:0] q, output eq); reg [7:0] m [0:15]; reg [3:0] w, r; always @(posedge clk) begin if (a) begin m[w] <= d; w <= w + 1; end if (b) r <= r + 1; end assign q = m[4'd3]; assign eq = w == r; endmodule
module bist (input clk, go, chk, input [7:0] pat, output reg err, output same); reg [7:0] m [0:63]; reg [5:0] wa, ra; always @(posedge clk) begin if (go) begin m[wa] <= pat; wa <= wa + 1; end if (chk) begin err <= m[ra] != pat; ra <= ra + 1; end end assign same = (wa > ra); endmodule
