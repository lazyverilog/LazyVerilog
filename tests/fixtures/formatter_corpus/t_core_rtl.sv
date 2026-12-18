// Processor-core RTL in the style of ibex, cva6 and cv32e40p: the syntax
// shapes [syntax-coverage] found most often there and nowhere else in the
// corpus.  Written for this corpus; no line is copied from those projects.
package t_core_pkg;
  parameter int unsigned XLEN = 32;
  parameter FLEN = 32;
  localparam int unsigned NrRegs = 2 ** 5;
  typedef enum logic [2:0] {ALU_ADD, ALU_SUB, ALU_XOR, ALU_SLT} alu_op_e;
  typedef enum logic [1:0] {PRIV_U = 2'b00, PRIV_S = 2'b01, PRIV_M = 2'b11} priv_e;
  typedef struct packed {
    logic        valid;
    priv_e       mpp;
    logic [31:0] cause;
  } excp_t;
  typedef struct packed {
    int unsigned XLEN;
    bit          RVF;
    int unsigned VLEN;
  } cfg_t;
  localparam cfg_t DefaultCfg = '{XLEN: 64, RVF: 1'b1, VLEN: 39};
  typedef logic [63:0] xlen_t;
  function automatic logic [31:0] sext12(input logic [11:0] imm);
    return {{20{imm[11]}}, imm};
  endfunction
endpackage

module t_core_alu import t_core_pkg::*; #(
  parameter cfg_t Cfg = DefaultCfg,
  parameter int   NrLanes = 4
) (
  input  logic    clk_i,
  input  logic    rst_ni,
  input  alu_op_e op_i,
  input  xlen_t   a_i,
  input  xlen_t   b_i,
  input  excp_t   ex_i,
  output xlen_t   result_o,
  output logic    less_o,
  // The widest type has no packed dimension: the dimension column still
  // starts after it (a section of its own), on every line that has one.
  input  alu_op_e       op2_i,
  input  logic    [7:0] c_i,
  input  logic    [7:0] d_i
);
  xlen_t              adder_q, operand_rev;
  logic [NrLanes-1:0] lane_en;
  priv_e              priv_lvl_q;
  priv_e              priv_d;
  logic  [1:0]        mode_q;
  logic  [1:0]        mode_d;

  for (genvar k = 0; k < Cfg.XLEN; k++) begin : gen_rev
    assign operand_rev[k] = a_i[Cfg.XLEN-1-k];
  end

  for (genvar l = 0; l < NrLanes; l++) begin : gen_lane
    logic [7:0] lane_q;
    logic       lane_hit;
    assign lane_hit = (a_i[8*l+:8] == b_i[8*l+:8]) && lane_en[l];
    always_ff @(posedge clk_i or negedge rst_ni) begin
      if (!rst_ni) lane_q <= '0;
      else if (lane_hit) lane_q <= a_i[8*l+:8] ^ (b_i[8*l+:8] & 8'h0f);
    end
  end

  if (Cfg.RVF) begin : gen_fp
    logic [FLEN-1:0] fp_q;
    assign lane_en = {NrLanes{1'b1}};
  end else begin : gen_no_fp
    assign lane_en = '0;
  end

  always_comb begin
    result_o = '0;
    less_o   = 1'b0;
    unique case (op_i)
      ALU_ADD: result_o = a_i + b_i;
      ALU_SUB: result_o = a_i - b_i;
      ALU_XOR: result_o = a_i ^ b_i;
      t_core_pkg::ALU_SLT: begin
        less_o   = $signed(a_i) < $signed(b_i);
        result_o = {{(Cfg.XLEN - 1){1'b0}}, less_o};
      end
      default: result_o = 'x;
    endcase
    if ((ex_i.valid == 1'b1) && (ex_i.mpp != PRIV_M) && !(priv_lvl_q inside {PRIV_U, PRIV_S})) begin
      result_o = Cfg.XLEN'(unsigned'(ex_i.cause));
    end
  end

  always_ff @(posedge clk_i or negedge rst_ni) begin
    if (!rst_ni) begin
      adder_q    <= '0;
      priv_lvl_q <= PRIV_M;
    end else begin
      adder_q    <= signed'(a_i) >>> 2;
      priv_lvl_q <= priv_e'(ex_i.mpp);
    end
  end
endmodule

module t_core_top import t_core_pkg::*; (
  input logic clk_i,
  input logic rst_ni
);
  logic [63:0] res;
  logic        lt;
  t_core_alu #(
    .Cfg    (DefaultCfg),
    .NrLanes(8)
  ) i_alu (
    .clk_i   (clk_i),
    .rst_ni  (rst_ni),
    .op_i    (t_core_pkg::ALU_ADD),
    .a_i     (64'(sext12(12'hfff))),
    .b_i     ({32'h0, 32'hdead_beef}),
    .ex_i    (excp_t'{valid: 1'b0, mpp: PRIV_U, cause: 32'(0)}),
    .result_o(res),
    .less_o  (lt)
  );
endmodule

import t_core_pkg::*;
class t_core_trace;
  string       name;
  int unsigned count;
  bit          external_time;
  covergroup cg_op with function sample (alu_op_e op);
    option.per_instance = 1;
    option.name         = "cg_op";
    cp_op: coverpoint op {
      option.weight = 2;
      bins arith[] = {ALU_ADD, ALU_SUB};
      bins logic_ = {ALU_XOR};
    }
  endgroup
  rand int unsigned delay;
  constraint c_delay {
    delay inside {[1 : 16]};
    delay dist {[1 : 4] := 8, [5 : 16] :/ 2};
  }
  function new(string name = "trace");
    this.name  = name;
    this.count = 0;
    cg_op      = new();
  endfunction
  task automatic log_insn(input alu_op_e op, input logic [31:0] insn);
    if (!this.external_time) count++;
    if (name == "trace" && op != ALU_SLT) $display("%s %s=%08x", name, op.name(), insn);
    cg_op.sample(op);
  endtask
endclass
