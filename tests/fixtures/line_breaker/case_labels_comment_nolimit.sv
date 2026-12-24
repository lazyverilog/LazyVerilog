// lb: column_limit=0 hand-edited
// A `//` or own-line comment between two labels ends their line; the labels
// after it are still the item's: with no limit a break the user wrote
// between two of them breaks them, one per line at the item's column.
module m;
  always_comb
    case (op)
      ADD_LONG_NAME, // c
      SUB_LONG_NAME, MUL_LONG_NAME, DIV_NAME: y = 1;
      A, // c
      B_LONG_NAME: y_long_name = x_long_name;
      A,
      // own
      B,
      C: y = 1;
    endcase
endmodule
