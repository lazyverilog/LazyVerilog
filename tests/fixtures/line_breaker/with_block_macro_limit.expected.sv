// lb: column_limit=80 hand-edited
// A block that is a macro's argument breaks, and its `{` line still runs
// past the limit: the list breaks too, one argument per line.  A `//`
// after a block's `{` breaks the block and the list around it.
module m;
  initial begin
    `uvm_do_on_with(
      cfg_write_seq,
      p_sequencer.register_block_h.axi_lite_sequencer_h,
      {
        addr == 1;
        data == 2;
      }
    )
    foo(
      a,
      r.randomize() with { // c
        a < 1;
      },
      b
    );
  end
endmodule
