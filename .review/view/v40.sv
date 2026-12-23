module ip40 (input clk, rst_n,
  input  [0:0] i_requester_channel_00_payload_data,
  input  [1:0] i_requester_channel_01_payload_data,
  input  [2:0] i_requester_channel_02_payload_data,
  input  [3:0] i_requester_channel_03_payload_data,
  input  [4:0] i_requester_channel_04_payload_data,
  input  [5:0] i_requester_channel_05_payload_data,
  input  [6:0] i_requester_channel_06_payload_data,
  input  [7:0] i_requester_channel_07_payload_data,
  input  [8:0] i_requester_channel_08_payload_data,
  input  [0:0] i_requester_channel_09_payload_data,
  input  [1:0] i_requester_channel_10_payload_data,
  input  [2:0] i_requester_channel_11_payload_data,
  input  [3:0] i_requester_channel_12_payload_data,
  input  [4:0] i_requester_channel_13_payload_data,
  input  [5:0] i_requester_channel_14_payload_data,
  input  [6:0] i_requester_channel_15_payload_data,
  input  [7:0] i_requester_channel_16_payload_data,
  input  [8:0] i_requester_channel_17_payload_data,
  input  [0:0] i_requester_channel_18_payload_data,
  input  [1:0] i_requester_channel_19_payload_data,
  output [0:0] o_completer_channel_00_payload_data,
  output [1:0] o_completer_channel_01_payload_data,
  output [2:0] o_completer_channel_02_payload_data,
  output [3:0] o_completer_channel_03_payload_data,
  output [4:0] o_completer_channel_04_payload_data,
  output [5:0] o_completer_channel_05_payload_data,
  output [6:0] o_completer_channel_06_payload_data,
  output [7:0] o_completer_channel_07_payload_data,
  output [8:0] o_completer_channel_08_payload_data,
  output [0:0] o_completer_channel_09_payload_data,
  output [1:0] o_completer_channel_10_payload_data,
  output [2:0] o_completer_channel_11_payload_data,
  output [3:0] o_completer_channel_12_payload_data,
  output [4:0] o_completer_channel_13_payload_data,
  output [5:0] o_completer_channel_14_payload_data,
  output [6:0] o_completer_channel_15_payload_data,
  output [7:0] o_completer_channel_16_payload_data,
  output [8:0] o_completer_channel_17_payload_data,
  output [0:0] o_completer_channel_18_payload_data,
  output [1:0] o_completer_channel_19_payload_data);
 reg r; always @(posedge clk or negedge rst_n) if (!rst_n) r <= 0; else r <= 1;
