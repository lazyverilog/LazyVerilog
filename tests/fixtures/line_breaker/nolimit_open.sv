// lb: column_limit=0 layout=hanging reference=clang
module m;
  assign z = {
  a, b};
  assign p = '{
  a, b};
  assign q = foo(
  a, b);
  assign r = foo(
  a,
  b);
endmodule
