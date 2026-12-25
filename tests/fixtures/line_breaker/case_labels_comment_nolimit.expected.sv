// lb: column_limit=0 hand-edited
// A case item's labels are a list like any other: one that a `//`, an
// own-line comment, a directive or (with no limit) the user's break ends a
// line in takes one label per line, before the comment too.
module m;
  always_comb
    case (op)
      ADD_LONG_NAME, // c
      SUB_LONG_NAME,
      MUL_LONG_NAME,
      DIV_NAME: y = 1;
      A, // c
      B_LONG_NAME: y_long_name = x_long_name;
      A,
      B, // c
      C: y = 1;
      A,
      B,
`ifdef X
      C,
      D,
`endif
      E: y = 1;
      A,
      B // c
      , C,
      D: y = 1;
      A,
      // own
      B,
      C: y = 1;
    endcase
endmodule
