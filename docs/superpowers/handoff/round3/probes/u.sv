module m;
  initial begin
`uvm_do_on_with(cfg_write_seq, p_sequencer.register_block_h.axi_lite_sequencer_h, { addr == 1; data == 2; })
`uvm_do_on_with(cfg_write_seq, p_sequencer.register_block_h.axi_lite_sequencer_h, { addr == 1; })
  end
endmodule
