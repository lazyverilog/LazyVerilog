// lb: column_limit=0 layout=hanging reference=clang
module m;
  assign y = foo(a +
                 b, c);
  assign z =
      {p,
       q};
endmodule