endmodule
module top40 (input clk, rst_n, input [8:0] a, output [8:0] y);
  wire [0:0] first_stage_to_second_stage_payload_00, second_stage_to_first_stage_credit_00;
  wire [1:0] first_stage_to_second_stage_payload_01, second_stage_to_first_stage_credit_01;
  wire [2:0] first_stage_to_second_stage_payload_02, second_stage_to_first_stage_credit_02;
  wire [3:0] first_stage_to_second_stage_payload_03, second_stage_to_first_stage_credit_03;
  wire [4:0] first_stage_to_second_stage_payload_04, second_stage_to_first_stage_credit_04;
  wire [5:0] first_stage_to_second_stage_payload_05, second_stage_to_first_stage_credit_05;
  wire [6:0] first_stage_to_second_stage_payload_06, second_stage_to_first_stage_credit_06;
  wire [7:0] first_stage_to_second_stage_payload_07, second_stage_to_first_stage_credit_07;
  wire [8:0] first_stage_to_second_stage_payload_08, second_stage_to_first_stage_credit_08;
  wire [0:0] first_stage_to_second_stage_payload_09, second_stage_to_first_stage_credit_09;
  wire [1:0] first_stage_to_second_stage_payload_10, second_stage_to_first_stage_credit_10;
  wire [2:0] first_stage_to_second_stage_payload_11, second_stage_to_first_stage_credit_11;
  wire [3:0] first_stage_to_second_stage_payload_12, second_stage_to_first_stage_credit_12;
  wire [4:0] first_stage_to_second_stage_payload_13, second_stage_to_first_stage_credit_13;
  wire [5:0] first_stage_to_second_stage_payload_14, second_stage_to_first_stage_credit_14;
  wire [6:0] first_stage_to_second_stage_payload_15, second_stage_to_first_stage_credit_15;
  wire [7:0] first_stage_to_second_stage_payload_16, second_stage_to_first_stage_credit_16;
  wire [8:0] first_stage_to_second_stage_payload_17, second_stage_to_first_stage_credit_17;
  wire [0:0] first_stage_to_second_stage_payload_18, second_stage_to_first_stage_credit_18;
  wire [1:0] first_stage_to_second_stage_payload_19, second_stage_to_first_stage_credit_19;
  ip40 u_stage_0 (.clk, .rst_n,
    .i_requester_channel_00_payload_data(second_stage_to_first_stage_credit_00),
    .i_requester_channel_01_payload_data(second_stage_to_first_stage_credit_01),
    .i_requester_channel_02_payload_data(second_stage_to_first_stage_credit_02),
    .i_requester_channel_03_payload_data(second_stage_to_first_stage_credit_03),
    .i_requester_channel_04_payload_data(second_stage_to_first_stage_credit_04),
    .i_requester_channel_05_payload_data(second_stage_to_first_stage_credit_05),
    .i_requester_channel_06_payload_data(second_stage_to_first_stage_credit_06),
    .i_requester_channel_07_payload_data(second_stage_to_first_stage_credit_07),
    .i_requester_channel_08_payload_data(second_stage_to_first_stage_credit_08),
    .i_requester_channel_09_payload_data(second_stage_to_first_stage_credit_09),
    .i_requester_channel_10_payload_data(second_stage_to_first_stage_credit_10),
    .i_requester_channel_11_payload_data(second_stage_to_first_stage_credit_11),
    .i_requester_channel_12_payload_data(second_stage_to_first_stage_credit_12),
    .i_requester_channel_13_payload_data(second_stage_to_first_stage_credit_13),
    .i_requester_channel_14_payload_data(second_stage_to_first_stage_credit_14),
    .i_requester_channel_15_payload_data(second_stage_to_first_stage_credit_15),
    .i_requester_channel_16_payload_data(second_stage_to_first_stage_credit_16),
    .i_requester_channel_17_payload_data(second_stage_to_first_stage_credit_17),
    .i_requester_channel_18_payload_data(second_stage_to_first_stage_credit_18),
    .i_requester_channel_19_payload_data(second_stage_to_first_stage_credit_19),
    .o_completer_channel_00_payload_data(first_stage_to_second_stage_payload_00),
    .o_completer_channel_01_payload_data(first_stage_to_second_stage_payload_01),
    .o_completer_channel_02_payload_data(first_stage_to_second_stage_payload_02),
    .o_completer_channel_03_payload_data(first_stage_to_second_stage_payload_03),
    .o_completer_channel_04_payload_data(first_stage_to_second_stage_payload_04),
    .o_completer_channel_05_payload_data(first_stage_to_second_stage_payload_05),
    .o_completer_channel_06_payload_data(first_stage_to_second_stage_payload_06),
    .o_completer_channel_07_payload_data(first_stage_to_second_stage_payload_07),
    .o_completer_channel_08_payload_data(first_stage_to_second_stage_payload_08),
    .o_completer_channel_09_payload_data(first_stage_to_second_stage_payload_09),
    .o_completer_channel_10_payload_data(first_stage_to_second_stage_payload_10),
    .o_completer_channel_11_payload_data(first_stage_to_second_stage_payload_11),
    .o_completer_channel_12_payload_data(first_stage_to_second_stage_payload_12),
    .o_completer_channel_13_payload_data(first_stage_to_second_stage_payload_13),
    .o_completer_channel_14_payload_data(first_stage_to_second_stage_payload_14),
    .o_completer_channel_15_payload_data(first_stage_to_second_stage_payload_15),
    .o_completer_channel_16_payload_data(first_stage_to_second_stage_payload_16),
    .o_completer_channel_17_payload_data(first_stage_to_second_stage_payload_17),
    .o_completer_channel_18_payload_data(first_stage_to_second_stage_payload_18),
    .o_completer_channel_19_payload_data(first_stage_to_second_stage_payload_19));
  ip40 u_stage_1 (.clk, .rst_n,
    .i_requester_channel_00_payload_data(first_stage_to_second_stage_payload_00),
    .i_requester_channel_01_payload_data(first_stage_to_second_stage_payload_01),
    .i_requester_channel_02_payload_data(first_stage_to_second_stage_payload_02),
    .i_requester_channel_03_payload_data(first_stage_to_second_stage_payload_03),
    .i_requester_channel_04_payload_data(first_stage_to_second_stage_payload_04),
    .i_requester_channel_05_payload_data(first_stage_to_second_stage_payload_05),
    .i_requester_channel_06_payload_data(first_stage_to_second_stage_payload_06),
    .i_requester_channel_07_payload_data(first_stage_to_second_stage_payload_07),
    .i_requester_channel_08_payload_data(first_stage_to_second_stage_payload_08),
    .i_requester_channel_09_payload_data(first_stage_to_second_stage_payload_09),
    .i_requester_channel_10_payload_data(first_stage_to_second_stage_payload_10),
    .i_requester_channel_11_payload_data(first_stage_to_second_stage_payload_11),
    .i_requester_channel_12_payload_data(first_stage_to_second_stage_payload_12),
    .i_requester_channel_13_payload_data(first_stage_to_second_stage_payload_13),
    .i_requester_channel_14_payload_data(first_stage_to_second_stage_payload_14),
    .i_requester_channel_15_payload_data(first_stage_to_second_stage_payload_15),
    .i_requester_channel_16_payload_data(first_stage_to_second_stage_payload_16),
    .i_requester_channel_17_payload_data(first_stage_to_second_stage_payload_17),
    .i_requester_channel_18_payload_data(first_stage_to_second_stage_payload_18),
    .i_requester_channel_19_payload_data(first_stage_to_second_stage_payload_19),
    .o_completer_channel_00_payload_data(second_stage_to_first_stage_credit_00),
    .o_completer_channel_01_payload_data(second_stage_to_first_stage_credit_01),
    .o_completer_channel_02_payload_data(second_stage_to_first_stage_credit_02),
    .o_completer_channel_03_payload_data(second_stage_to_first_stage_credit_03),
    .o_completer_channel_04_payload_data(second_stage_to_first_stage_credit_04),
    .o_completer_channel_05_payload_data(second_stage_to_first_stage_credit_05),
    .o_completer_channel_06_payload_data(second_stage_to_first_stage_credit_06),
    .o_completer_channel_07_payload_data(second_stage_to_first_stage_credit_07),
    .o_completer_channel_08_payload_data(second_stage_to_first_stage_credit_08),
    .o_completer_channel_09_payload_data(second_stage_to_first_stage_credit_09),
    .o_completer_channel_10_payload_data(second_stage_to_first_stage_credit_10),
    .o_completer_channel_11_payload_data(second_stage_to_first_stage_credit_11),
    .o_completer_channel_12_payload_data(second_stage_to_first_stage_credit_12),
    .o_completer_channel_13_payload_data(second_stage_to_first_stage_credit_13),
    .o_completer_channel_14_payload_data(second_stage_to_first_stage_credit_14),
    .o_completer_channel_15_payload_data(second_stage_to_first_stage_credit_15),
    .o_completer_channel_16_payload_data(second_stage_to_first_stage_credit_16),
    .o_completer_channel_17_payload_data(second_stage_to_first_stage_credit_17),
    .o_completer_channel_18_payload_data(second_stage_to_first_stage_credit_18),
    .o_completer_channel_19_payload_data(second_stage_to_first_stage_credit_19));
