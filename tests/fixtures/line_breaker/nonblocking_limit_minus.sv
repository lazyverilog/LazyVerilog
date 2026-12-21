// lb: column_limit=58 reference=clang pending
module m;
  always_ff @(posedge clk)
    data_q <= data_in_value_aaaa + data_in_value_bbbb + cc;
endmodule
