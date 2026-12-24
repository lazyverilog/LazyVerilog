// lb: column_limit=0 hand-edited
// A statement block inside a macro's argument that holds statements is
// text of the argument, which the formatter keeps on its line as a call's
// argument (kept_macro_arguments()): the block stays with it, as `begin`,
// `end` and `else` there do.  A block that is the argument itself is the
// argument's statement block and is laid out as one in parentheses.
module m;
  initial begin
    `DV_CHECK_RANDOMIZE_WITH_FATAL(lr_instr,
      rs1 == rs1_reg[0];
      if (reserved_rd.size() > 0) {
        !(rd inside {reserved_rd});
      }
      rd != rs1_reg[0];
    )
    `FOO(x, if (a) {
      b == 1;
    } else {
      c == 2;
    })
    `uvm_do_with(req, {
      a == 1;
      b == 2;
    })
  end
endmodule
