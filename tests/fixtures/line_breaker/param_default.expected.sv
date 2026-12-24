// lb: column_limit=50 reference=clang hand-edited
// clang-format lays a module header out its own way; the columns are clang's
// for the same declarations in a module body (column 2), the `,` put back.
module m #(
  parameter int WIDTH = AAAAAAAA +
                        BBBBBBBBBB * CCCCCCCCC +
                        DDDDDDDD,
  parameter int DEPTH = 4
)(
  input logic data_in = DEFAULT_DATA_Q ^
                        DEFAULT_MASK_Q ^
                        XOR_VALUE_Q
);
endmodule
