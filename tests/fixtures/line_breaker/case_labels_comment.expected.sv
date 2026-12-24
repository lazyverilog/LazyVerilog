// lb: column_limit=40 hand-edited
// A `//` or own-line comment between two labels ends their line; the labels
// after it are still the item's: one per line when they overflow, the
// statement on a line of its own when it does not fit after them.
module m;
  always_comb
    case (op)
      ADD_LONG_NAME, // c
      SUB_LONG_NAME,
      MUL_LONG_NAME,
      DIV_NAME: y = 1;
      A, // c
      B_LONG_NAME:
        y_long_name = x_long_name;
      A,
      // own
      B, C: y = 1;
    endcase
endmodule
