// lb: column_limit=65 reference=clang
module m;
  assign q = cond_a ? value_true_long : cond_b ? other_v : dflt;
endmodule
