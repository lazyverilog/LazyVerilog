// lb: column_limit=0 layout=hanging reference=clang
module m;
  assign y = `FOO(a +
                 b, c);
  assign z = `BAR(aaaa,
      bbbb);
  assign w = `BAZ(
      p, q);
  assign v = `QUX(f(a,
      b), c);
endmodule
