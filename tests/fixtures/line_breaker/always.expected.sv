// lb: column_limit=40 break_policy=always hand-edited
// break_policy = "always" (no clang equivalent) breaks a call with more
// than one argument, in the block layout (list_indent_rule()).
module m;
  assign y = f(
               a,
               b
             );
  assign z = g(c);
endmodule
