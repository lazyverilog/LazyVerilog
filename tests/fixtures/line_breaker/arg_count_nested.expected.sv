// lb: column_limit=40 arg_count=3 hand-edited
// arg_count = 3 (no clang equivalent) breaks every call with three or more
// arguments, one nested in another call or in a select too.
module m;
  assign y = f(
               g(
                 a,
                 b,
                 c
               ),
               d
             );
  assign w = mem[h(
                   a,
                   b,
                   c
                 )];
endmodule
