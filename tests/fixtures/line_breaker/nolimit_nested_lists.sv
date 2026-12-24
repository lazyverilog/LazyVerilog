// lb: column_limit=0 layout=hanging reference=clang
module m;
  assign x = f({
    a, b
  });
  assign z = f({
    a, b
  }, c);
  assign w = f(c, {
    a, b
  });
  assign v = f(g({
    p,
    q
  }), c);
  assign u = f(g(a,
    b));
  assign t = f(a +
    b);
  assign q = f(
    a, b
  );
  initial begin
    while (g({
      a, b
    })) x = 1;
  end
endmodule
