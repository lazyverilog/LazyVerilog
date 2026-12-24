// lb: column_limit=62 reference=clang
module m;
  assign valid = req_valid && !stall && grant[idx] && ready_q;
endmodule
