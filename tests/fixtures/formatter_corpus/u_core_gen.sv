// Processor-core RTL, part 2: generate blocks, expressions and module
// shapes [syntax-coverage] finds in ibex, cva6 and cv32e40p and the corpus
// lacked.  Written for this corpus; no line is copied from those projects.
package u_cfg_pkg;
  typedef struct packed {
    bit          RVC;
    bit          RVF;
    int unsigned XLEN;
    int unsigned NrPorts;
  } cfg_t;
  localparam cfg_t Cfg = '{RVC: 1'b1, RVF: 1'b0, XLEN: 32, NrPorts: 2};
  localparam bit EnableTrace = 1'b0;
endpackage

localparam int unsigned UNIT_WIDTH = 16;
function automatic int unsigned unit_clog2(input int unsigned n);
  return (n <= 1) ? 1 : $clog2(n);
endfunction

module u_core_gen #(
  parameter bit          Pipelined = 1'b1,
  parameter int unsigned Depth     = 4,
  parameter type         data_t    = logic [31:0]
) (
  input        clk_i,
  input        rst_ni,
  input        flush_i,
  input data_t wdata_i,
  input  logic [u_cfg_pkg::Cfg.NrPorts-1:0] req_i,
  output logic [u_cfg_pkg::Cfg.NrPorts-1:0] gnt_o,
  output data_t                             rdata_o
);
  localparam int unsigned PtrW = unit_clog2(Depth);

  data_t [Depth-1:0] mem_q;
  logic  [PtrW-1:0]  wptr_q, rptr_q;
  logic  [PtrW:0]    usage_q;
  logic              full, empty;

  assign full  = (usage_q == Depth[PtrW:0]);
  assign empty = (usage_q == '0) || flush_i;
  assign gnt_o = req_i & ~{u_cfg_pkg::Cfg.NrPorts{full}};

  if (Pipelined) begin : gen_pipe
    data_t rdata_q;
    always_ff @(posedge clk_i or negedge rst_ni) begin
      if (!rst_ni) rdata_q <= '0;
      else if (!empty) rdata_q <= mem_q[rptr_q];
    end
    assign rdata_o = rdata_q;
    if (u_cfg_pkg::EnableTrace) begin : gen_trace
      always_comb begin
        if (rdata_q !== 'x && ^rdata_q === 1'bx) $warning("x in rdata");
      end
    end
  end else begin : gen_comb
    assign rdata_o = empty ? '0 : mem_q[rptr_q];
  end

  for (genvar p = 0; p < u_cfg_pkg::Cfg.NrPorts; p++) begin : gen_port
    logic hit;
    always_comb begin
      hit = 1'b0;
      if ((req_i[p] && !full) || (p == 0 && flush_i)) hit = 1'b1;
    end
    u_core_cnt #(
      .Width(PtrW + 1),
      .Step (p + 1)
    ) i_cnt (
      .clk_i,
      .rst_ni,
      .en_i  (hit),
      .q_o   ()
    );
  end

  always_ff @(posedge clk_i or negedge rst_ni) begin : p_regs
    if (!rst_ni) begin
      wptr_q  <= '0;
      rptr_q  <= '0;
      usage_q <= '0;
    end else begin
      if (|req_i && !full) begin
        mem_q[wptr_q] <= wdata_i;
        wptr_q        <= (wptr_q == PtrW'(Depth - 1)) ? '0 : wptr_q + 1'b1;
      end
      usage_q <= usage_q + (PtrW + 1)'(|req_i & ~full) - (PtrW + 1)'(!empty);
      rptr_q  <= rptr_q + {{(PtrW - 1){1'b0}}, !empty};
    end
  end : p_regs

  // Arithmetic as cores write it: reductions, shifts, powers, divides.
  logic [31:0] scaled, mask;
  always_comb begin
    scaled = (wdata_i >> 2) / UNIT_WIDTH + (2 ** PtrW) % 3;
    mask   = ~(32'hffff_ffff << (wdata_i[4:0] - 1)) & {16'h0, ~wdata_i[15:0]};
    unique case (wdata_i[1:0])
      2'b00:   scaled = {scaled[30:0], ^wdata_i[7:0]};
      2'b01:   scaled = {unit_clog2(Depth), scaled[15:0]} >>> 1;
      2'b10:   ;
      default: scaled = '0;
    endcase
  end
endmodule : u_core_gen

module u_core_cnt #(
  parameter int Width = 4,
  parameter int Step  = 1
) (
  input  logic             clk_i,
  input  logic             rst_ni,
  input  logic             en_i,
  output logic [Width-1:0] q_o
);
  always_ff @(posedge clk_i or negedge rst_ni)
    if (!rst_ni) q_o <= '0;
    else if (en_i) q_o <= q_o + Width'(Step);
endmodule : u_core_cnt
