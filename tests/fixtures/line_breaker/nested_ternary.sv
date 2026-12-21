// lb: column_limit=50 reference=clang pending
module m;
  assign q = cond_a ? value_true_long : cond_b ? other_v : dflt;
endmodule
