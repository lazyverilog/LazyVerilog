// lb: column_limit=61 reference=clang pending
module m;
  assign valid = req_valid && !stall && grant[idx] && ready_q;
endmodule