endmodule
module cell1 (input clk, input [31:0] d, input vld, output [31:0] q, output rdy); reg [31:0] r; always @(posedge clk) if (vld) r <= d; assign q = r; assign rdy = 1; endmodule
module top30 (input clk, input [31:0] din, input start, output [31:0] dout, output done);
  wire stall;
  wire [31:0] d0; wire v0; cell1 u_pipe_00 (.clk, .d(din), .vld(start), .q(d0), .rdy(v0));
  wire [31:0] d1; wire v1; cell1 u_pipe_01 (.clk, .d(d0 ^ d0), .vld(v0 & ~stall), .q(d1), .rdy(v1));
  wire [31:0] d2; wire v2; cell1 u_pipe_02 (.clk, .d(d1 ^ d0), .vld(v1 & ~stall), .q(d2), .rdy(v2));
  wire [31:0] d3; wire v3; cell1 u_pipe_03 (.clk, .d(d2 ^ d0), .vld(v2 & ~stall), .q(d3), .rdy(v3));
  wire [31:0] d4; wire v4; cell1 u_pipe_04 (.clk, .d(d3 ^ d0), .vld(v3 & ~stall), .q(d4), .rdy(v4));
  wire [31:0] d5; wire v5; cell1 u_pipe_05 (.clk, .d(d4 ^ d0), .vld(v4 & ~stall), .q(d5), .rdy(v5));
  wire [31:0] d6; wire v6; cell1 u_pipe_06 (.clk, .d(d5 ^ d0), .vld(v5 & ~stall), .q(d6), .rdy(v6));
  wire [31:0] d7; wire v7; cell1 u_pipe_07 (.clk, .d(d6 ^ d0), .vld(v6 & ~stall), .q(d7), .rdy(v7));
  wire [31:0] d8; wire v8; cell1 u_pipe_08 (.clk, .d(d7 ^ d1), .vld(v7 & ~stall), .q(d8), .rdy(v8));
  wire [31:0] d9; wire v9; cell1 u_pipe_09 (.clk, .d(d8 ^ d2), .vld(v8 & ~stall), .q(d9), .rdy(v9));
  wire [31:0] d10; wire v10; cell1 u_pipe_10 (.clk, .d(d9 ^ d3), .vld(v9 & ~stall), .q(d10), .rdy(v10));
  wire [31:0] d11; wire v11; cell1 u_pipe_11 (.clk, .d(d10 ^ d4), .vld(v10 & ~stall), .q(d11), .rdy(v11));
  wire [31:0] d12; wire v12; cell1 u_pipe_12 (.clk, .d(d11 ^ d5), .vld(v11 & ~stall), .q(d12), .rdy(v12));
  wire [31:0] d13; wire v13; cell1 u_pipe_13 (.clk, .d(d12 ^ d6), .vld(v12 & ~stall), .q(d13), .rdy(v13));
  wire [31:0] d14; wire v14; cell1 u_pipe_14 (.clk, .d(d13 ^ d7), .vld(v13 & ~stall), .q(d14), .rdy(v14));
  wire [31:0] d15; wire v15; cell1 u_pipe_15 (.clk, .d(d14 ^ d8), .vld(v14 & ~stall), .q(d15), .rdy(v15));
  wire [31:0] d16; wire v16; cell1 u_pipe_16 (.clk, .d(d15 ^ d9), .vld(v15 & ~stall), .q(d16), .rdy(v16));
  wire [31:0] d17; wire v17; cell1 u_pipe_17 (.clk, .d(d16 ^ d10), .vld(v16 & ~stall), .q(d17), .rdy(v17));
  wire [31:0] d18; wire v18; cell1 u_pipe_18 (.clk, .d(d17 ^ d11), .vld(v17 & ~stall), .q(d18), .rdy(v18));
  wire [31:0] d19; wire v19; cell1 u_pipe_19 (.clk, .d(d18 ^ d12), .vld(v18 & ~stall), .q(d19), .rdy(v19));
  wire [31:0] d20; wire v20; cell1 u_pipe_20 (.clk, .d(d19 ^ d13), .vld(v19 & ~stall), .q(d20), .rdy(v20));
  wire [31:0] d21; wire v21; cell1 u_pipe_21 (.clk, .d(d20 ^ d14), .vld(v20 & ~stall), .q(d21), .rdy(v21));
  wire [31:0] d22; wire v22; cell1 u_pipe_22 (.clk, .d(d21 ^ d15), .vld(v21 & ~stall), .q(d22), .rdy(v22));
  wire [31:0] d23; wire v23; cell1 u_pipe_23 (.clk, .d(d22 ^ d16), .vld(v22 & ~stall), .q(d23), .rdy(v23));
  wire [31:0] d24; wire v24; cell1 u_pipe_24 (.clk, .d(d23 ^ d17), .vld(v23 & ~stall), .q(d24), .rdy(v24));
  wire [31:0] d25; wire v25; cell1 u_pipe_25 (.clk, .d(d24 ^ d18), .vld(v24 & ~stall), .q(d25), .rdy(v25));
  wire [31:0] d26; wire v26; cell1 u_pipe_26 (.clk, .d(d25 ^ d19), .vld(v25 & ~stall), .q(d26), .rdy(v26));
  wire [31:0] d27; wire v27; cell1 u_pipe_27 (.clk, .d(d26 ^ d20), .vld(v26 & ~stall), .q(d27), .rdy(v27));
  wire [31:0] d28; wire v28; cell1 u_pipe_28 (.clk, .d(d27 ^ d21), .vld(v27 & ~stall), .q(d28), .rdy(v28));
  wire [31:0] d29; wire v29; cell1 u_pipe_29 (.clk, .d(d28 ^ d22), .vld(v28 & ~stall), .q(d29), .rdy(v29));
  assign dout = d29; assign done = v29; assign stall = d3[0] | d17[1];
endmodule
