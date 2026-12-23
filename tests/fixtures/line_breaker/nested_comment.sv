// lb: column_limit=50 layout=hanging reference=clang
module m;
  assign v = f(g(a, // c
                 b), d);
endmodule
