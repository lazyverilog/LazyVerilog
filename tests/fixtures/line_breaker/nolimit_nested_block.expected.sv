// lb: column_limit=0
module m;
  foo u_foo(
    .data_i({field_a,
             field_b}),
    .valid_i(v)
  );
  assign x = f({a, b});
  assign z = f({a, b}, c);
  initial begin
    while (g({a, b}))
      x = 1;
  end
  assign u = f(g(
                 a,
                 b
               ));
  assign s = f(
               g(
                 a,
                 b
               ),
               c
             );
endmodule
