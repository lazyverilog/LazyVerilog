// lb: column_limit=40 hand-edited
// A block comment after a block's `{` stays on its line when the block
// breaks (read again it would be a comment of its own line).  A block in
// a macro's argument that runs past the limit breaks as in a call's.
module m;
  initial begin
    assert (r.randomize() with { /* b */
      ccc < 1;
    });
    `DV_CHECK_FATAL(r.randomize() with {
      addr < 10;
      size == 4;
    })
  end
endmodule
