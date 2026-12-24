// lb: column_limit=40 arg_count=3 hand-edited
// arg_count = 3 (no clang equivalent) breaks a call with three or more
// arguments whatever its length, in the block layout.
module m;
  assign y = f(
               a,
               b,
               c
             );
  assign z = g(a, b);
endmodule
