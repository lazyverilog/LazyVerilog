// lb: column_limit=50 reference=clang
module m;
  assign valid = req_valid && !stall && grant[idx] && ready_q;
endmodule
