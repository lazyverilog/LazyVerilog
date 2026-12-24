// lb: column_limit=50 layout=hanging reference=clang hand-edited
// An operand continued after a broken operator inside `[`...`]`: at the
// column after the `[` when the bracket holds one expression, 4 further in
// before a range's `:` (clang-format's Verilog mode reads the `:` as an outer
// level, as C++ does a conditional's).  A declaration's dimension follows the
// same rule.  Columns are clang-format 23.1.6's; the spacing (`)-`, `1:0`) ours.
module m;
  assign xxxxxxxxxx = yyyy[$clog2(DEPTH_PARAMETER,
                                  WIDTH_PARAM)-
                               1:0];
  assign xxxxxxxxxx = yyyy[$clog2(DEPTH_PARAMETER,
                                  WIDTH_PARAM)-
                           1];
endmodule
module d(
  input logic [$clog2(DEPTH_PARAMETER,
                      WIDTH_PARAM)-
                   1:0] addr_i
);
endmodule
