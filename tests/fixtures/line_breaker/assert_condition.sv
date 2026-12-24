// lb: column_limit=50 reference=clang
module m;
  always_ff @(posedge clk) begin
    assert (req_valid_long_name && ready_q_long_name && grant_x);
  end
endmodule
