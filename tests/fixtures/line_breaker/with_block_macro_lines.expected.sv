// lb: column_limit=0 hand-edited
// Blocks in a macro's arguments with no limit.  In a list a comment
// breaks, a block that is an argument stands at the argument's column.  A
// block inside an argument that holds statements of its own is text of
// the outermost one.  An operand's block (`randomize() with {`) is the
// call's own: the user's lines are kept.
module m;
  initial begin
    `uvm_do_with(
      req, // c
      {
        a < 1;
        b < 2;
      }
    )
    `uvm_do_with(
      req,
      {
        a < 1;
        b < 2;
      } // d
    )
    `M(x; `uvm_do_with(req, { a < 1; b < 2; })
      y;)
    `DV_CHECK_FATAL(r.randomize() with {
      addr < 10;
      size == 4;
    })
  end
endmodule
