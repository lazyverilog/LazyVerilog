// lb: column_limit=40 break_policy=always hand-edited
// break_policy = "always" (no clang equivalent) breaks every call with more
// than one argument, one nested in another call or in a select too.
module m;
  assign y = f(
               g(
                 a,
                 b
               ),
               c
             );
  assign w = mem[h(
                   a,
                   b
                 )];
endmodule
