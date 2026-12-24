// lb: column_limit=50 reference=clang
module m;
  always_ff @(posedge clk)
    if (load_enable_q)
      data_q <= data_in_value_aaaa + data_in_value_bbbb + cc;
endmodule
