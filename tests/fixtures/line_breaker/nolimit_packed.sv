// lb: column_limit=0 layout=hanging reference=clang
module m;
  initial begin
    foo(a, b,
      c);
    foo(a, b +
      c);
    $display("x", n, {
      a, b});
    foo(a, bar(
      b, c));
    foo(a,
      bar(
      b, c));
    x = {a, {
      b, c}};
  end
endmodule
