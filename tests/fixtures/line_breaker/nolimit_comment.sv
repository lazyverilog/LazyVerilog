// lb: column_limit=0 layout=hanging reference=clang
module m;
  assign x = a + // c
      b;
  assign y = f(g(a, // c
                 b), d);
endmodule
