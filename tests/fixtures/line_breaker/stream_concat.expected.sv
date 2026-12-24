// lb: column_limit=40 hand-edited
// The `<<` of a stream concatenation is no shift: no break after it, so
// `<<8{` stays together (clang-format keeps it too).
module m;
  assign data_out = {
             <<8{lsu_control_data_input_value +
                 1}};
endmodule
