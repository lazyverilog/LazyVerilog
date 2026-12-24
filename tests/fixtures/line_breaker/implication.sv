// lb: column_limit=50 reference=clang
module m;
  assert property (aaaa_bbbb && cccc_dddd |-> eeee_ffff && gggg);
endmodule
